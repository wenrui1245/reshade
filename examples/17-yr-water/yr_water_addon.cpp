/* SPDX-License-Identifier: BSD-3-Clause */
#include <reshade.hpp>
#include <MinHook.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <intrin.h>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace
{
	using namespace reshade::api;
	struct rect { int x, y, width, height; };
	struct point { int x, y; };
	struct pixel { uint8_t b, g, r, a; };
	struct depth_ring
	{
		rect bounds;
		int offset;
		void *surface;
		const uint16_t *head, *tail;
		int bytes, scroll_base, width, height;
	};
	static_assert(sizeof(void *) == 4 && sizeof(depth_ring) == 48);

	enum class output_mode { legacy, direct, direct_reflections };
	std::atomic<output_mode> wanted_output = output_mode::legacy;
	constexpr bool direct(output_mode mode) { return mode != output_mode::legacy; }
	constexpr bool needs_depth(output_mode mode) { return mode != output_mode::direct; }

	struct scanline { size_t start; int length; };
	struct sample_span { int begin, end; };
	struct shore_span { size_t start; int length; uint64_t levels; bool extra = false; };

	struct presentation_view
	{
		rect destination = {};
		int source_width = 0, source_height = 0;
		point camera = {};
	};

	struct capture_view
	{
		void *terrain = nullptr;
		void *world = nullptr;
		rect source = {};
		rect destination = {};
		point camera = {};
		unsigned area_sampled = 0;
	};
	static_assert(sizeof(capture_view) == 52);

	using capture_query_fn = int (__cdecl *)(void *, unsigned);
	capture_query_fn kaleidoscope_water_query()
	{
		const HMODULE module = GetModuleHandleW(L"Kaleidoscope.dll");
		return module ? reinterpret_cast<capture_query_fn>(GetProcAddress(module, "Kaleidoscope_GetWaterCaptureViewV1")) : nullptr;
	}

	struct frame
	{
		bool valid = false, in_scenario = false;
		output_mode mode = output_mode::legacy;
		int width = 0, height = 0, window_width = 0, window_height = 0, step = 1;
		point camera = {};
		presentation_view presentation;
		uint64_t serial = 0;
		ULONGLONG captured_at = 0;
		std::vector<pixel> water, water_depth;
		std::vector<uint8_t> top, water_mask;
		std::vector<uint16_t> z, reflection_scene;
		std::vector<uint16_t> water_plane;
		std::vector<uint8_t> ground, shore;
		std::vector<sample_span> sample_spans;
		std::vector<size_t> first_span;
		std::vector<uint8_t> shore_input;
		int shore_width = 0;
		std::vector<shore_span> shore_candidates;
		std::vector<scanline> bridge_spans;
		std::vector<scanline> bridge_shadow_spans;
		std::vector<uint8_t> bridge_shadow;
		std::vector<uint8_t> water_colors;
		std::vector<uint8_t> foundation_colors;
		bool has_water_foundation = false;
		int water_luminance_limit = 255;
		unsigned water_pixels = 0, shore_pixels = 0;
	};
	frame capture, latest, upload;
	std::mutex frame_mutex;
	presentation_view display_view;
	std::atomic<bool> requested = false;
	std::atomic<ULONGLONG> last_effect = 0;
	std::atomic<DWORD> frame_thread = 0;
	std::atomic<uint64_t> scene_camera = 0;
	uint64_t serial = 0;

	struct timing_average
	{
		LONGLONG ticks = 0;
		unsigned frames = 0;

		LONGLONG record(const char *stage, LONGLONG begin)
		{
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			ticks += now.QuadPart - begin;
			if (++frames < 120) return now.QuadPart;
			LARGE_INTEGER frequency;
			QueryPerformanceFrequency(&frequency);
			char message[112];
			std::snprintf(message, sizeof(message), "YR Water: %s CPU average %.2f ms (%u frames).",
				stage, 1000.0 * ticks / frequency.QuadPart / frames, frames);
			reshade::log::message(reshade::log::level::info, message);
			ticks = 0;
			frames = 0;
			return now.QuadPart;
		}
	};
	timing_average capture_timing, upload_timing;
	timing_average raster_timing, shore_timing, sample_timing;
	using blit_display = void (__thiscall *)(void *);
	blit_display original_blit = nullptr;
	void *const blit_entry = reinterpret_cast<void *>(0x4F45B0);
	bool hook_attempted = false;

	template <typename T> const T &at(uintptr_t address) { return *reinterpret_cast<const T *>(address); }
	template <typename T> const T &field(const void *object, uintptr_t offset)
	{
		return at<T>(reinterpret_cast<uintptr_t>(object) + offset);
	}

	// Only the game thread uses these entries. Reset before reading any
	// objects in a new blit, since terrain allocations can change between frames.
	struct address_range { uintptr_t begin, last; };
	std::array<address_range, 512> readable_regions {};

	bool readable(const void *p, size_t length)
	{
		const uintptr_t address = reinterpret_cast<uintptr_t>(p);
		if (!p || length == 0) return false;
		auto &cached = readable_regions[(address >> 12) % readable_regions.size()];
		if (address >= cached.begin && address <= cached.last && length - 1 <= cached.last - address)
			return true;
		MEMORY_BASIC_INFORMATION region;
		if (!VirtualQuery(p, &region, sizeof(region)) || region.State != MEM_COMMIT ||
			(region.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
			return false;
		const auto begin = reinterpret_cast<uintptr_t>(region.BaseAddress);
		cached = {begin, begin + region.RegionSize - 1};
		return length - 1 <= cached.last - address;
	}

	class surface_read
	{
	public:
		surface_read(void *surface, int width, int height) : object(surface)
		{
			if (!readable(object, 20) || field<int>(object, 4) < width || field<int>(object, 8) < height ||
				field<int>(object, 16) != 2)
				return;
			const auto table = field<const uintptr_t *>(object, 0);
			if (!readable(table, 0x78))
				return;
			using lock_fn = void *(__thiscall *)(void *, int, int);
			using pitch_fn = int (__thiscall *)(void *);
			pitch = reinterpret_cast<pitch_fn>(table[0x74 / 4])(object);
			if (pitch < width * 2 || pitch > 32768 || (pitch & 1))
				return;
			unlock = reinterpret_cast<unlock_fn>(table[0x60 / 4]);
			data = static_cast<const uint8_t *>(reinterpret_cast<lock_fn>(table[0x5C / 4])(object, 0, 0));
		}
		~surface_read() { if (data) unlock(object); }
		surface_read(const surface_read &) = delete;
		const uint16_t *row(int y) const { return reinterpret_cast<const uint16_t *>(data + size_t(y) * pitch); }
		explicit operator bool() const { return data != nullptr; }
	private:
		using unlock_fn = bool (__thiscall *)(void *);
		void *object;
		unlock_fn unlock = nullptr;
		const uint8_t *data = nullptr;
		int pitch = 0;
	};

	int floor_div(int value, int divisor)
	{
		return value / divisor - (value % divisor < 0);
	}

	struct tile_record
	{
		const void *image = nullptr;
		const uint8_t *data = nullptr;

		const uint8_t *colors() const { return data + 0x34; }
	};

	const void *tile_type_at(const void *const *types, int count, int index)
	{
		return index >= 0 && index < count && index != 0xFFFF && count <= 65536 &&
			readable(types + index, sizeof(void *)) ? types[index] : nullptr;
	}

	int tile_record_count(const void *image)
	{
		if (!readable(image, 0x10)) return 0;
		const int cols = field<int>(image, 0), rows = field<int>(image, 4);
		return cols > 0 && rows > 0 && cols <= 32 && rows <= 32 ? cols * rows : 0;
	}

	tile_record get_tile_record(const void *image, int sub)
	{
		const int count = tile_record_count(image);
		if (count == 0) return {};
		const auto *slot = reinterpret_cast<const uint8_t *const *>(static_cast<const uint8_t *>(image) + 0x10) + sub % count;
		if (!readable(slot, sizeof(*slot)) || !readable(*slot, 0x34 + 900)) return {};
		return {image, *slot};
	}

	struct tile_range
	{
		int begin = 0, end = 0;

		bool contains(int index) const { return index >= begin && index < end; }
	};

	std::string_view tile_filename(const void *const *types, int count, int index)
	{
		const auto *type = tile_type_at(types, count, index);
		if (!readable(type, 0x2F5 + 16)) return {};
		const auto *name = static_cast<const char *>(type) + 0x2F5;
		return {name, strnlen_s(name, 16)};
	}

	tile_range theater_tiles(const void *const *types, int count, int base)
	{
		if (base < 0 || base >= count) return {};
		// The loaded theater stores the first runtime index of each tileset.
		const int length = at<int>(0xABC558);
		const auto *starts = reinterpret_cast<const int *>(0xAA1140);
		if (length > 0 && length <= 255)
			for (int i = 0; i < length; ++i)
				if (starts[i] == base)
				{
					for (int next = i + 1; next < length; ++next)
						if (starts[next] > base)
							return {base, std::min(starts[next], count)};
					if (i == length - 1) return {base, count};
					break;
				}

		// Phobos skips filling the engine's 255-entry lookup. The native
		// tileset globals still point to the first entry. Read the numbered
		// filenames assigned by the engine to find the end of that set.
		const auto first = tile_filename(types, count, base);
		const auto extension = first.rfind('.');
		if (extension == std::string_view::npos || extension < 2 ||
			first.substr(extension - 2, 2) != "01")
			return {};
		const auto prefix = first.substr(0, extension - 2), suffix = first.substr(extension);
		int end = base + 1;
		for (; end < count; ++end)
		{
			char name[32];
			std::snprintf(name, sizeof(name), "%.*s%02d%.*s", int(prefix.size()), prefix.data(),
				end - base + 1, int(suffix.size()), suffix.data());
			if (tile_filename(types, count, end) != name)
				break;
		}
		return {base, end};
	}

	struct shore_palette
	{
		ULONGLONG next_retry = 0;
		bool complete = false;
		const void *const *registry = nullptr;
		int theater = -1;
		tile_range water, shore, cliffs, caves, bridges;
		std::array<bool, 256> wet = {};

		void refresh(const void *const *types, int count)
		{
			const int active_theater = at<int>(0x822CF8); // LastTheater
			const int water_base = at<int>(0xAA0738); // WaterSet
			const auto now = GetTickCount64();
			if (registry == types && theater == active_theater && water.begin == water_base &&
				(complete || now < next_retry))
				return;

			next_retry = now + 1000;
			complete = false;
			registry = types;
			theater = active_theater;
			water = theater_tiles(types, count, water_base);
			shore = theater_tiles(types, count, at<int>(0xABAD28));
			cliffs = theater_tiles(types, count, at<int>(0xAA101C));
			caves = theater_tiles(types, count, at<int>(0xABAD24));
			bridges = theater_tiles(types, count, at<int>(0xAA0E28));
			wet.fill(false);

			// Some entries in WaterSet are rock/water transitions. Learn the
			// color ramp only from base diamond records whose TMP land code is Water.
			std::array<unsigned, 256> frequency = {};
			unsigned sample_count = 0;
			for (int index = water.begin; index < water.end; ++index)
			{
				const void *water_type = tile_type_at(types, count, index);
				if (!readable(water_type, 0x2F4)) continue;
				const int variations = std::clamp(field<int>(water_type, 0x2F0), 1, 32);
				using variant_fn = const void *(__thiscall *)(const void *, int);
				for (int variant = 0; variant < variations; ++variant)
				{
					const void *type = variant ? reinterpret_cast<variant_fn>(0x544E00)(water_type, variant) : water_type;
					if (!readable(type, 0xA8)) continue;
					const void *image = field<const void *>(type, 0xA4);
					const int subtiles = tile_record_count(image);
					for (int sub = 0; sub < subtiles; ++sub)
					{
						const auto record = get_tile_record(image, sub);
						if (!record.data || record.data[0x29] != 9) continue;
						for (int pixel = 0; pixel < 900; ++pixel)
							++frequency[record.colors()[pixel]];
						sample_count += 900;
					}
				}
			}
			if (sample_count == 0) return;
			complete = true;

			// Compare unlit theater colors, independent of local lighting.
			// Include nearby shades used to blend the shoreline into the water ramp.
			const auto *palette = reinterpret_cast<const uint8_t *>(0xABBED0);
			const unsigned min_frequency = std::max(3u, sample_count / 8192);
			for (int index = 1; index < 256; ++index)
			{
				if (frequency[index] != 0)
				{
					wet[index] = true;
					continue;
				}
				for (int sample = 1; sample < 256; ++sample)
				{
					if (frequency[sample] < min_frequency) continue;
					const int dr = palette[3 * index] - palette[3 * sample];
					const int dg = palette[3 * index + 1] - palette[3 * sample + 1];
					const int db = palette[3 * index + 2] - palette[3 * sample + 2];
					if (dr * dr + dg * dg + db * db <= 12 * 12)
					{
						wet[index] = true;
						break;
					}
				}
			}
		}
	};

	shore_palette terrain_palette;

	uint64_t nearby_water_levels(const void *const *cells, int x, int y, int level)
	{
		uint64_t water = 0, shore = 0;
		for (int dy = -1; dy <= 1; ++dy)
			for (int dx = -1; dx <= 1; ++dx)
			{
				const int ax = x + dx, ay = y + dy;
				if (static_cast<unsigned>(ax) >= 512 || static_cast<unsigned>(ay) >= 512) continue;
				const void *adjacent = cells[ay * 512 + ax];
				if (!adjacent) continue;
				const int height = field<int8_t>(adjacent, 0x11B);
				const int drop = level - height;
				if (drop < 0 || drop > 8) continue;
				const int index = field<int>(adjacent, 0x38);
				const int land = field<int>(adjacent, 0xEC);
				if (unsigned(height) < 64)
				{
					if (land == 2) water |= uint64_t(1) << height;
					if (land == 6 || terrain_palette.shore.contains(index)) shore |= uint64_t(1) << height;
				}
			}
		return water ? water : shore;
	}

	bool matches_water_level(uint64_t levels, int apparent_height, int tolerance = 6)
	{
		// Within a flat surface, native depth decreases with screen Y.
		// A terrain level shifts that depth by another 15 screen pixels.
		if (!levels) return true;
		const int first = std::max(0, floor_div(apparent_height - tolerance + 14, 15));
		const int last = std::min(63, floor_div(apparent_height + tolerance, 15));
		return first <= last && (levels & (~uint64_t(0) << first) & (~uint64_t(0) >> (63 - last)));
	}

	tile_record cell_tile_record(const void *type, const void *cell, int index, bool allow_variants)
	{
		if (!readable(type, 0x2F4)) return {};
		const int count = field<int>(type, 0x2F0);
		const int sub = field<uint8_t>(cell, 0x11A);
		const auto record = get_tile_record(field<const void *>(type, 0xA4), sub);
		if (count <= 1) return record;
		if (count > 32 || !allow_variants) return record;

		// Reuse the variation chosen by the cell renderer for ordinary TMPs.
		// Damage-state variants are left to the existing bridge/cover mask.
		using clear_icon_fn = int (__thiscall *)(const void *, int, int);
		using next_tile_fn = const void *(__thiscall *)(const void *, int);
		const int variant = record.data && (record.data[0x24] & 4) ?
			int((field<uint32_t>(cell, 0x140) & 0x2000) != 0) :
			reinterpret_cast<clear_icon_fn>(0x4814F0)(cell, index, count);
		if (variant <= 0 || variant >= count) return record;
		const auto *selected = reinterpret_cast<next_tile_fn>(0x544E00)(type, variant);
		const auto selected_record = readable(selected, 0xA8) ? get_tile_record(field<const void *>(selected, 0xA4), sub) : tile_record {};
		return selected_record.data ? selected_record : record;
	}

	enum ground_kind : uint8_t
	{
		dry, open_water, covered_water, shore_water, covered_shore_water, shore_candidate, bridge_deck, covered_shore_candidate
	};

	struct tile_depth { const uint8_t *pixels = nullptr; uint16_t base = 0; };

	uint16_t tile_base_depth(const tile_record &record, int screen_y, int level, const depth_ring &z)
	{
		const int tile_height = field<uint16_t>(record.image, 0xC);
		return uint16_t(z.scroll_base + z.bounds.y - screen_y - tile_height - level * tile_height / 2);
	}

	tile_depth get_water_plane(const tile_record &record, int screen_y, int level, const depth_ring &z)
	{
		if (!record.data || (record.data[0x24] & 2) == 0) return {};
		const int offset = field<int>(record.data, 0xC);
		if (offset < 0x34 || offset > 65536) return {};
		const auto *pixels = record.data + offset;
		if (!readable(pixels, 900)) return {};
		return {pixels, tile_base_depth(record, screen_y, level, z)};
	}

	struct shore_extra
	{
		tile_record record;
		int left, top, level;
		uint64_t water_levels;
	};

	void raster_shore_extras(frame &f, const rect &view, const depth_ring &z, const std::vector<shore_extra> &extras)
	{
		const size_t ring_count = size_t(z.bytes) / 2;
		for (const auto &extra : extras)
		{
			const auto *data = extra.record.data;
			const int w = field<int>(data, 0x1C), h = field<int>(data, 0x20);
			const int color_offset = field<int>(data, 0x08);
			const int depth_offset = field<int>(data, 0x10);
			const int dx = field<int>(data, 0x14), dy = field<int>(data, 0x18);
			const int x = field<int>(data, 0), y = field<int>(data, 4);
			if (w <= 0 || h <= 0 || w > 512 || h > 512 || color_offset < 0x34 || color_offset > 1 << 20 ||
				std::abs(int64_t(dx) - x) > 512 || std::abs(int64_t(dy) - y) > 512)
				continue;
			const auto *colors = data + color_offset;
			if (!readable(colors, size_t(w) * h)) continue;
			const auto *depth = depth_offset >= 0x34 && depth_offset <= 1 << 20 &&
				(data[0x24] & 2) && readable(data + depth_offset, size_t(w) * h) ? data + depth_offset : nullptr;
			const int left = extra.left + (dx - x), top = extra.top + (dy - y);
			const int start_x = (std::max(view.x, left) + f.step - 1) / f.step;
			const int end_x = (std::min(view.x + view.width, left + w) + f.step - 1) / f.step;
			const int start_y = (std::max(view.y, top) + f.step - 1) / f.step;
			const int end_y = (std::min(view.y + view.height, top + h) + f.step - 1) / f.step;
			const uint16_t base = tile_base_depth(extra.record, extra.top, extra.level, z);
			for (int gy = start_y; gy < end_y; ++gy)
			{
				const int sy = gy * f.step;
				const size_t src_row = size_t(sy - top) * w;
				const size_t z_row = (size_t(z.offset) / 2 + size_t(sy - view.y) * view.width) % ring_count;
				const size_t z_tail = ring_count - z_row;
				const size_t dst_row = size_t(gy) * f.width;
				bool has_candidates = false;
				for (int gx = start_x; gx < end_x; ++gx)
				{
					const int sx = gx * f.step;
					const size_t src = src_row + sx - left;
					const uint8_t color = colors[src];
					if (!color) continue;
					const size_t dst = dst_row + gx;
					if (depth)
					{
						const uint16_t plane = uint16_t(base + depth[src]);
						if (z.head[unsigned(sx) < z_tail ? z_row + sx : sx - z_tail] != plane)
							continue;
						f.ground[dst] = shore_candidate;
						f.water_plane[dst] = plane;
						has_candidates = true;
					}
					else if (terrain_palette.wet[color] && f.ground[dst] == dry)
					{
						// A depthless extra may be overdrawn. Admit it only
						// if the rendered pixel also matches known water.
						f.ground[dst] = shore_candidate;
						has_candidates = true;
					}
				}
				if (has_candidates)
					f.shore_candidates.push_back({dst_row + start_x, end_x - start_x, extra.water_levels, true});
			}
		}
	}

	struct shape_frame
	{
		int16_t x, y, width, height;
		uint32_t flags, color, unused;
		int32_t offset;
	};
	static_assert(sizeof(shape_frame) == 24);

	struct opaque_span { int row, x, width; };
	struct bridge_shape
	{
		const void *file = nullptr;
		int index = -1;
		std::vector<opaque_span> spans;
	};

	std::array<bridge_shape, 32> bridge_shapes;
	size_t next_bridge_shape = 0;

	const std::vector<opaque_span> &bridge_spans(const void *file, int index, const shape_frame &shape)
	{
		for (const auto &entry : bridge_shapes)
			if (entry.file == file && entry.index == index) return entry.spans;
		auto &entry = bridge_shapes[next_bridge_shape++ % bridge_shapes.size()];
		entry.file = file;
		entry.index = index;
		auto &spans = entry.spans;
		spans.clear();
		if (shape.width <= 0 || shape.height <= 0 || shape.width > 512 || shape.height > 512 ||
			shape.offset < 8 || shape.offset > 16 * 1024 * 1024) return spans;
		const auto *data = static_cast<const uint8_t *>(file) + shape.offset;
		const bool compressed = (shape.flags & 2) != 0;
		const int w = shape.width;
		if (!compressed && !readable(data, size_t(w) * shape.height)) return spans;
		for (int row = 0; row < shape.height; ++row)
		{
			const auto *begin = data;
			const auto *end = data + w;
			if (compressed)
			{
				if (!readable(data, 2)) { spans.clear(); break; }
				const unsigned bytes = field<uint16_t>(data, 0);
				if (bytes < 2 || bytes > unsigned(w * 2 + 2) || !readable(data, bytes))
				{
					spans.clear(); break;
				}
				begin += 2;
				end = data + bytes;
			}
			data = end;
			int x = 0;
			int run = -1;
			for (const auto *pixel = begin; pixel < end && x < w;)
			{
				if (*pixel++)
				{
					if (run < 0) run = x;
					++x;
				}
				else
				{
					if (run >= 0)
					{
						spans.push_back({row, run, x - run});
						run = -1;
					}
					if (!compressed) ++x;
					else
					{
						if (pixel == end || !*pixel) { spans.clear(); return spans; }
						const int skip = *pixel++;
						if (skip > w - x && pixel != end) { spans.clear(); return spans; }
						x = std::min(w, x + skip);
					}
				}
			}
			if (run >= 0) spans.push_back({row, run, x - run});
		}
		return spans;
	}

	void append_shape_spans(const frame &f, const rect &view, const void *file, int index,
		const shape_frame &header, point origin, std::vector<scanline> &spans, int padding = 0)
	{
		if (origin.x >= view.x + view.width || origin.x + header.width <= view.x ||
			origin.y >= view.y + view.height || origin.y + header.height <= view.y) return;
		for (const auto span : bridge_spans(file, index, header))
		{
			const int sy = origin.y + span.row;
			const int first_y = std::max(view.y, sy - padding);
			const int last_y = std::min(view.y + view.height - 1, sy + padding);
			if (first_y > last_y) continue;
			const int left = std::max(view.x, origin.x + span.x - padding);
			const int right = std::min(view.x + view.width, origin.x + span.x + span.width + padding);
			if (left >= right) continue;
			const int gx0 = left / f.step;
			const int gx1 = (right + f.step - 1) / f.step;
			for (int gy = first_y / f.step; gy <= last_y / f.step; ++gy)
				spans.push_back({size_t(gy) * f.width + gx0, gx1 - gx0});
		}
	}

	void record_bridge_shape(frame &f, const void *cell, int x, int y, const rect &view)
	{
		const int overlay = field<int>(cell, 0x44);
		const int count = at<int>(0xA83D90);
		const auto *types = at<const void *const *>(0xA83D84);
		if (!types || overlay < 0 || overlay >= count || !readable(types + overlay, sizeof(void *))) return;
		const auto *type = types[overlay];
		if (!readable(type, 0xA8)) return;
		// Use the same image accessor as CellClass::Draw_Overlay.
		using get_image_fn = const void *(__thiscall *)(const void *);
		const auto *vtable = field<const void *>(type, 0);
		if (!readable(vtable, 0xA0)) return;
		const auto *image = field<get_image_fn>(vtable, 0x9C)(type);
		if (!readable(image, 8)) return;
		const void *file = field<uint16_t>(image, 0) == 0xFFFF && readable(image, 0x10) ?
			field<const void *>(image, 0xC) : image;
		if (!readable(file, 8)) return;
		const int frames = field<uint16_t>(file, 6);
		const int base = field<uint8_t>(cell, 0x11E);
		int index = base;
		if (base == 0 || base == 9)
		{
			// CellClass::Draw_Overlay varies intact bridge sections in a 4x4 pattern.
			constexpr uint8_t variation[16] {0,1,2,3, 3,2,1,0, 2,3,0,1, 1,0,3,2};
			index += variation[(x & 3) | ((y & 3) << 2)];
		}
		if (base >= frames || index >= frames || !readable(file, 8 + size_t(frames) * sizeof(shape_frame))) return;
		const auto *headers = reinterpret_cast<const shape_frame *>(static_cast<const uint8_t *>(file) + 8);
		using overlay_bounds_fn = rect (__thiscall *)(const void *);
		const auto bounds = reinterpret_cast<overlay_bounds_fn>(0x47FB90)(cell);
		// The native bounds helper uses the display view's Y origin. Convert
		// it to the captured camera's origin when zoom has restored the view.
		const int view_shift = view.y - at<rect>(0x886FA0).y;
		if (bounds.width > 0 && bounds.height > 0)
		{
			const auto &header = headers[index];
			append_shape_spans(f, view, file, index, header,
				{bounds.x - headers[base].x + header.x, bounds.y - headers[base].y + header.y + view_shift}, f.bridge_spans, 1);
		}
		const int shadow_index = base + frames / 2;
		if (shadow_index < frames)
		{
			const auto shadow = reinterpret_cast<overlay_bounds_fn>(0x47FDE0)(cell);
			if (shadow.width > 0 && shadow.height > 0)
				append_shape_spans(f, view, file, shadow_index, headers[shadow_index],
					{shadow.x, shadow.y + view_shift}, f.bridge_shadow_spans);
		}
	}

	template <int fixed_step>
	bool raster_water(frame &f, const rect &view, const void *const *cells, const depth_ring &z)
	{
		const int step = fixed_step ? fixed_step : f.step;
		bool has_water_candidate = false;
		const int type_count = at<int>(0xA8ED38);
		const auto *const types = at<const void *const *>(0xA8ED2C);
		if (types && type_count > 0 && type_count <= 65536)
			terrain_palette.refresh(types, type_count);
		std::vector<shore_extra> extras;
		// A YR ground tile has 29 packed scanlines, 4 pixels at its tips and
		// 60 at the center. Match the ordinary terrain projection and draw order.
		const int first_sum = floor_div(f.camera.y - 128, 15);
		const int last_sum = floor_div(f.camera.y + view.height + 15 * 127, 15);
		const int first_difference = floor_div(f.camera.x - 128, 30);
		const int last_difference = floor_div(f.camera.x + view.width + 128, 30);
		// A 60px tile can overlap only its own projected column and its two
		// neighbors (their centers are 30px apart). Initial ground is dry.
		std::vector<int> wet_bottom(last_difference - first_difference + 3, view.y);
		for (int sum = first_sum; sum <= last_sum; ++sum)
		{
			for (int diff = first_difference + ((first_difference ^ sum) & 1); diff <= last_difference; diff += 2)
			{
				const int x = (sum + diff) / 2, y = (sum - diff) / 2;
				if (static_cast<unsigned>(x) >= 512 || static_cast<unsigned>(y) >= 512)
					continue;
				const void *cell = cells[y * 512 + x];
				if (!cell)
					continue;
				const int level = field<int8_t>(cell, 0x11B);
				const int left = diff * 30 - f.camera.x - 30;
				const int top = (sum - level) * 15 - f.camera.y + view.y;
				const auto flags = field<uint32_t>(cell, 0x140);
				// Draw_Overlay tests the deck cell itself. The surrounding
				// traversal flags belong to cells above and below the span.
				constexpr uint32_t bridge_draw_flag = 0x80;
				if ((flags & bridge_draw_flag) && top >= view.y - 128 && top < view.y + view.height + 128)
					record_bridge_shape(f, cell, x, y, view);
				if (top >= view.y + view.height + 128 || top + 128 <= view.y)
					continue;
				const int tile_index = field<int>(cell, 0x38);
				const int land = field<int>(cell, 0xEC);
				const bool named_shore = terrain_palette.shore.contains(tile_index) || terrain_palette.cliffs.contains(tile_index) ||
					terrain_palette.caves.contains(tile_index) || (land != 2 && terrain_palette.water.contains(tile_index));
				const bool bridge_terrain = terrain_palette.bridges.contains(tile_index);
				const bool coastal_land = land == 3 || land == 6 || land == 7;
				const uint64_t water_levels = named_shore || bridge_terrain || coastal_land ?
					nearby_water_levels(cells, x, y, level) : 0;
				// Beach cells can contain a pool corner even without a
				// neighbor whose entire surface is water.
				const bool mixed = named_shore || land == 6 || ((coastal_land || bridge_terrain) && water_levels);
				using shroud_fn = bool (__thiscall *)(const void *);
				const bool visible_water = (land == 2 || mixed) && !reinterpret_cast<shroud_fn>(0x487950)(cell);
				has_water_candidate |= visible_water;
				if (!has_water_candidate) continue; // The capture buffers already contain dry terrain.
				const bool covered = (field<uint32_t>(cell, 0x124) & 0x80) != 0;
				const auto tile = visible_water && types ?
					cell_tile_record(tile_type_at(types, type_count, tile_index), cell, tile_index, true) : tile_record {};
				if (mixed && !covered && tile.data && (tile.data[0x24] & 1))
					extras.push_back({tile, left, top, level, water_levels});
				if (top >= view.y + view.height || top + 29 <= view.y)
					continue;
				const int column = diff - first_difference + 1;
				if (visible_water)
				{
					for (int i = column - 1; i <= column + 1; ++i)
						wet_bottom[i] = std::max(wet_bottom[i], top + 29);
				}
				else if (top >= wet_bottom[column])
					continue;
				const auto depth = get_water_plane(tile, top, level, z);
				const ground_kind water = visible_water ? (covered ? covered_water : open_water) : dry;
				f.has_water_foundation |= water == covered_water;
				const int first_y = (std::max(view.y, top) + step - 1) / step;
				const int last_y = std::min(top + 29, view.y + view.height);
				for (int gy = first_y, scan_y = first_y * step; scan_y < last_y; ++gy, scan_y += step)
				{
					const int row = scan_y - top;
					const int inset = 2 * std::abs(row - 14);
					const int begin = (std::max(left + inset, view.x) + step - 1) / step;
					const int end = (std::min(left + 60 - inset, view.x + view.width) + step - 1) / step;
					if (begin >= end) continue;
					const size_t dst = size_t(gy) * f.width + begin;
					const int length = end - begin;
					const int packed_row = row <= 14 ? 2 * row * (row + 1) : 900 - 2 * (29 - row) * (30 - row);
					const int source_offset = packed_row + begin * step - left - inset;
					auto *ground = f.ground.data() + dst;
					if (mixed && water)
					{
						const auto *colors = tile.data ? tile.colors() + source_offset : nullptr;
						const bool trust_tile_colors = !bridge_terrain && !terrain_palette.cliffs.contains(tile_index) &&
							(land == 6 || terrain_palette.shore.contains(tile_index));
						for (int n = 0; n < length; ++n)
						{
							const bool wet = trust_tile_colors && colors && terrain_palette.wet[colors[n * step]];
							ground[n] = covered ? (wet ? covered_shore_water : covered_shore_candidate) :
								(wet ? shore_water : shore_candidate);
						}
						f.shore_candidates.push_back({dst, length, water_levels});
					}
					else
						std::fill_n(ground, length, water);
					if (depth.pixels)
					{
						const auto *source = depth.pixels + source_offset;
						for (int n = 0; n < length; ++n) f.water_plane[dst + n] = uint16_t(depth.base + source[n * step]);
					}
					else
						std::fill_n(f.water_plane.data() + dst, length, water == open_water || water == covered_water ?
							uint16_t(z.scroll_base + view.y - 2 - scan_y - level * 15) : UINT16_MAX);
				}
			}
		}
		raster_shore_extras(f, view, z, extras);
		return has_water_candidate;
	}

	void protect_bridge_decks(frame &f)
	{
		for (const auto span : f.bridge_spans)
			std::fill_n(f.ground.data() + span.start, span.length, uint8_t(bridge_deck));
		f.bridge_shadow.assign(f.ground.size(), 0);
		for (const auto span : f.bridge_shadow_spans)
			std::fill_n(f.bridge_shadow.data() + span.start, span.length, uint8_t(1));
	}

	int water_sample_luminance(uint16_t color)
	{
		return (((color >> 11) * 54 + (color & 31) * 19) * 2 + ((color >> 5) & 63) * 183) >> 6;
	}

	// All shore candidates and bridge decks are nonzero at this point.
	// Later visibility checks only remove candidates. A zero block cannot
	// contribute to either the palette or the final mask in this capture.
	void find_sample_spans(frame &f)
	{
		f.sample_spans.clear();
		f.first_span.resize(f.height + 1);
		for (int y = 0; y < f.height; ++y)
		{
			f.first_span[y] = f.sample_spans.size();
			const auto *row = f.ground.data() + size_t(y) * f.width;
			int begin = 0, x = 0;
			for (; x + 32 <= f.width; x += 32)
			{
				const auto a = _mm_loadu_si128(reinterpret_cast<const __m128i *>(row + x));
				const auto b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(row + x + 16));
				const auto empty = _mm_cmpeq_epi8(_mm_or_si128(a, b), _mm_setzero_si128());
				if (_mm_movemask_epi8(empty) != 0xFFFF) continue;
				if (begin < x) f.sample_spans.push_back({begin, x});
				begin = x + 32;
			}
			if (begin < f.width) f.sample_spans.push_back({begin, f.width});
		}
		f.first_span[f.height] = f.sample_spans.size();
	}

	// RGB565 has 65536 entries but a theater typically uses only a small
	// fraction for water. Visit the set entries in ascending index order.
	template <typename Function>
	void for_each_water_color(const std::vector<uint8_t> &palette, Function visit)
	{
		for (unsigned i = 0; i < palette.size(); i += 16)
		{
			const auto values = _mm_loadu_si128(reinterpret_cast<const __m128i *>(palette.data() + i));
			unsigned bits = 0xFFFFu ^ _mm_movemask_epi8(_mm_cmpeq_epi8(values, _mm_setzero_si128()));
			while (bits)
			{
				unsigned long bit;
				_BitScanForward(&bit, bits);
				visit(i + bit);
				bits &= bits - 1;
			}
		}
	}

	void include_visible_shore(frame &f, const rect &view, const surface_read &background, const depth_ring &z)
	{
		f.water_colors.assign(65536, 0);
		f.water_luminance_limit = 255;
		std::array<unsigned, 256> water_luminance {};
		unsigned water_samples = 0;
		const int start = (view.y + f.step - 1) / f.step;
		const int end = (view.y + view.height + f.step - 1) / f.step;
		const size_t ring_count = size_t(z.bytes) / 2;
		for (int y = start; y < end; y += 2)
		{
			const int sy = y * f.step;
			const auto *pixels = background.row(sy);
			const size_t row = size_t(y) * f.width;
			const size_t src = (size_t(z.offset) / 2 + size_t(sy - view.y) * view.width) % ring_count;
			const size_t tail = ring_count - src;
			for (size_t k = f.first_span[y]; k < f.first_span[y + 1]; ++k)
			{
				const auto span = f.sample_spans[k];
				for (int x = span.begin; x < span.end; x += 2)
					if (f.ground[row + x] == open_water || f.ground[row + x] == shore_water)
					{
						const size_t sx = size_t(x) * f.step;
						const uint16_t plane = f.water_plane[row + x];
						const uint16_t color = pixels[sx];
						const uint16_t actual = z.head[sx < tail ? src + sx : sx - tail];
						if (!color || plane == UINT16_MAX || actual < plane) continue;
						f.water_colors[color] = 255;
						if (f.ground[row + x] == open_water && actual - plane <= 1 &&
							!f.bridge_shadow[row + x])
						{
							++water_luminance[water_sample_luminance(color)];
							++water_samples;
						}
					}
			}
		}

		// Pavement and roof pixels are much brighter than the water ramp
		// in some theaters. Use exposed water to cap the learned palette;
		// stray bright pixels must not teach it a new water color.
		if (water_samples >= 32)
		{
			unsigned cumulative = 0;
			for (int value = 0; value < int(water_luminance.size()); ++value)
			{
				cumulative += water_luminance[value];
				if (cumulative >= water_samples - water_samples / 100)
				{
					f.water_luminance_limit = std::min(255, value + 12);
					break;
				}
			}
			for_each_water_color(f.water_colors, [&](unsigned color) {
				if (water_sample_luminance(uint16_t(color)) > f.water_luminance_limit)
					f.water_colors[color] = 0;
			});
		}

		if (f.has_water_foundation || !f.bridge_shadow_spans.empty())
		{
			// Only exposed water may teach the foundation its colors. The final
			// pass also sees cached buildings, which may share a terrain depth.
			f.foundation_colors = f.water_colors;
			for_each_water_color(f.water_colors, [&](unsigned color) {
				const unsigned shadow = (color >> 1) & 0x7BEF; // Native RGB565 half brightness
				if (!f.foundation_colors[shadow]) f.foundation_colors[shadow] = 1;
			});
		}
		std::vector<size_t> cliff_edge_pixels;
		// Resolve ambiguous pixels from rendered color and actual depth.
		// Some shoreline TMPs reuse road or cliff palette indices.
		for (const auto span : f.shore_candidates)
		{
			const size_t y = span.start / f.width, x = span.start % f.width;
			const int sy = int(y) * f.step;
			const auto *pixels = background.row(sy);
			const size_t src = (size_t(z.offset) / 2 + size_t(sy - view.y) * view.width) % ring_count;
			const size_t tail = ring_count - src;
			auto *ground = f.ground.data() + span.start;
			for (int n = 0; n < span.length; ++n)
				if (ground[n] == shore_candidate || ground[n] == covered_shore_candidate)
				{
					const bool covered = ground[n] == covered_shore_candidate;
					const size_t sx = (x + n) * f.step;
					const uint16_t color = pixels[sx];
					const unsigned green = (color >> 5) & 63;
					const bool wet = f.water_colors[color] || (green > 0 && f.water_colors[color - 32]) ||
						(green < 63 && f.water_colors[color + 32]);
					const uint16_t actual = z.head[sx < tail ? src + sx : sx - tail];
					const int height = int16_t(z.scroll_base + view.y - 1 - sy - actual);
					const bool shade = f.bridge_shadow[span.start + n] && f.foundation_colors[color];
					if ((covered ? f.foundation_colors[color] != 0 : wet || shade) && matches_water_level(span.levels, height))
					{
						ground[n] = covered ? covered_shore_water : shore_water;
						f.water_plane[span.start + n] = actual;
					}
					else if (!covered && span.extra && span.levels && f.water_colors[color] &&
						matches_water_level(span.levels, height, 12))
						cliff_edge_pixels.push_back(span.start + n);
				}
		}
		// Recover a narrow seam on a sloping TMP only where a correctly
		// classified water sample already touches the same edge.
		size_t accepted = 0;
		for (const size_t pixel : cliff_edge_pixels)
		{
			const size_t x = pixel % f.width, y = pixel / f.width;
			const auto wet = [&](size_t other) { return f.ground[other] == open_water || f.ground[other] == shore_water; };
			if ((x > 0 && wet(pixel - 1)) || (x + 1 < unsigned(f.width) && wet(pixel + 1)) ||
				(y > 0 && wet(pixel - f.width)) || (y + 1 < unsigned(f.height) && wet(pixel + f.width)))
				cliff_edge_pixels[accepted++] = pixel;
		}
		for (size_t i = 0; i < accepted; ++i)
			if (f.ground[cliff_edge_pixels[i]] == shore_candidate)
				f.ground[cliff_edge_pixels[i]] = shore_water;
		// Only these spans introduced candidates in the first place.
		for (const auto &span : f.shore_candidates)
			for (int i = 0; i < span.length; ++i)
			{
				auto &ground = f.ground[span.start + i];
				if (ground == shore_candidate || ground == covered_shore_candidate) ground = dry;
			}
	}

	void make_shore_distance(frame &f)
	{
		// Screen distance to the nearest dry sample, at quarter resolution.
		// Build it from terrain before excluding ships and UI, so they never
		// create false shores. The game has no seabed depth field.
		const int w = (f.width + 3) / 4, h = (f.height + 3) / 4;
		const size_t count = size_t(w) * h;
		bool changed = f.shore_width != w || f.shore_input.size() != count;
		f.shore.resize(count);
		f.shore_input.resize(count);
		f.shore_width = w;
		const uint8_t max_distance = uint8_t(std::max(1, 24 / f.step));
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				const uint8_t value = f.ground[size_t(y * 4) * f.width + x * 4] ? max_distance : 0;
				auto &previous = f.shore_input[y * w + x];
				changed |= previous != value;
				previous = value;
			}
		if (!changed) return;
		std::copy(f.shore_input.begin(), f.shore_input.end(), f.shore.begin());
		for (int pass = 0; pass < 2; ++pass)
		{
			const int direction = pass == 0 ? 1 : -1;
			for (int j = 0; j < h; ++j)
			{
				const int y = pass == 0 ? j : h - 1 - j;
				for (int i = 0; i < w; ++i)
				{
					const int x = pass == 0 ? i : w - 1 - i;
					auto &d = f.shore[y * w + x];
					if (i != 0) d = uint8_t(std::min<int>(d, f.shore[y * w + x - direction] + 1));
					if (j != 0) d = uint8_t(std::min<int>(d, f.shore[(y - direction) * w + x] + 1));
				}
			}
		}
	}

	// Copy the same even-indexed samples as the scalar water mask. Use only
	// complete blocks: a depth row may wrap in the middle of a sample pair.
	void copy_even_samples(uint16_t *dst, const uint16_t *src, size_t pixels)
	{
		size_t x = 0;
		for (; x + 16 <= pixels; x += 16)
		{
			const auto lo = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + x));
			const auto hi = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + x + 8));
			const auto even_lo = _mm_srai_epi32(_mm_slli_epi32(lo, 16), 16);
			const auto even_hi = _mm_srai_epi32(_mm_slli_epi32(hi, 16), 16);
			_mm_storeu_si128(reinterpret_cast<__m128i *>(dst + x / 2), _mm_packs_epi32(even_lo, even_hi));
		}
		for (; x < pixels; x += 2) dst[x / 2] = src[x];
	}

	template <output_mode mode>
	void sample_water_pixels(frame &f, const rect &view, const rect &window, const depth_ring &z,
		const surface_read &background, const surface_read *foreground)
	{
		const int w = view.width;
		const size_t count = f.ground.size();
		const size_t ring_count = size_t(z.bytes) / 2;
		const int first_row = (view.y + f.step - 1) / f.step;
		const int last_row = (view.y + view.height + f.step - 1) / f.step;
		// The copy below replaces every sample within the viewport.
		auto prepare_rows = [&](std::vector<uint16_t> &buffer, uint16_t outside)
		{
			buffer.resize(count);
			std::fill_n(buffer.begin(), size_t(first_row) * f.width, outside);
			std::fill(buffer.begin() + size_t(last_row) * f.width, buffer.end(), outside);
		};
		if (needs_depth(mode)) prepare_rows(f.z, UINT16_MAX);
		if (mode == output_mode::direct_reflections) prepare_rows(f.reflection_scene, 0);
		for (int gy = first_row; gy < last_row; ++gy)
		{
			const int y = gy * f.step;
			const size_t src = (size_t(z.offset) / 2 + size_t(y - view.y) * w) % ring_count;
			const size_t n = std::min(size_t(w), ring_count - src);
			const size_t row = size_t(gy) * f.width;
			const auto *under = background.row(y);
			const auto *over = mode == output_mode::legacy ? foreground->row(y) : nullptr;
			if (!direct(mode))
			{
				std::copy_n(z.head + src, n, f.z.data() + row);
				std::copy_n(z.head, size_t(w) - n, f.z.data() + row + n);
			}
			else if (mode == output_mode::direct_reflections)
			{
				// The native terrain surface contains terrain, bridges and
				// cached buildings before the mouse and late HUD are drawn.
				if (f.step == 2)
				{
					copy_even_samples(f.reflection_scene.data() + row, under, w);
					auto *dest = f.z.data() + row;
					copy_even_samples(dest, z.head + src, n);
					if (n < size_t(w))
					{
						const size_t skip = n & 1;
						copy_even_samples(dest + (n + 1) / 2, z.head + skip, w - n - skip);
					}
				}
				else
				{
					for (int gx = 0; gx < f.width; ++gx)
					{
						const size_t x = size_t(gx) * f.step;
						f.z[row + gx] = z.head[x < n ? src + x : x - n];
						f.reflection_scene[row + gx] = under[x];
					}
				}
			}
			auto *top_mask = direct(mode) ? nullptr : f.top.data() + size_t(y) * window.width;
			if (top_mask) std::fill_n(top_mask, w, uint8_t(0));
			for (size_t k = f.first_span[gy]; k < f.first_span[gy + 1]; ++k)
			{
				const auto span = f.sample_spans[k];
				for (int gx = span.begin; gx < span.end; ++gx)
				{
					const int x = gx * f.step;
					const size_t index = row + gx;
					const auto ground = f.ground[index];
					if (ground == bridge_deck)
					{
						if (top_mask) top_mask[x] = 255;
						continue;
					}
					if (!ground) continue;
					const auto color = mode == output_mode::direct_reflections ? f.reflection_scene[index] : under[x];
					if (!color) continue;
					const uint16_t plane = f.water_plane[index];
					const bool foundation = ground == covered_water || ground == covered_shore_water;
					const uint8_t foundation_color = foundation ? f.foundation_colors[color] : 0;
					// Native bridge shadows can write one Z unit in front of the
					// ground. Accept that bias only inside the SHP shadow on water.
					const bool shadow_bias = f.bridge_shadow[index] && f.foundation_colors[color];
					const uint16_t actual_depth = needs_depth(mode) ? f.z[index] : z.head[size_t(x) < n ? src + x : x - n];
					if ((foundation && (!foundation_color || plane == UINT16_MAX)) || (over && color != over[x]) ||
						(plane != UINT16_MAX && actual_depth + int(shadow_bias) < plane))
					{
						if (top_mask) top_mask[x] = 255;
						continue;
					}
					if (direct(mode) && water_sample_luminance(color) > f.water_luminance_limit)
						continue;
					++f.water_pixels;
					f.shore_pixels += ground == shore_water || ground == covered_shore_water;
					const int distance = f.shore[(gy / 4) * ((f.width + 3) / 4) + gx / 4];
					const int ratio = 256 - 3 * std::min(24, distance * f.step);
					if (direct(mode))
					{
						const int mask = std::min(ratio, 255);
						f.water_mask[index] = uint8_t(f.bridge_shadow[index] || foundation_color == 1 ? mask / 2 : mask);
						f.water_colors[color] = 255;
					}
					else
					{
						const int b = (color & 31) * 255 / 31;
						const int g = ((color >> 5) & 63) * 255 / 63;
						const int r = (color >> 11) * 255 / 31;
						f.water[index] = {uint8_t(b), uint8_t(g), uint8_t(r), 255};
						f.water_depth[index] = {uint8_t(b * ratio / 256), uint8_t(g * ratio / 256), uint8_t(r * ratio / 256), 255};
					}
				}
			}
		}
	}

	bool capture_frame(frame &f, const capture_view *zoom, const presentation_view &present)
	{
		f.in_scenario = at<uint8_t>(0xA8ED5C) != 0; // ScenarioStarted
		if (!f.in_scenario)
		{
			for (auto &shape : bridge_shapes) shape.file = nullptr;
			return false;
		}
		const auto view = zoom ? zoom->source : at<rect>(0x886FA0);
		const auto window = at<rect>(0x886FB0);
		const auto *z = at<const depth_ring *>(0x887644);
		const auto *tactical = at<const void *>(0x887324);
		const auto *cells = at<const void *const *>(0x87F7E8 + 0x13C);
		const int w = present.source_width, h = present.source_height;
		if (window.width < 320 || window.height < 240 || window.width > 4096 || window.height > 2160 ||
			view.x != 0 || view.y < 0 || view.width != w || view.height > h || view.height <= 0 || view.y + view.height > h ||
			w <= 0 || h <= 0 || w > 16384 || h > 16384 || present.destination.width <= 0 || present.destination.height <= 0 ||
			!readable(tactical, 0xC0) || !readable(z, sizeof(*z)) || !readable(cells, 512 * 512 * sizeof(void *)) ||
			z->width != view.width || z->height != view.height || z->bytes != view.width * view.height * 2 ||
			z->offset < 0 || z->offset >= z->bytes || (z->offset & 1) ||
			reinterpret_cast<uintptr_t>(z->tail) - reinterpret_cast<uintptr_t>(z->head) != unsigned(z->bytes) ||
			!readable(z->head, z->bytes))
			return false;

		// The temporary and final compositing surfaces use the native RGB565
		// color contract. Tiled background color is captured before foreground
		// objects, while Z is copied from the final frame's native ring.
		if (at<int>(0x8A0DD0) != 11 || at<int>(0x8A0DE0) != 5 || at<int>(0x8A0DD8) != 0)
			return false;
		void *const background_surface = zoom ? zoom->terrain : at<void *>(0x8872FC);
		void *const foreground_surface = zoom ? zoom->world : at<void *>(0x88731C);
		if (background_surface == foreground_surface) return false;
		const surface_read background(background_surface, w, h);
		if (!background) return false;
		std::optional<surface_read> foreground;
		if (!direct(f.mode))
		{
			foreground.emplace(foreground_surface, w, h);
			if (!*foreground) return false;
		}

		const int width_step = (2 * w + present.destination.width - 1) / present.destination.width;
		const int height_step = (2 * h + present.destination.height - 1) / present.destination.height;
		f.step = direct(f.mode) ? std::max({2, width_step, height_step}) : 1;
		f.width = (w + f.step - 1) / f.step;
		f.height = (h + f.step - 1) / f.step;
		f.window_width = window.width;
		f.window_height = window.height;
		f.presentation = present;
		f.camera = present.camera;
		if (std::abs(int64_t(f.camera.x)) > 65536 || std::abs(int64_t(f.camera.y)) > 65536)
			return false;
		LARGE_INTEGER raster_start;
		QueryPerformanceCounter(&raster_start);
		const size_t count = size_t(f.width) * f.height;
		if (direct(f.mode))
			f.water_mask.assign(count, 0);
		else
		{
			f.water.assign(count, {});
			f.water_depth.assign(count, {});
			f.top.assign(size_t(window.width) * window.height, uint8_t(255));
		}
		f.ground.assign(count, 0);
		f.water_plane.assign(count, UINT16_MAX);
		f.shore_candidates.clear();
		f.bridge_spans.clear();
		f.bridge_shadow_spans.clear();
		f.water_pixels = f.shore_pixels = 0;
		f.has_water_foundation = false;
		const bool water_visible = f.step == 2 ? raster_water<2>(f, view, cells, *z) : raster_water<0>(f, view, cells, *z);
		if (!water_visible && direct(f.mode))
			return true; // The consumer unbinds the effect when water_pixels is zero.
		protect_bridge_decks(f);
		find_sample_spans(f);
		const auto shore_start = raster_timing.record("terrain and bridges", raster_start.QuadPart);
		include_visible_shore(f, view, background, *z);
		make_shore_distance(f);
		const auto sample_start = shore_timing.record("shore and distance", shore_start);
		if (f.mode == output_mode::direct_reflections)
			sample_water_pixels<output_mode::direct_reflections>(f, view, window, *z, background, nullptr);
		else if (f.mode == output_mode::direct)
			sample_water_pixels<output_mode::direct>(f, view, window, *z, background, nullptr);
		else
			sample_water_pixels<output_mode::legacy>(f, view, window, *z, background, &*foreground);
		if (zoom && zoom->area_sampled && direct(f.mode))
		{
			// Area averaging can land one RGB565 step away from a captured
			// water color. The shader already checks the adjacent green steps.
			const auto sampled_colors = f.water_colors;
			for_each_water_color(sampled_colors, [&](unsigned color) {
				const int blue = color & 31;
				const int red = color >> 11;
				for (int b = std::max(0, blue - 1); b <= std::min(31, blue + 1); ++b)
					for (int r = std::max(0, red - 1); r <= std::min(31, red + 1); ++r)
						f.water_colors[(r << 11) | (color & 0x7E0) | b] = 255;
			});
		}
		// The live frame may contain the native half-bright shadow even
		// where the captured terrain sample supplied its lit color.
		if (direct(f.mode) && (!f.bridge_shadow_spans.empty() || f.has_water_foundation))
			for_each_water_color(f.water_colors, [&](unsigned color) {
				if (f.water_colors[color] == 255)
				{
					auto &half = f.water_colors[(color >> 1) & 0x7BEF];
					if (!half) half = 64; // Accepted only by shadowed mask pixels.
				}
			});
		sample_timing.record("scene samples and water mask", sample_start);
		return true;
	}

	void __fastcall on_game_blit(void *self, void *)
	{
		// ReShade can disable all effects before it dispatches begin_effects.
		if (requested.load(std::memory_order_relaxed) && GetTickCount64() - last_effect.load(std::memory_order_relaxed) < 500)
		{
			const DWORD thread = GetCurrentThreadId();
			DWORD unassigned = 0;
			frame_thread.compare_exchange_strong(unassigned, thread, std::memory_order_relaxed);
			if (thread == frame_thread.load(std::memory_order_relaxed))
			{
				readable_regions.fill({});
				const auto now = GetTickCount64();
				const auto mode = wanted_output.load(std::memory_order_relaxed);
				const auto window = at<rect>(0x886FB0);
				const bool active = at<uint8_t>(0xA8ED5C) != 0;
				const auto *tactical = at<const void *>(0x887324);
				capture_view zoom;
				const auto query = kaleidoscope_water_query();
				if (!query) { original_blit(self); return; }
				const bool zoomed = active && direct(mode) && query(&zoom, sizeof(zoom)) != 0;
				const point camera = zoomed ? zoom.camera :
					(active && readable(tactical, 0xC0) ? field<point>(tactical, 0xB8) : point {});
				const auto destination = zoomed ? zoom.destination : rect {0, 0, window.width - 168, window.height - 32};
				const presentation_view present {destination, zoomed ? zoom.source.width : destination.width,
					zoomed ? zoom.source.height : destination.height, camera};
				const uint64_t packed_camera = uint64_t(uint32_t(camera.x)) | (uint64_t(uint32_t(camera.y)) << 32);

				static ULONGLONG last_capture_at = 0;
				static uint64_t last_camera = 0;
				static rect last_window = {};
				static presentation_view last_view;
				static output_mode last_mode = output_mode::legacy;
				static bool was_active = false;
				static bool have_scene_camera = false;
				if (!active) have_scene_camera = false;
				const bool changed = active != was_active || mode != last_mode ||
					window.width != last_window.width || window.height != last_window.height ||
					present.source_width != last_view.source_width || present.source_height != last_view.source_height;
				if (changed || (active && (!direct(mode) || packed_camera != last_camera || now - last_capture_at >= 100)))
				{
					capture.mode = mode;
					LARGE_INTEGER start;
					QueryPerformanceCounter(&start);
					try { capture.valid = capture_frame(capture, zoomed ? &zoom : nullptr, present); }
					catch (...) { capture.valid = false; }
					if (capture.valid)
					{
						if (!have_scene_camera)
						{
							scene_camera.store(packed_camera, std::memory_order_relaxed);
							have_scene_camera = true;
						}
						capture_timing.record("capture", start.QuadPart);
					}
					last_capture_at = GetTickCount64();
					last_camera = packed_camera;
					last_window = window;
					last_view = present;
					last_mode = mode;
					was_active = active;
					std::lock_guard lock(frame_mutex);
					display_view = active ? present : presentation_view {};
					capture.serial = ++serial;
					capture.captured_at = last_capture_at;
					std::swap(latest, capture);
				}
				else
				{
					std::lock_guard lock(frame_mutex);
					display_view = active ? present : presentation_view {};
				}
			}
		}
		original_blit(self);
	}

	void install_capture()
	{
		if (hook_attempted) return;
		hook_attempted = true;
		const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
		if (base != 0x400000) return;
		const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
		const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
		if (nt->FileHeader.TimeDateStamp != 0x3BDF544E || nt->OptionalHeader.SizeOfImage != 0x793000)
		{
			reshade::log::message(reshade::log::level::warning, "YR Water: unsupported game image.");
			return;
		}
		constexpr uint8_t native[] = {0xA0,0xF0,0x0D,0x8A,0x00,0x81,0xEC,0xC0,0,0,0};
		if (std::memcmp(blit_entry, native, sizeof(native)) != 0)
		{
			reshade::log::message(reshade::log::level::warning, "YR Water: display capture entry already modified.");
			return;
		}
		const auto status = MH_Initialize();
		if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) return;
		if (MH_CreateHook(blit_entry, &on_game_blit, reinterpret_cast<void **>(&original_blit)) != MH_OK)
			return;
		if (MH_EnableHook(blit_entry) != MH_OK)
		{
			MH_RemoveHook(blit_entry);
			original_blit = nullptr;
			return;
		}
		// Keep the code resident as long as the game's entry can call it.
		HMODULE pinned;
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
			reinterpret_cast<LPCWSTR>(&on_game_blit), &pinned))
		{
			MH_RemoveHook(blit_entry);
			original_blit = nullptr;
			return;
		}
		reshade::log::message(reshade::log::level::info, "YR Water: native capture ready.");
	}

	struct binding
	{
		const char *name;
		resource texture;
		resource_view view;
		std::vector<uint8_t> uploaded = {};
	};
	std::array bindings {binding{"WATER", {}, {}}, binding{"WATERDEPTH", {}, {}},
		binding{"TOPMASK", {}, {}}, binding{"ZBUFFER", {}, {}}, binding{"WATERPALETTE", {}, {}},
		binding{"WATERWORLD", {}, {}}};
	effect_runtime *owner = nullptr;
	uint64_t consumed = 0;
	bool textures_valid = false;
	bool bound = false;
	unsigned texture_width = 0, texture_height = 0;
	int texture_mask_width = 0, texture_mask_height = 0;
	output_mode texture_mode = output_mode::legacy;
		bool reported = false;
	bool shore_reported = false;
	bool capture_failure_reported = false;
	bool upload_failure_reported = false;

	void destroy_bindings(effect_runtime *runtime)
	{
		if (runtime != owner) return;
		requested.store(false, std::memory_order_relaxed);
		if (bindings[0].texture != 0) runtime->get_command_queue()->wait_idle();
		for (auto &binding : bindings)
		{
			if (bound) runtime->update_texture_bindings(binding.name, {}, {});
			runtime->get_device()->destroy_resource_view(binding.view);
			runtime->get_device()->destroy_resource(binding.texture);
			binding.view = {};
			binding.texture = {};
			binding.uploaded.clear();
		}
		owner = nullptr;
		consumed = 0;
		textures_valid = false;
		bound = false;
		texture_width = texture_height = 0;
	}

	bool upload_frame(effect_runtime *runtime, const frame &f)
	{
		auto *device = runtime->get_device();
		const void *water = direct(f.mode) ? static_cast<const void *>(f.water_mask.data()) : f.water.data();
		const std::array<const void *, 6> data {water, f.water_depth.data(), f.top.data(), f.z.data(),
			f.water_colors.data(), f.reflection_scene.data()};
		for (size_t i = 0; i < bindings.size(); ++i)
		{
			if ((direct(f.mode) && (i == 1 || i == 2)) || (i == 3 && !needs_depth(f.mode)) ||
				(i == 4 && !direct(f.mode)) || (i == 5 && f.mode != output_mode::direct_reflections)) continue;
			auto &binding = bindings[i];
			const unsigned w = i == 4 ? 256 : (i == 2 ? f.window_width : f.width);
			const unsigned h = i == 4 ? 256 : (i == 2 ? f.window_height : f.height);
			const bool byte_mask = i == 2 || i == 4 || (i == 0 && direct(f.mode));
			const auto fmt = i == 3 ? format::l16_unorm : (i == 5 ? format::b5g6r5_unorm :
				(byte_mask ? format::l8_unorm : format::b8g8r8a8_unorm));
			if (binding.texture == 0)
			{
				if (!device->create_resource(resource_desc(w, h, 1, 1, fmt, 1, memory_heap::default_,
					resource_usage::shader_resource, resource_flags::dynamic), nullptr, resource_usage::shader_resource, &binding.texture))
					return false;
			}
			if (binding.view == 0 && !device->create_resource_view(binding.texture, resource_usage::shader_resource,
				resource_view_desc(fmt), &binding.view)) return false;
			subresource_data mapped = {};
			const unsigned pitch = w * ((i == 3 || i == 5) ? 2 : (byte_mask ? 1 : 4));
			const size_t bytes = size_t(pitch) * h;
			const auto *source = static_cast<const uint8_t *>(data[i]);
			if (direct(f.mode) && binding.uploaded.size() == bytes &&
				std::memcmp(binding.uploaded.data(), source, bytes) == 0) continue;
			if (!device->map_texture_region(binding.texture, 0, nullptr, map_access::write_discard, &mapped))
				return false;
			const bool valid = mapped.data != nullptr && mapped.row_pitch >= pitch;
			if (valid && mapped.row_pitch == pitch)
				std::memcpy(mapped.data, source, bytes);
			else if (valid)
				for (unsigned y = 0; y < h; ++y)
					std::memcpy(static_cast<uint8_t *>(mapped.data) + size_t(y) * mapped.row_pitch,
						source + size_t(y) * pitch, pitch);
			device->unmap_texture_region(binding.texture, 0);
			if (!valid) { binding.uploaded.clear(); return false; }
			if (direct(f.mode)) binding.uploaded.assign(source, source + bytes);
		}
		return true;
	}

	void update_effect(effect_runtime *runtime, command_list *, resource_view, resource_view)
	{
		constexpr char effect[] = "show_water_depth.fx";
		const auto technique = runtime->find_technique(effect, "ShowWaterDepthMap");
		if (technique == 0 || runtime->get_device()->get_api() != device_api::d3d9 || (owner && owner != runtime))
			return;
		owner = runtime;
		const bool enabled = runtime->get_technique_state(technique);
		const bool capture_enabled = enabled && kaleidoscope_water_query() != nullptr;
		requested.store(capture_enabled, std::memory_order_relaxed);
		if (!capture_enabled)
		{
			if (enabled)
			{
				const float inactive = 0.0f;
				if (const auto handle = runtime->find_uniform_variable(effect, "is_in_game"); handle != 0)
					runtime->set_uniform_value_float(handle, &inactive, 1);
			}
			if (bound)
				for (const auto &binding : bindings) runtime->update_texture_bindings(binding.name, {}, {});
			bound = false;
			return;
		}
		const auto reflection_setting = runtime->find_uniform_variable(effect, "yr_water_ssr");
		bool reflections = false;
		if (reflection_setting != 0)
			runtime->get_uniform_value_bool(reflection_setting, &reflections, 1);
		const auto mode = reflection_setting == 0 ? output_mode::legacy :
			(reflections ? output_mode::direct_reflections : output_mode::direct);
		wanted_output.store(mode, std::memory_order_relaxed);
		install_capture();
		last_effect.store(GetTickCount64(), std::memory_order_relaxed);
		uint32_t w = 0, h = 0;
		runtime->get_screenshot_width_and_height(&w, &h);
		static presentation_view presented;
		{
			std::lock_guard lock(frame_mutex);
			presented = display_view;
			if (latest.serial > upload.serial && (latest.valid || !latest.in_scenario))
				std::swap(latest, upload);
		}
		bool valid = upload.valid && upload.mode == mode && GetTickCount64() - upload.captured_at <= 500 &&
			unsigned(upload.window_width) == w && unsigned(upload.window_height) == h;
		if (!valid && upload.serial != 0 && !capture_failure_reported)
		{
			capture_failure_reported = true;
			reshade::log::message(reshade::log::level::warning, "YR Water: waiting for an active scenario and matching tactical/backbuffer layout.");
		}
		valid = valid && upload.water_pixels != 0;
		if (direct(mode))
			valid = valid && upload.presentation.source_width == presented.source_width &&
				upload.presentation.source_height == presented.source_height;
		// Swapchain reset destroys the resources. A repeated presentation can
		// reuse the prior upload without touching game memory or the GPU texture.
		if (valid && upload.serial != consumed)
		{
			if (texture_width != w || texture_height != h || texture_mode != mode ||
				texture_mask_width != upload.width || texture_mask_height != upload.height)
			{
				destroy_bindings(runtime);
				owner = runtime;
				texture_width = w;
				texture_height = h;
				texture_mode = mode;
				texture_mask_width = upload.width;
				texture_mask_height = upload.height;
				reported = false;
				requested.store(true, std::memory_order_relaxed);
			}
			consumed = upload.serial;
			LARGE_INTEGER start;
			QueryPerformanceCounter(&start);
			textures_valid = upload_frame(runtime, upload);
			if (textures_valid) upload_timing.record("upload", start.QuadPart);
			if (!textures_valid && !upload_failure_reported)
			{
				upload_failure_reported = true;
				reshade::log::message(reshade::log::level::warning, "YR Water: unable to allocate or upload Direct3D 9 textures.");
			}
			if (textures_valid && upload.shore_pixels && !shore_reported)
			{
				shore_reported = true;
				reshade::log::message(reshade::log::level::info, "YR Water: mixed shoreline water pixels uploaded.");
			}
			if (textures_valid && upload.water_pixels && !reported)
			{
				reported = true;
				reshade::log::message(reshade::log::level::info, mode == output_mode::direct ?
					"YR Water: half-resolution water mask and color lookup uploaded (object reflections off)." :
					(mode == output_mode::direct_reflections ?
					"YR Water: half-resolution water, depth and terrain reflection inputs uploaded." :
					"YR Water: water and native depth inputs uploaded."));
			}
		}
		valid = valid && textures_valid;
		if (valid != bound)
		{
			for (const auto &binding : bindings)
				runtime->update_texture_bindings(binding.name, valid ? binding.view : resource_view {}, valid ? binding.view : resource_view {});
			bound = valid;
		}
		const point current = direct(mode) ? presented.camera : upload.camera;
		if (direct(mode))
		{
			const auto &area = presented.destination;
			const float viewport[] = {float(area.x), float(area.y), float(area.width), float(area.height)};
			const float camera_size[] = {float(presented.source_width), float(presented.source_height),
				float(upload.width * upload.step), float(upload.height * upload.step)};
			if (const auto uniform = runtime->find_uniform_variable(effect, "yr_viewport"); uniform != 0)
				runtime->set_uniform_value_float(uniform, viewport, 4);
			if (const auto uniform = runtime->find_uniform_variable(effect, "yr_camera_size"); uniform != 0)
				runtime->set_uniform_value_float(uniform, camera_size, 4);
		}
		const float camera[] = {float(current.x), float(current.y)};
		const auto origin = scene_camera.load(std::memory_order_relaxed);
		const float sun_origin[] = {float(int32_t(uint32_t(origin))), float(int32_t(uint32_t(origin >> 32)))};
		if (const auto handle = runtime->find_uniform_variable(effect, "yr_sun_origin"); handle != 0)
			runtime->set_uniform_value_float(handle, sun_origin, 2);
		const float mask_offset[] = {float(current.x - upload.camera.x), float(current.y - upload.camera.y)};
		const float offset[] = {0.0f, 0.0f};
		if (const auto handle = runtime->find_uniform_variable(effect, "yr_mask_offset"); handle != 0)
			runtime->set_uniform_value_float(handle, mask_offset, 2);
		const float in_game = valid ? 1.0f : 0.0f;
		runtime->set_uniform_value_float(runtime->find_uniform_variable(effect, "topcrd"), camera, 2);
		runtime->set_uniform_value_float(runtime->find_uniform_variable(effect, "surface_offsets"), offset, 2);
		runtime->set_uniform_value_float(runtime->find_uniform_variable(effect, "is_in_game"), &in_game, 1);
	}
}

extern "C" __declspec(dllexport) const char *NAME = "YR Water Depth";
extern "C" __declspec(dllexport) const char *DESCRIPTION = "Provides Yuri's Revenge terrain inputs for show_water_depth.fx.";

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
	if (reason == DLL_PROCESS_ATTACH)
	{
		if (!reshade::register_addon(module)) return FALSE;
		reshade::register_event<reshade::addon_event::reshade_begin_effects>(update_effect);
		reshade::register_event<reshade::addon_event::destroy_effect_runtime>(destroy_bindings);
	}
	else if (reason == DLL_PROCESS_DETACH && reserved == nullptr)
	{
		requested.store(false, std::memory_order_relaxed);
		if (original_blit) MH_RemoveHook(blit_entry);
		reshade::unregister_addon(module);
	}
	return TRUE;
}
