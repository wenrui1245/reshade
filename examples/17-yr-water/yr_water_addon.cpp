/* SPDX-License-Identifier: BSD-3-Clause */
#include <reshade.hpp>
#include <MinHook.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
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

	struct frame
	{
		bool valid = false;
		int width = 0, height = 0, window_width = 0, window_height = 0;
		point camera = {};
		uint64_t serial = 0;
		ULONGLONG captured_at = 0;
		std::vector<pixel> water, water_depth;
		std::vector<uint8_t> top;
		std::vector<uint16_t> z;
		std::vector<uint16_t> water_plane;
		std::vector<uint8_t> ground, shore;
		unsigned water_pixels = 0;
	};
	frame capture, latest, upload;
	std::mutex frame_mutex;
	std::atomic<bool> requested = false;
	std::atomic<ULONGLONG> last_effect = 0;
	std::atomic<DWORD> frame_thread = 0;
	uint64_t serial = 0;
	using blit_display = void (__thiscall *)(void *);
	blit_display original_blit = nullptr;
	void *const blit_entry = reinterpret_cast<void *>(0x4F45B0);
	bool hook_attempted = false;

	template <typename T> const T &at(uintptr_t address) { return *reinterpret_cast<const T *>(address); }
	template <typename T> const T &field(const void *object, uintptr_t offset)
	{
		return at<T>(reinterpret_cast<uintptr_t>(object) + offset);
	}

	bool readable(const void *p, size_t length)
	{
		MEMORY_BASIC_INFORMATION region;
		const uintptr_t address = reinterpret_cast<uintptr_t>(p);
		if (!p || !VirtualQuery(p, &region, sizeof(region)) || region.State != MEM_COMMIT ||
			(region.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
			return false;
		const auto offset = address - reinterpret_cast<uintptr_t>(region.BaseAddress);
		return offset <= region.RegionSize && length <= region.RegionSize - offset;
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

	struct tile_depth { const uint8_t *pixels = nullptr; uint16_t base = 0; };

	tile_depth get_water_plane(const void *cell, int screen_y, const depth_ring &z)
	{
		// Simple, non-variant TMP only. More complex tiles still use the
		// terrain classification and the layer-color comparison below.
		const int index = field<int>(cell, 0x38);
		const int count = at<int>(0xA8ED38);
		const auto *const types = at<const void *const *>(0xA8ED2C);
		if (index < 0 || index >= count || index == 0xFFFF || count > 65536 || !types ||
			!readable(types + index, sizeof(void *)))
			return {};
		const void *type = types[index];
		if (!readable(type, 0x2F4) || field<int>(type, 0x2F0) > 1) return {};
		const void *image = field<const void *>(type, 0xA4);
		if (!readable(image, 0x10)) return {};
		const int cols = field<int>(image, 0), rows = field<int>(image, 4);
		if (cols <= 0 || rows <= 0 || cols > 32 || rows > 32) return {};
		const int sub = field<uint8_t>(cell, 0x11A) % (cols * rows);
		const auto *slot = reinterpret_cast<const void *const *>(static_cast<const uint8_t *>(image) + 0x10) + sub;
		if (!readable(slot, sizeof(*slot))) return {};
		const void *record = *slot;
		if (!readable(record, 0x34) || (field<uint8_t>(record, 0x24) & 2) == 0) return {};
		const int offset = field<int>(record, 0xC);
		if (offset < 0x34 || offset > 65536) return {};
		const auto *pixels = static_cast<const uint8_t *>(record) + offset;
		if (!readable(pixels, 900)) return {};
		return {pixels, uint16_t(z.scroll_base + z.bounds.y - screen_y - field<uint16_t>(image, 0xC))};
	}

	void raster_water(frame &f, const rect &view, const void *const *cells, const depth_ring &z)
	{
		// A YR ground tile has 29 packed scanlines, 4 pixels at its tips and
		// 60 at the center. Match the ordinary terrain projection and draw order.
		const int first_sum = floor_div(f.camera.y - 44, 15);
		const int last_sum = floor_div(f.camera.y + view.height + 15 * 127, 15);
		const int first_difference = floor_div(f.camera.x - 30, 30);
		const int last_difference = floor_div(f.camera.x + view.width + 30, 30);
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
				if (top >= view.y + view.height || top + 29 <= view.y)
					continue;
				// The renderer stores Land at +ECh (Water = 2). Use its own
				// visibility flag and shroud query, also used for water twinkles.
				using shroud_fn = bool (__thiscall *)(const void *);
				const bool water = field<int>(cell, 0xEC) == 2 && (field<uint8_t>(cell, 0x12C) & 0x10) &&
					!reinterpret_cast<shroud_fn>(0x487950)(cell);
				const bool covered = (field<uint32_t>(cell, 0x124) & 0x80) || (field<uint32_t>(cell, 0x140) & 0x500);
				const auto depth = water && !covered ? get_water_plane(cell, top, z) : tile_depth {};
				for (int row = std::max(0, view.y - top); row < std::min(29, view.y + view.height - top); ++row)
				{
					const int inset = 2 * std::abs(row - 14);
					const int begin = std::max(left + inset, view.x);
					const int end = std::min(left + 60 - inset, view.x + view.width);
					if (begin >= end) continue;
					const size_t dst = size_t(top + row) * f.width + begin;
					std::fill_n(f.ground.data() + dst, end - begin, uint8_t(water ? (covered ? 2 : 1) : 0));
					if (depth.pixels)
					{
						const int packed_row = row <= 14 ? 2 * row * (row + 1) : 900 - 2 * (29 - row) * (30 - row);
						const auto *source = depth.pixels + packed_row + begin - left - inset;
						for (int n = 0; n < end - begin; ++n) f.water_plane[dst + n] = uint16_t(depth.base + source[n]);
					}
					else
						std::fill_n(f.water_plane.data() + dst, end - begin, UINT16_MAX);
				}
			}
		}
	}

	void make_shore_distance(frame &f)
	{
		// Screen distance to the nearest dry sample, at quarter resolution.
		// Build it from terrain before excluding ships and UI, so they never
		// create false shores. The game has no seabed depth field.
		const int w = (f.width + 3) / 4, h = (f.height + 3) / 4;
		f.shore.resize(size_t(w) * h);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				f.shore[y * w + x] = f.ground[size_t(y * 4) * f.width + x * 4] ? 24 : 0;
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

	bool capture_frame(frame &f)
	{
		if (!at<uint8_t>(0xA8ED5C)) // ScenarioStarted
			return false;
		const auto view = at<rect>(0x886FA0);
		const auto window = at<rect>(0x886FB0);
		const auto *z = at<const depth_ring *>(0x887644);
		const auto *tactical = at<const void *>(0x887324);
		const auto *cells = at<const void *const *>(0x87F7E8 + 0x13C);
		// The original FX expresses its smaller texture sizes as W-168/H-32.
		// This revision supports the corresponding unscaled tactical layout.
		const int w = window.width - 168, h = window.height - 32;
		if (window.width < 320 || window.height < 240 || window.width > 4096 || window.height > 2160 ||
			view.x != 0 || view.y < 0 || view.width != w || view.height > h || view.height <= 0 || view.y + view.height > h ||
			!readable(tactical, 0xB8) || !readable(z, sizeof(*z)) || !readable(cells, 512 * 512 * sizeof(void *)) ||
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
		void *const background_surface = at<void *>(0x8872FC);
		void *const foreground_surface = at<void *>(0x88731C);
		if (background_surface == foreground_surface) return false;
		const surface_read background(background_surface, w, h);
		const surface_read foreground(foreground_surface, w, h);
		if (!background || !foreground)
			return false;

		f.width = w;
		f.height = h;
		f.window_width = window.width;
		f.window_height = window.height;
		f.camera = field<point>(tactical, 0xB0);
		if (std::abs(int64_t(f.camera.x)) > 65536 || std::abs(int64_t(f.camera.y)) > 65536)
			return false;
		const size_t count = size_t(w) * h;
		f.water.assign(count, {});
		f.water_depth.assign(count, {});
		f.ground.assign(count, 0);
		f.z.assign(count, 65535);
		f.water_plane.assign(count, UINT16_MAX);
		f.top.assign(size_t(window.width) * window.height, uint8_t(255));
		f.water_pixels = 0;
		raster_water(f, view, cells, *z);
		make_shore_distance(f);
		const size_t ring_count = size_t(z->bytes) / 2;
		for (int y = view.y; y < view.y + view.height; ++y)
		{
			const size_t src = (size_t(z->offset) / 2 + size_t(y - view.y) * w) % ring_count;
			const size_t n = std::min(size_t(w), ring_count - src);
			const size_t row = size_t(y) * w;
			std::copy_n(z->head + src, n, f.z.data() + row);
			std::copy_n(z->head, size_t(w) - n, f.z.data() + row + n);
			const auto *under = background.row(y), *over = foreground.row(y);
			auto *top_mask = f.top.data() + size_t(y) * window.width;
			std::fill_n(top_mask, w, uint8_t(0));
			for (int x = 0; x < w; ++x)
			{
				if (!f.ground[row + x] || !under[x])
					continue;
				const uint16_t plane = f.water_plane[row + x];
				if (f.ground[row + x] == 2 || under[x] != over[x] || (plane != UINT16_MAX && f.z[row + x] < plane))
				{
					top_mask[x] = 255;
					continue;
				}
				const auto color = under[x];
				const int b = (color & 31) * 255 / 31;
				const int g = ((color >> 5) & 63) * 255 / 63;
				const int r = (color >> 11) * 255 / 31;
				f.water[row + x] = {uint8_t(b), uint8_t(g), uint8_t(r), 255};
				++f.water_pixels;
				const int distance = f.shore[(y / 4) * ((w + 3) / 4) + x / 4];
				const int ratio = 256 - 3 * distance;
				f.water_depth[row + x] = {uint8_t(b * ratio / 256), uint8_t(g * ratio / 256), uint8_t(r * ratio / 256), 255};
			}
		}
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
				try { capture.valid = capture_frame(capture); }
				catch (...) { capture.valid = false; }
				std::unique_lock lock(frame_mutex, std::try_to_lock);
				if (lock.owns_lock())
				{
					capture.serial = ++serial;
					capture.captured_at = GetTickCount64();
					std::swap(latest, capture);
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

	struct binding { const char *name; resource texture; resource_view view; };
	std::array bindings {binding{"WATER", {}, {}}, binding{"WATERDEPTH", {}, {}},
		binding{"TOPMASK", {}, {}}, binding{"ZBUFFER", {}, {}}};
	effect_runtime *owner = nullptr;
	uint64_t consumed = 0;
	bool textures_valid = false;
	bool bound = false;
	unsigned texture_width = 0, texture_height = 0;
	bool reported = false;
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
		const std::array<const void *, 4> data {f.water.data(), f.water_depth.data(), f.top.data(), f.z.data()};
		for (size_t i = 0; i < bindings.size(); ++i)
		{
			auto &binding = bindings[i];
			const unsigned w = i == 2 ? f.window_width : f.width, h = i == 2 ? f.window_height : f.height;
			const auto fmt = i == 3 ? format::l16_unorm : (i == 2 ? format::l8_unorm : format::b8g8r8a8_unorm);
			if (binding.texture == 0)
			{
				if (!device->create_resource(resource_desc(w, h, 1, 1, fmt, 1, memory_heap::default_,
					resource_usage::shader_resource, resource_flags::dynamic), nullptr, resource_usage::shader_resource, &binding.texture) ||
					!device->create_resource_view(binding.texture, resource_usage::shader_resource, resource_view_desc(fmt), &binding.view))
					return false;
			}
			subresource_data mapped = {};
			const unsigned pitch = w * (i == 3 ? 2 : (i == 2 ? 1 : 4));
			if (!device->map_texture_region(binding.texture, 0, nullptr, map_access::write_discard, &mapped))
				return false;
			const bool valid = mapped.data != nullptr && mapped.row_pitch >= pitch;
			if (valid)
				for (unsigned y = 0; y < h; ++y)
					std::memcpy(static_cast<uint8_t *>(mapped.data) + size_t(y) * mapped.row_pitch,
						static_cast<const uint8_t *>(data[i]) + size_t(y) * pitch, pitch);
			device->unmap_texture_region(binding.texture, 0);
			if (!valid) return false;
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
		requested.store(enabled, std::memory_order_relaxed);
		if (!enabled)
		{
			if (bound)
				for (const auto &binding : bindings) runtime->update_texture_bindings(binding.name, {}, {});
			bound = false;
			return;
		}
		install_capture();
		last_effect.store(GetTickCount64(), std::memory_order_relaxed);
		uint32_t w = 0, h = 0;
		runtime->get_screenshot_width_and_height(&w, &h);
		{
			std::unique_lock lock(frame_mutex, std::try_to_lock);
			if (lock.owns_lock() && latest.serial > upload.serial)
				std::swap(latest, upload);
		}
		bool valid = upload.valid && GetTickCount64() - upload.captured_at <= 500 &&
			unsigned(upload.window_width) == w && unsigned(upload.window_height) == h;
		if (!valid && upload.serial != 0 && !capture_failure_reported)
		{
			capture_failure_reported = true;
			reshade::log::message(reshade::log::level::warning, "YR Water: waiting for an active scenario and matching tactical/backbuffer layout.");
		}
		valid = valid && upload.water_pixels != 0;
		// Swapchain reset destroys the resources. A repeated presentation can
		// reuse the prior upload without touching game memory or the GPU texture.
		if (valid && upload.serial != consumed)
		{
			if (texture_width != w || texture_height != h)
			{
				destroy_bindings(runtime);
				owner = runtime;
				texture_width = w;
				texture_height = h;
				requested.store(true, std::memory_order_relaxed);
			}
			consumed = upload.serial;
			textures_valid = upload_frame(runtime, upload);
			if (!textures_valid && !upload_failure_reported)
			{
				upload_failure_reported = true;
				reshade::log::message(reshade::log::level::warning, "YR Water: unable to allocate or upload Direct3D 9 textures.");
			}
			if (textures_valid && upload.water_pixels && !reported)
			{
				reported = true;
				reshade::log::message(reshade::log::level::info, "YR Water: first frame of water color, shore ratio, top mask and native Z uploaded.");
			}
		}
		valid = valid && textures_valid;
		if (valid != bound)
		{
			for (const auto &binding : bindings)
				runtime->update_texture_bindings(binding.name, valid ? binding.view : resource_view {}, valid ? binding.view : resource_view {});
			bound = valid;
		}
		const float camera[] = {float(upload.camera.x), float(upload.camera.y)};
		const float offset[] = {0.0f, 0.0f};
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
