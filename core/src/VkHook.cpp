// Vulkan support: the overlay and photo capture for Vulkan games and emulators.
//
// Hooks: the loader's exported vkCreateInstance / vkCreateDevice / vkCreateWin32SurfaceKHR (instance-level calls go
// through these trampolines), then on each new device the device-level functions the game will call (the pointers
// vkGetDeviceProcAddr hands it: driver or layer): vkGetDeviceQueue(2), vkCreateSwapchainKHR, vkDestroySwapchainKHR,
// vkQueuePresentKHR. Swapchains get TRANSFER_SRC added to their usage so photos can be copied out.
//
// At present: photomode's frame runs (Photomode::OnPresentVk), RendererVk records one command buffer that copies the
// image for a photo and draws the overlay, submitted on the present queue after the game's own semaphores; the
// present then waits on ours instead.
#include "VkHook.h"

#include "Hooks.h"
#include "Log.h"
#include "Photomode.h"
#include "Renderer.h"
#include "TimeHook.h"
#include "UniversalCameraVk.h"
#include "VideoRecorder.h"

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <imgui.h>
#include <imgui_impl_vulkan.h>
#include "VkDepth.h"

#include <chrono>


#include <MinHook.h>
#include <Windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <filesystem>
#include <fstream>
#include <functional>
#include <vector>

#include <atomic>
std::atomic<int> g_pmBlurTest{ 48 };  // default 16 + 32: per-pixel search and gather (the user 2026-11-28: the shared 2x2 versions looked much worse)
std::atomic<int> g_pmHalfBlur{ 1 };  // the live blur at half resolution at 1080p+ (`halfblur 0|1|2`: off, auto, always; 2026-11-30 / 12-01)
std::atomic<int> g_pmLightPass{ 1 };  // the light pass before the blur (`lightpass 0|1`, 2026-11-28)
// Low latency (the user 2026-11-27: "my mouse feels almost floaty when blur is on"): the present waits until the frame before has
// finished on the GPU, so a GPU-bound game (heavy blur) can't queue frames ahead of what is shown. `lowlat 0|1`.
std::atomic<int> g_pmLowLatency{ 1 };  // test switch (film.glsl flags 256 / 512)
namespace pm
{
	namespace vk
	{
		namespace
		{
			void StartFilmWarm(VkDevice dev, PFN_vkGetDeviceProcAddr gdpa, VkFormat swapFormat);  // (below the film shader)
			HMODULE g_loader = nullptr;
			// The warm-up's progress, for GetBlurLoad (the loading indicator)
			std::atomic<int>     g_blurState{ 0 }, g_blurStage{ 0 }, g_blurStages{ 0 };
			std::atomic<int64_t> g_blurT0{ 0 }, g_blurStageT0{ 0 };
			std::atomic<bool>    g_blurMeasured{ false };
			// Seconds each warm-up pipeline took to compile (film, accumulation, before frame generation x2). The defaults are an
			// ESTIMATE from the 2026-11-28 vkbench run (one film pipeline 40 s on the RTX 5070; accumulation ~45 % of that, as in
			// the game logs of the earlier shader); after a real compile (> 5 s) the measured times are kept in blur_warmup.txt
			// next to pm_core.dll and used next time.
			double g_blurExpect[4] = { 40.0, 18.0, 40.0, 40.0 };
			std::filesystem::path BlurTimesFile()
			{
				wchar_t buf[MAX_PATH]{};
				HMODULE self = nullptr;
				GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCWSTR>(&g_blurExpect), &self);
				GetModuleFileNameW(self, buf, MAX_PATH);
				return std::filesystem::path(buf).parent_path() / L"blur_warmup.txt";
			}
			std::atomic<bool> g_installed{ false };

			template <class T>
			T Export(const char* name) { return reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(g_loader, name))); }

			struct DeviceInfo
			{
				VkPhysicalDevice                     phys = VK_NULL_HANDLE;
				VkInstance                           instance = VK_NULL_HANDLE;
				std::vector<VkQueueFamilyProperties> families;
				PFN_vkGetDeviceProcAddr              gdpa = nullptr;
				uint32_t                             apiVersion = VK_API_VERSION_1_0;
			};
			struct QueueInfo
			{
				VkDevice device = VK_NULL_HANDLE;
				uint32_t family = 0;
			};
			struct SwapInfo
			{
				VkDevice             device = VK_NULL_HANDLE;
				VkFormat             format = VK_FORMAT_UNDEFINED;
				VkExtent2D           extent{};
				HWND                 hwnd = nullptr;
				bool                 transferSrc = false;
				std::vector<VkImage> images;
			};

			std::recursive_mutex                 g_lock;
			std::map<VkDevice, DeviceInfo>       g_devices;
			std::map<VkQueue, QueueInfo>         g_queues;
			std::map<VkSwapchainKHR, SwapInfo>   g_swaps;
			std::map<VkSurfaceKHR, HWND>         g_surfaces;
			VkInstance                           g_lastInstance = VK_NULL_HANDLE;
			uint32_t                             g_lastApi = VK_API_VERSION_1_0;
			std::map<VkPhysicalDevice, VkInstance> g_physInstance;

			// the frame being presented (present thread only, under the present mutex)
			struct Current
			{
				VkQueue              queue = VK_NULL_HANDLE;
				uint32_t             family = 0;
				VkDevice             device = VK_NULL_HANDLE;
				VkSwapchainKHR       swapchain = VK_NULL_HANDLE;
				uint32_t             image = 0;
				std::vector<VkSemaphore> waits;
				VkSemaphore          signal = VK_NULL_HANDLE;  // set by the renderer when it submitted work
			} g_cur;

			PFN_vkCreateInstance               oCreateInstance = nullptr;
			PFN_vkCreateDevice                 oCreateDevice = nullptr;
			PFN_vkCreateWin32SurfaceKHR        oCreateSurface = nullptr;
			PFN_vkEnumeratePhysicalDevices     oEnumPhys = nullptr;
			PFN_vkGetDeviceQueue               oGetQueue = nullptr;
			PFN_vkGetDeviceQueue2              oGetQueue2 = nullptr;
			PFN_vkCreateSwapchainKHR           oCreateSwap = nullptr;
			PFN_vkDestroySwapchainKHR          oDestroySwap = nullptr;
			PFN_vkQueuePresentKHR              oPresent = nullptr;
			std::vector<void*>                 g_hookedTargets;
			thread_local bool                  g_inPresent = false;

			bool HookOnce(void* target, void* detour, void** original, const char* name)
			{
				if (!target) return false;
				std::scoped_lock l(g_lock);
				if (std::find(g_hookedTargets.begin(), g_hookedTargets.end(), target) != g_hookedTargets.end()) return true;
				if (MH_CreateHook(target, detour, original) != MH_OK || MH_EnableHook(target) != MH_OK) {
					log::Info("vulkan: hook {} failed", name);
					return false;
				}
				g_hookedTargets.push_back(target);
				return true;
			}

			VKAPI_ATTR VkResult VKAPI_CALL HkCreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* a, VkInstance* out)
			{
				const VkResult r = oCreateInstance(ci, a, out);
				if (r == VK_SUCCESS && out) {
					std::scoped_lock l(g_lock);
					g_lastInstance = *out;
					g_lastApi = ci && ci->pApplicationInfo && ci->pApplicationInfo->apiVersion ? ci->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
				}
				return r;
			}

			VKAPI_ATTR VkResult VKAPI_CALL HkEnumPhys(VkInstance inst, uint32_t* n, VkPhysicalDevice* out)
			{
				const VkResult r = oEnumPhys(inst, n, out);
				if ((r == VK_SUCCESS || r == VK_INCOMPLETE) && out && n) {
					std::scoped_lock l(g_lock);
					for (uint32_t i = 0; i < *n; ++i) g_physInstance[out[i]] = inst;
				}
				return r;
			}

			VKAPI_ATTR VkResult VKAPI_CALL HkCreateSurface(VkInstance inst, const VkWin32SurfaceCreateInfoKHR* ci, const VkAllocationCallbacks* a, VkSurfaceKHR* out)
			{
				const VkResult r = oCreateSurface(inst, ci, a, out);
				if (r == VK_SUCCESS && out && ci) {
					std::scoped_lock l(g_lock);
					g_surfaces[*out] = ci->hwnd;
				}
				return r;
			}

			VKAPI_ATTR void VKAPI_CALL HkGetQueue(VkDevice d, uint32_t fam, uint32_t idx, VkQueue* q)
			{
				oGetQueue(d, fam, idx, q);
				if (q && *q) {
					std::scoped_lock l(g_lock);
					g_queues[*q] = { d, fam };
				}
			}
			VKAPI_ATTR void VKAPI_CALL HkGetQueue2(VkDevice d, const VkDeviceQueueInfo2* qi, VkQueue* q)
			{
				oGetQueue2(d, qi, q);
				if (q && *q && qi) {
					std::scoped_lock l(g_lock);
					g_queues[*q] = { d, qi->queueFamilyIndex };
				}
			}

			VKAPI_ATTR VkResult VKAPI_CALL HkCreateSwap(VkDevice d, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* a, VkSwapchainKHR* out)
			{
				if (!ci) return oCreateSwap(d, ci, a, out);
				VkSwapchainCreateInfoKHR mine = *ci;
				bool                     added = false;
				{  // photos copy the image out: allow transfers from it when the surface supports that
					std::scoped_lock l(g_lock);
					auto it = g_devices.find(d);
					auto caps = Export<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>("vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
					VkSurfaceCapabilitiesKHR sc{};
					if (!(mine.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && it != g_devices.end() && caps && caps(it->second.phys, ci->surface, &sc) == VK_SUCCESS &&
						(sc.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
						mine.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
						added = true;
					}
				}
				VkResult r = oCreateSwap(d, &mine, a, out);
				if (r != VK_SUCCESS && added) {  // never make the game fail: try its own request
					added = false;
					r = oCreateSwap(d, ci, a, out);
				}
				if (r != VK_SUCCESS || !out) return r;
				SwapInfo s;
				s.device = d;
				s.format = ci->imageFormat;
				s.extent = ci->imageExtent;
				s.transferSrc = (ci->imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || added;
				std::scoped_lock l(g_lock);
				if (auto sf = g_surfaces.find(ci->surface); sf != g_surfaces.end()) s.hwnd = sf->second;
				if (auto it = g_devices.find(d); it != g_devices.end()) {
					auto getImages = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(it->second.gdpa(d, "vkGetSwapchainImagesKHR"));
					uint32_t n = 0;
					if (getImages && getImages(d, *out, &n, nullptr) == VK_SUCCESS && n) {
						s.images.resize(n);
						getImages(d, *out, &n, s.images.data());
					}
				}
				log::Info("vulkan: swapchain {}x{} format {} images {} usage 0x{:X}{}", s.extent.width, s.extent.height, static_cast<int>(s.format), s.images.size(),
					static_cast<unsigned>(mine.imageUsage), s.transferSrc ? "" : " (no transfers: photos unavailable)");
				if (auto it = g_devices.find(d); it != g_devices.end()) StartFilmWarm(d, it->second.gdpa, ci->imageFormat);
				g_swaps[*out] = std::move(s);
				return r;
			}

			VKAPI_ATTR void VKAPI_CALL HkDestroySwap(VkDevice d, VkSwapchainKHR s, const VkAllocationCallbacks* a)
			{
				{
					std::scoped_lock pl(hooks::PresentMutex());
					Photomode::Get().OnVkSwapchainGone(reinterpret_cast<void*>(s));  // our views / framebuffers on it go first
					std::scoped_lock l(g_lock);
					g_swaps.erase(s);
				}
				oDestroySwap(d, s, a);
			}

			VKAPI_ATTR VkResult VKAPI_CALL HkPresent(VkQueue q, const VkPresentInfoKHR* pi)
			{
				if (g_inPresent || !pi || pi->swapchainCount < 1) return oPresent(q, pi);
				timehook::OnPresent();  // (the freeze watchdog: frames are still coming)
				{
					// raw present-to-present gaps, also while photomode is dormant (not attached): tells the game's own hitches from
					// ours (the user 2026-11-29: stutter in the music, 80-120 ms about every 30 s in the lab)
					static LARGE_INTEGER freq{}, last{};
					static int           hitches = 0, presents = 0;
					static double        worst = 0.0;
					LARGE_INTEGER        now;
					QueryPerformanceCounter(&now);
					if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
					if (last.QuadPart) {
						const double ms = 1000.0 * static_cast<double>(now.QuadPart - last.QuadPart) / static_cast<double>(freq.QuadPart);
						worst = std::max(worst, ms);
						if (ms > 60.0) ++hitches, log::Info("present gap {:.1f} ms", ms);
					}
					last = now;
					if (++presents >= 3600) log::Info("presents: {} hitches over 60 ms in the last {} presents, worst {:.1f} ms", hitches, presents, worst), presents = hitches = 0, worst = 0.0;
				}
				std::unique_lock pl(hooks::PresentMutex());  // (released before the real present: drivers may present on other threads)
				SwapInfo   sw;
				QueueInfo  qi;
				bool       known = false, graphics = false;
				{
					std::scoped_lock l(g_lock);
					auto s = g_swaps.find(pi->pSwapchains[0]);
					auto qq = g_queues.find(q);
					if (s != g_swaps.end() && qq != g_queues.end()) {
						sw = s->second;
						qi = qq->second;
						known = true;
						auto d = g_devices.find(qi.device);
						graphics = d != g_devices.end() && qi.family < d->second.families.size() && (d->second.families[qi.family].queueFlags & VK_QUEUE_GRAPHICS_BIT);
					}
				}
				if (!known || !graphics || sw.images.empty()) {
					static bool told = false;
					if (!told) log::Info("vulkan: present on an unknown {} (photomode was injected after the game made its device? launch through photomode)",
						known ? "non-graphics queue" : "swapchain / queue");
					told = true;
					return oPresent(q, pi);
				}
				g_inPresent = true;
				g_cur = {};
				g_cur.queue = q;
				g_cur.family = qi.family;
				g_cur.device = qi.device;
				g_cur.swapchain = pi->pSwapchains[0];
				g_cur.image = pi->pImageIndices[0];
				g_cur.waits.assign(pi->pWaitSemaphores, pi->pWaitSemaphores + pi->waitSemaphoreCount);
				HWND hwnd = sw.hwnd;
				if (!hwnd) hwnd = GetForegroundWindow();
				ucamvk::OnPresent(sw.extent.width, sw.extent.height);  // universal camera: scene depth pick, pose rows, fly input
				vkdepth::OnPresent(sw.extent.width, sw.extent.height);
				Photomode::Get().OnPresentVk(reinterpret_cast<void*>(g_cur.swapchain), hwnd, sw.extent.width, sw.extent.height);
				const VkSemaphore signal = g_cur.signal;
				pl.unlock();
				VkResult r;
				if (signal) {  // our work waited on the game's semaphores: the present waits on ours
					VkPresentInfoKHR mine = *pi;
					mine.waitSemaphoreCount = 1;
					mine.pWaitSemaphores = &signal;
					r = oPresent(q, &mine);
				} else r = oPresent(q, pi);
				g_inPresent = false;
				return r;
			}

			VKAPI_ATTR VkResult VKAPI_CALL HkCreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* a, VkDevice* out)
			{
				const VkResult r = oCreateDevice(phys, ci, a, out);
				if (r != VK_SUCCESS || !out) return r;
				DeviceInfo info;
				info.phys = phys;
				info.gdpa = Export<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
				{
					std::scoped_lock l(g_lock);
					auto pi = g_physInstance.find(phys);
					info.instance = pi != g_physInstance.end() ? pi->second : g_lastInstance;
					info.apiVersion = g_lastApi;
				}
				if (auto qfp = Export<PFN_vkGetPhysicalDeviceQueueFamilyProperties>("vkGetPhysicalDeviceQueueFamilyProperties")) {
					uint32_t n = 0;
					qfp(phys, &n, nullptr);
					info.families.resize(n);
					qfp(phys, &n, info.families.data());
				}
				if (!info.gdpa) return r;
				vkdepth::OnDevice(*out, phys, info.gdpa);  // scene depth (VkDepth.cpp)
				// the device-level functions the game gets for this device (driver or layer entry points)
				auto fn = [&](const char* n) { return reinterpret_cast<void*>(info.gdpa(*out, n)); };
				HookOnce(fn("vkGetDeviceQueue"), reinterpret_cast<void*>(&HkGetQueue), reinterpret_cast<void**>(&oGetQueue), "vkGetDeviceQueue");
				HookOnce(fn("vkGetDeviceQueue2"), reinterpret_cast<void*>(&HkGetQueue2), reinterpret_cast<void**>(&oGetQueue2), "vkGetDeviceQueue2");
				HookOnce(fn("vkCreateSwapchainKHR"), reinterpret_cast<void*>(&HkCreateSwap), reinterpret_cast<void**>(&oCreateSwap), "vkCreateSwapchainKHR");
				HookOnce(fn("vkDestroySwapchainKHR"), reinterpret_cast<void*>(&HkDestroySwap), reinterpret_cast<void**>(&oDestroySwap), "vkDestroySwapchainKHR");
				HookOnce(fn("vkQueuePresentKHR"), reinterpret_cast<void*>(&HkPresent), reinterpret_cast<void**>(&oPresent), "vkQueuePresentKHR");
				{
					std::scoped_lock l(g_lock);
					g_devices[*out] = std::move(info);
				}
				log::Info("vulkan: device created ({} queue families): overlay hooks ready", g_devices[*out].families.size());
				ucamvk::OnDevice(*out, phys, reinterpret_cast<void*>(info.gdpa), reinterpret_cast<void*>(Export<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties")));
				return r;
			}

			void InstallLoaderHooks()
			{
				if (g_installed.exchange(true)) return;
				g_loader = GetModuleHandleW(L"vulkan-1.dll");
				HookOnce(reinterpret_cast<void*>(GetProcAddress(g_loader, "vkCreateInstance")), reinterpret_cast<void*>(&HkCreateInstance),
					reinterpret_cast<void**>(&oCreateInstance), "vkCreateInstance");
				HookOnce(reinterpret_cast<void*>(GetProcAddress(g_loader, "vkEnumeratePhysicalDevices")), reinterpret_cast<void*>(&HkEnumPhys),
					reinterpret_cast<void**>(&oEnumPhys), "vkEnumeratePhysicalDevices");
				HookOnce(reinterpret_cast<void*>(GetProcAddress(g_loader, "vkCreateDevice")), reinterpret_cast<void*>(&HkCreateDevice),
					reinterpret_cast<void**>(&oCreateDevice), "vkCreateDevice");
				HookOnce(reinterpret_cast<void*>(GetProcAddress(g_loader, "vkCreateWin32SurfaceKHR")), reinterpret_cast<void*>(&HkCreateSurface),
					reinterpret_cast<void**>(&oCreateSurface), "vkCreateWin32SurfaceKHR");
				log::Info("vulkan: loader hooks installed");
			}

			// vulkan-1.dll not loaded yet (emulators load it when a game starts): watch LoadLibraryExW
			using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
			LoadLibraryExWFn oLoadLibraryExW = nullptr;
			HMODULE WINAPI   HkLoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
			{
				HMODULE m = oLoadLibraryExW(name, file, flags);
				if (!g_installed && GetModuleHandleW(L"vulkan-1.dll")) InstallLoaderHooks();
				return m;
			}
		}

		bool InPresent() { return g_inPresent; }
		bool OwnsWindow(HWND hwnd)
		{
			if (!hwnd || !g_installed) return false;
			std::scoped_lock l(g_lock);
			for (const auto& [h, s] : g_swaps)
				if (s.hwnd == hwnd) return true;
			return false;
		}

		void Install()
		{
			if (GetModuleHandleW(L"vulkan-1.dll")) {
				InstallLoaderHooks();
				return;
			}
			HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
			void*   t = kb ? reinterpret_cast<void*>(GetProcAddress(kb, "LoadLibraryExW")) : nullptr;
			if (HookOnce(t, reinterpret_cast<void*>(&HkLoadLibraryExW), reinterpret_cast<void**>(&oLoadLibraryExW), "LoadLibraryExW"))
				log::Info("vulkan: waiting for the game to load vulkan-1.dll");
		}

		// ---- the renderer ---------------------------------------------------------------------------------------
		// Film pass (camera look): core/shaders/film.glsl compiled to SPIR-V at build time (glslangValidator, see
		// CMakeLists.txt). The swapchain image is copied into an intermediate image (UNORM view of the same bits, so the
		// shader reads display-encoded values like the DX11 pass), then one fullscreen triangle draws the look back into
		// the swapchain image, in our own command buffer before the overlay. Photos are taken after it, before the overlay.
		namespace spv
		{
#include "film_frag_spv.h"
#include "film_vert_spv.h"
		}
		namespace
		{
			// AMD safety (2026-12-04, a user on a ROG Ally (Radeon, 16 GB shared) reported the game closing when photomode hooks
			// in). The film shader is very large; AMD's compiler recurses deeply on big shaders and each compile took ~3 GB on
			// NVIDIA. Every film pipeline compile (warm-up and photomode's own) now runs one at a time, on a thread with a 64 MB
			// stack instead of the default 1 MB. Not seen to fail on NVIDIA either way; this only removes a possible cause.
			std::mutex g_filmCompileLock;
			void       CompileOnBigStack(const std::function<void()>& a_work)
			{
				std::lock_guard lock(g_filmCompileLock);
				HANDLE          h = CreateThread(
                    nullptr, 64u << 20,
                    [](LPVOID p) -> DWORD {
                        (*static_cast<const std::function<void()>*>(p))();
                        return 0;
                    },
                    const_cast<std::function<void()>*>(&a_work), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
				if (!h) {
					a_work();
					return;
				}
				WaitForSingleObject(h, INFINITE);
				CloseHandle(h);
			}

			// Film shader warm-up (2026-11-28). The NVIDIA driver takes about 50 s to compile each film pipeline the first time
			// after film.glsl changes (measured on the RTX 5070), and its shader cache is kept per program, so only the game
			// itself can fill it. Photomode made its pipelines when it was opened, so the first open after an update froze the
			// game for minutes. Now, as soon as the game makes its swapchain (also while photomode is dormant), one background
			// thread makes the same pipelines on the game's device and throws them away: the driver keeps the result, and when
			// photomode opens its own pipelines come out of the cache. Unchanged shaders take a fraction of a second here.
			void StartFilmWarm(VkDevice dev, PFN_vkGetDeviceProcAddr gdpa, VkFormat swapFormat)
			{
				static std::atomic<bool> s_started{ false };
				if (!gdpa || s_started.exchange(true)) return;
				std::thread([dev, gdpa, swapFormat] {
					SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
					if (std::ifstream in(BlurTimesFile()); in) {
						double t[4]{};
						if (in >> t[0] >> t[1] >> t[2] >> t[3]) {
							for (int i = 0; i < 4; ++i)
								if (t[i] > 1.0 && t[i] < 1200.0) g_blurExpect[i] = t[i];
							g_blurMeasured = true;
						}
					}
					g_blurT0 = static_cast<int64_t>(GetTickCount64());
					g_blurState = 1;
					// Wait until the game has finished loading (2026-11-28): one compile peaks at ~3 GB (measured, vkbench), and
					// Longshot 3.1.1 loads ~42,700 pipelines at start (its "Loading pipelines" screen, ~70-80 s, memory climbing
					// to ~20 GB); compiling on top of that left ~2 GB of RAM. Start when the game's own memory has stopped growing
					// for 10 s (loading done: the title screen), or when a 3D scene has been drawn 10 s in a row, whichever comes
					// first. Waiting for the scene alone made the warm-up start after the user had already opened photomode in
					// gameplay, so the blur appeared ~70 s late. No RAM threshold: Longshot 3.1.1 alone leaves ~2.7 GB available.
					{
						const auto t0 = std::chrono::steady_clock::now();
						std::size_t        last = 0;
						int                scene = 0, still = 0;
						for (int i = 0; scene < 10 && still < 10; ++i) {
							std::this_thread::sleep_for(std::chrono::seconds(1));
							scene = vkdepth::HasScene() ? scene + 1 : 0;
							PROCESS_MEMORY_COUNTERS_EX pm{};
							pm.cb = sizeof(pm);
							GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm));
							const std::size_t now = pm.PrivateUsage;
							still = i >= 15 && now < last + (64ULL << 20) ? still + 1 : 0;  // (< 64 MB a second, after 15 s)
							if (still == 0) last = now;
						}
						MEMORYSTATUSEX ms{ sizeof(ms) };
						GlobalMemoryStatusEx(&ms);
						log::Info("vulkan: film shader warm-up starts {:.0f} s after the swapchain ({}; {} MB RAM available)",
							std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
							scene >= 10 ? "a scene is drawn" : "the game's memory stopped growing", ms.ullAvailPhys >> 20);
					}
					auto get = [&](const char* n) { return gdpa(dev, n); };
					auto cSM = reinterpret_cast<PFN_vkCreateShaderModule>(get("vkCreateShaderModule"));
					auto dSM = reinterpret_cast<PFN_vkDestroyShaderModule>(get("vkDestroyShaderModule"));
					auto cDSL = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(get("vkCreateDescriptorSetLayout"));
					auto dDSL = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(get("vkDestroyDescriptorSetLayout"));
					auto cPL = reinterpret_cast<PFN_vkCreatePipelineLayout>(get("vkCreatePipelineLayout"));
					auto dPL = reinterpret_cast<PFN_vkDestroyPipelineLayout>(get("vkDestroyPipelineLayout"));
					auto cRP = reinterpret_cast<PFN_vkCreateRenderPass>(get("vkCreateRenderPass"));
					auto dRP = reinterpret_cast<PFN_vkDestroyRenderPass>(get("vkDestroyRenderPass"));
					auto cGP = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(get("vkCreateGraphicsPipelines"));
					auto dP = reinterpret_cast<PFN_vkDestroyPipeline>(get("vkDestroyPipeline"));
					if (!cSM || !dSM || !cDSL || !dDSL || !cPL || !dPL || !cRP || !dRP || !cGP || !dP) return;
					auto module = [&](const uint32_t* code, std::size_t bytes) {
						VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
						mi.codeSize = bytes;
						mi.pCode = code;
						VkShaderModule m = VK_NULL_HANDLE;
						cSM(dev, &mi, nullptr, &m);
						return m;
					};
					VkShaderModule vs = module(spv::kFilmVertSpv, sizeof(spv::kFilmVertSpv)), fs = module(spv::kFilmFragSpv, sizeof(spv::kFilmFragSpv));
					// 5 bindings, as film.glsl and InitFilm (binding 4 = halfTex, the half-resolution blur). This was 4 until
					// 2026-12-04: a pipeline whose shader uses a binding its layout lacks is invalid Vulkan; NVIDIA ignored it, AMD's
					// compiler may not.
					VkDescriptorSetLayoutBinding b[5]{};
					for (uint32_t i = 0; i < 5; ++i) b[i] = { i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
					VkDescriptorSetLayoutCreateInfo dl{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
					dl.bindingCount = 5;
					dl.pBindings = b;
					VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
					cDSL(dev, &dl, nullptr, &setLayout);
					VkPushConstantRange        pr{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FilmParams) };
					VkPipelineLayoutCreateInfo pl{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
					pl.setLayoutCount = 1;
					pl.pSetLayouts = &setLayout;
					pl.pushConstantRangeCount = 1;
					pl.pPushConstantRanges = &pr;
					VkPipelineLayout layout = VK_NULL_HANDLE;
					cPL(dev, &pl, nullptr, &layout);
					bool measuredNow = false;
					auto warm = [&](const char* what, VkFormat fmt, VkAttachmentLoadOp load, VkImageLayout in, VkImageLayout outL, bool acc) {
						VkAttachmentDescription att{};
						att.format = fmt;
						att.samples = VK_SAMPLE_COUNT_1_BIT;
						att.loadOp = load;
						att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
						att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
						att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
						att.initialLayout = in;
						att.finalLayout = outL;
						VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
						VkSubpassDescription  sub{};
						sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
						sub.colorAttachmentCount = 1;
						sub.pColorAttachments = &ref;
						VkRenderPassCreateInfo rpi{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
						rpi.attachmentCount = 1;
						rpi.pAttachments = &att;
						rpi.subpassCount = 1;
						rpi.pSubpasses = &sub;
						VkRenderPass rp = VK_NULL_HANDLE;
						if (cRP(dev, &rpi, nullptr, &rp) != VK_SUCCESS) return;
						VkPipelineShaderStageCreateInfo st[2]{ { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
						st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
						st[0].module = vs;
						st[0].pName = "main";
						st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
						st[1].module = fs;
						st[1].pName = "main";
						VkPipelineVertexInputStateCreateInfo   vin{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
						VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
						ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
						VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
						vp.viewportCount = 1;
						vp.scissorCount = 1;
						VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
						rs.polygonMode = VK_POLYGON_MODE_FILL;
						rs.cullMode = VK_CULL_MODE_NONE;
						rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
						rs.lineWidth = 1.0F;
						VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
						ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
						VkPipelineColorBlendAttachmentState cba{};
						cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
						if (acc) {
							cba.blendEnable = VK_TRUE;
							cba.srcColorBlendFactor = cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
							cba.dstColorBlendFactor = cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
							cba.colorBlendOp = cba.alphaBlendOp = VK_BLEND_OP_ADD;
						}
						VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
						cb.attachmentCount = 1;
						cb.pAttachments = &cba;
						const VkDynamicState             dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
						VkPipelineDynamicStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
						ds.dynamicStateCount = acc ? 3 : 2;
						ds.pDynamicStates = dyn;
						VkGraphicsPipelineCreateInfo gp{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
						gp.stageCount = 2;
						gp.pStages = st;
						gp.pVertexInputState = &vin;
						gp.pInputAssemblyState = &ia;
						gp.pViewportState = &vp;
						gp.pRasterizationState = &rs;
						gp.pMultisampleState = &ms;
						gp.pColorBlendState = &cb;
						gp.pDynamicState = &ds;
						gp.layout = layout;
						gp.renderPass = rp;
						log::Info("vulkan: film shader warm-up: compiling {} (format {})", what, static_cast<int>(fmt));
						const auto t0 = GetTickCount64();
						VkPipeline p = VK_NULL_HANDLE;
						bool       ok = false;
						CompileOnBigStack([&] { ok = cGP(dev, VK_NULL_HANDLE, 1, &gp, nullptr, &p) == VK_SUCCESS; });
						const double secs = (GetTickCount64() - t0) / 1000.0;
						log::Info("vulkan: film shader warm-up: {} (format {}) {} in {:.1f} s", what, static_cast<int>(fmt), ok ? "compiled" : "FAILED", secs);
						if (const int st = g_blurStage.load(); ok && secs > 5.0 && st < 4) {  // (a real compile, not the driver's cache)
							g_blurExpect[st] = secs;
							measuredNow = true;
						}
						g_blurStage = g_blurStage.load() + 1;
						g_blurStageT0 = static_cast<int64_t>(GetTickCount64());
						if (p) dP(dev, p, nullptr);
						dRP(dev, rp, nullptr);
					};
					g_blurStages = swapFormat != VK_FORMAT_R8G8B8A8_UNORM ? 4 : 3;
					g_blurStage = 0;
					g_blurStageT0 = static_cast<int64_t>(GetTickCount64());
					g_blurT0 = g_blurStageT0.load();
					g_blurState = 2;
					if (vs && fs && layout) {
						warm("film", swapFormat, VK_ATTACHMENT_LOAD_OP_LOAD, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, false);
						warm("accumulation", VK_FORMAT_R16G16B16A16_SFLOAT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
							VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true);
						// The frame generation input seen in Longshot is R8G8B8A8_UNORM (format 37); the swapchain's format too in case it differs.
						warm("before frame generation", VK_FORMAT_R8G8B8A8_UNORM, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, false);
						if (swapFormat != VK_FORMAT_R8G8B8A8_UNORM)
							warm("before frame generation", swapFormat, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, false);
					}
					if (layout) dPL(dev, layout, nullptr);
					if (setLayout) dDSL(dev, setLayout, nullptr);
					if (vs) dSM(dev, vs, nullptr);
					if (fs) dSM(dev, fs, nullptr);
					if (measuredNow) {
						if (std::ofstream out(BlurTimesFile()); out)
							out << g_blurExpect[0] << ' ' << g_blurExpect[1] << ' ' << g_blurExpect[2] << ' ' << g_blurExpect[3] << '\n';
					}
					g_blurT0 = static_cast<int64_t>(GetTickCount64());
					g_blurState = 3;
				}).detach();
			}
		}
		namespace
		{
			struct Fns
			{
				PFN_vkGetDeviceProcAddr gdpa = nullptr;
				VkDevice                dev = VK_NULL_HANDLE;
				template <class T>
				T Get(const char* n) const
				{
					auto p = reinterpret_cast<T>(gdpa(dev, n));
					if (!p) p = reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(g_loader, n)));
					return p;
				}
			};
			Fns g_fnsForImgui;
			PFN_vkVoidFunction ImguiLoader(const char* name, void*)
			{
				if (auto p = g_fnsForImgui.gdpa ? g_fnsForImgui.gdpa(g_fnsForImgui.dev, name) : nullptr) return p;
				return reinterpret_cast<PFN_vkVoidFunction>(reinterpret_cast<void*>(GetProcAddress(g_loader, name)));
			}

			PixelFormat FormatOf(VkFormat f)
			{
				switch (f) {
				case VK_FORMAT_B8G8R8A8_UNORM:
				case VK_FORMAT_B8G8R8A8_SRGB: return PixelFormat::BGRA8;
				case VK_FORMAT_R8G8B8A8_UNORM:
				case VK_FORMAT_R8G8B8A8_SRGB: return PixelFormat::RGBA8;
				case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return PixelFormat::RGB10A2;  // R in the low bits, as DXGI's R10G10B10A2
				default: return PixelFormat::Unsupported;
				}
			}

			std::mutex g_pfLife;     // RendererVk::s_live vs the film pass recorded for frame generation (the game's render thread)
			std::mutex g_depthPrep;  // vkdepth::Prepare: called at present and from the film pass for frame generation
			// One pipeline cache per device for the whole game session (2026-11-29): the renderer is rebuilt whenever the swapchain is
			// (a window resize, a hotsample), and its film pipelines took the driver 50-60 s each time (lab blur2: the hotsample's
			// rebuild ran past the shot's 25 s limit; the driver's own disk cache did not catch it). Kept, never freed.
			std::mutex                          g_pipeCacheMu;
			std::map<VkDevice, VkPipelineCache> g_pipeCaches;

			// Deferred teardown for resources shared with FilmBeforeFramegen (recorded into Longshot's own command buffers
			// on its replay/recorder thread and handed to DLSS Frame Gen). Destroying them synchronously inside HkDestroySwap
			// (e.g. when DLSS-G toggles off on Freeze and recreates the swapchain) freed images/framebuffers/pipelines while
			// Longshot's async recorder or display_main still referenced them -> VK_ERROR_DEVICE_LOST (2026-12-02).
			struct RetiredVk
			{
				struct ImgRef { VkImage image; VkDeviceMemory mem; VkImageView view; };
				VkDevice                         dev = VK_NULL_HANDLE;
				ULONGLONG                        retireAt = 0;
				PFN_vkDestroyImageView           vkDestroyImageView = nullptr;
				PFN_vkDestroyImage               vkDestroyImage = nullptr;
				PFN_vkFreeMemory                 vkFreeMemory = nullptr;
				PFN_vkDestroyFramebuffer         vkDestroyFramebuffer = nullptr;
				PFN_vkDestroyDescriptorPool      vkDestroyDescriptorPool = nullptr;
				PFN_vkDestroyRenderPass          vkDestroyRenderPass = nullptr;
				PFN_vkDestroyPipeline            vkDestroyPipeline = nullptr;
				PFN_vkDestroyPipelineLayout      vkDestroyPipelineLayout = nullptr;
				PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout = nullptr;
				PFN_vkDestroySampler             vkDestroySampler = nullptr;
				PFN_vkDestroyQueryPool           vkDestroyQueryPool = nullptr;
				std::vector<ImgRef>                images;
				std::vector<VkFramebuffer>         framebuffers;
				std::vector<VkDescriptorPool>      descPools;
				std::vector<VkRenderPass>          renderPasses;
				std::vector<VkPipeline>            pipelines;
				std::vector<VkPipelineLayout>      pipeLayouts;
				std::vector<VkDescriptorSetLayout> setLayouts;
				std::vector<VkSampler>             samplers;
				std::vector<VkQueryPool>           queryPools;

				void DestroyNow() const
				{
					if (!dev) return;
					for (auto fb : framebuffers) if (fb && vkDestroyFramebuffer) vkDestroyFramebuffer(dev, fb, nullptr);
					for (auto dp : descPools)    if (dp && vkDestroyDescriptorPool) vkDestroyDescriptorPool(dev, dp, nullptr);
					for (auto p : pipelines)     if (p && vkDestroyPipeline) vkDestroyPipeline(dev, p, nullptr);
					for (auto pl : pipeLayouts)  if (pl && vkDestroyPipelineLayout) vkDestroyPipelineLayout(dev, pl, nullptr);
					for (auto sl : setLayouts)   if (sl && vkDestroyDescriptorSetLayout) vkDestroyDescriptorSetLayout(dev, sl, nullptr);
					for (auto rp : renderPasses) if (rp && vkDestroyRenderPass) vkDestroyRenderPass(dev, rp, nullptr);
					for (auto s : samplers)      if (s && vkDestroySampler) vkDestroySampler(dev, s, nullptr);
					for (auto q : queryPools)    if (q && vkDestroyQueryPool) vkDestroyQueryPool(dev, q, nullptr);
					for (const auto& im : images) {
						if (im.view && vkDestroyImageView) vkDestroyImageView(dev, im.view, nullptr);
						if (im.image && vkDestroyImage) vkDestroyImage(dev, im.image, nullptr);
						if (im.mem && vkFreeMemory) vkFreeMemory(dev, im.mem, nullptr);
					}
				}
			};
			std::mutex             g_retiredMu;
			std::vector<RetiredVk> g_retiredVk;

			void PumpRetiredVk(VkDevice dev)
			{
				const ULONGLONG now = GetTickCount64();
				std::vector<RetiredVk> ready;
				{
					std::scoped_lock l(g_retiredMu);
					for (auto it = g_retiredVk.begin(); it != g_retiredVk.end();) {
						if (it->dev == dev && now >= it->retireAt) {
							ready.push_back(std::move(*it));
							it = g_retiredVk.erase(it);
						} else {
							++it;
						}
					}
				}
				for (const auto& r : ready) r.DestroyNow();
			}

			class RendererVk final : public IRenderer
			{
			public:
				const char* Api() const override { return "Vulkan"; }

				bool Init(IDXGISwapChain*) override
				{
					std::scoped_lock l(g_lock);
					auto sw = g_swaps.find(g_cur.swapchain);
					auto dv = g_devices.find(g_cur.device);
					if (sw == g_swaps.end() || dv == g_devices.end()) return false;
					_dev = g_cur.device;
					_swap = g_cur.swapchain;
					_queue = g_cur.queue;
					_family = g_cur.family;
					_format = sw->second.format;
					_extent = sw->second.extent;
					_images = sw->second.images;
					_transferSrc = sw->second.transferSrc;
					_phys = dv->second.phys;
					_f.gdpa = dv->second.gdpa;
					_f.dev = _dev;
					if (!LoadAll()) return false;

					// a render pass that keeps the game's image and leaves it ready to present
					VkAttachmentDescription att{};
					att.format = _format;
					att.samples = VK_SAMPLE_COUNT_1_BIT;
					att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
					att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
					att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
					att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
					att.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
					att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
					VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
					VkSubpassDescription  sub{};
					sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
					sub.colorAttachmentCount = 1;
					sub.pColorAttachments = &ref;
					VkSubpassDependency dep{};
					dep.srcSubpass = VK_SUBPASS_EXTERNAL;
					dep.dstSubpass = 0;
					dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
					dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
					dep.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;  // (after a copy, or after the film pass)
					dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
					VkRenderPassCreateInfo rp{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
					rp.attachmentCount = 1;
					rp.pAttachments = &att;
					rp.subpassCount = 1;
					rp.pSubpasses = &sub;
					rp.dependencyCount = 1;
					rp.pDependencies = &dep;
					if (vkCreateRenderPass(_dev, &rp, nullptr, &_rp) != VK_SUCCESS) return false;

					VkCommandPoolCreateInfo pc{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
					pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
					pc.queueFamilyIndex = _family;
					if (vkCreateCommandPool(_dev, &pc, nullptr, &_pool) != VK_SUCCESS) return false;

					_frames.resize(_images.size());
					_lastSubmit = -1;
					for (std::size_t i = 0; i < _images.size(); ++i) {
						auto&                 f = _frames[i];
						VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
						vi.image = _images[i];
						vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
						vi.format = _format;
						vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
						if (vkCreateImageView(_dev, &vi, nullptr, &f.view) != VK_SUCCESS) return false;
						VkFramebufferCreateInfo fb{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
						fb.renderPass = _rp;
						fb.attachmentCount = 1;
						fb.pAttachments = &f.view;
						fb.width = _extent.width;
						fb.height = _extent.height;
						fb.layers = 1;
						if (vkCreateFramebuffer(_dev, &fb, nullptr, &f.fb) != VK_SUCCESS) return false;
						VkCommandBufferAllocateInfo ai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
						ai.commandPool = _pool;
						ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
						ai.commandBufferCount = 1;
						if (vkAllocateCommandBuffers(_dev, &ai, &f.cmd) != VK_SUCCESS) return false;
						VkFenceCreateInfo fc{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
						fc.flags = VK_FENCE_CREATE_SIGNALED_BIT;
						VkSemaphoreCreateInfo sc{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
						if (vkCreateFence(_dev, &fc, nullptr, &f.fence) != VK_SUCCESS || vkCreateSemaphore(_dev, &sc, nullptr, &f.done) != VK_SUCCESS) return false;
					}

					g_fnsForImgui = _f;
					auto dv2 = g_devices.find(_dev);
					const uint32_t api = dv2 != g_devices.end() ? dv2->second.apiVersion : VK_API_VERSION_1_0;
					if (!ImGui_ImplVulkan_LoadFunctions(api, &ImguiLoader)) {
						log::Info("vulkan: ImGui couldn't load its Vulkan functions");
						return false;
					}
					ImGui_ImplVulkan_InitInfo ii{};
					ii.ApiVersion = api;
					ii.Instance = dv2 != g_devices.end() ? dv2->second.instance : VK_NULL_HANDLE;
					ii.PhysicalDevice = _phys;
					ii.Device = _dev;
					ii.QueueFamily = _family;
					ii.Queue = _queue;
					ii.DescriptorPoolSize = 16;
					ii.MinImageCount = std::max<uint32_t>(2, static_cast<uint32_t>(_images.size()));
					ii.ImageCount = static_cast<uint32_t>(_images.size());
					ii.PipelineInfoMain.RenderPass = _rp;
					ii.PipelineInfoMain.Subpass = 0;
					ii.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
					_imgui = ImGui_ImplVulkan_Init(&ii);
					_filmOk = InitFilm();
					if (_filmOk) {
						std::scoped_lock pl(g_pfLife);
						s_live = this;
					}
					log::Info("vulkan: film pass {}", _filmOk ? "ready" : "unavailable");
					log::Info("vulkan: overlay {} ({}x{}, format {}, {} images, queue family {}{})", _imgui ? "ready" : "FAILED", _extent.width, _extent.height,
						static_cast<int>(_format), _images.size(), _family, _transferSrc && FormatOf(_format) != PixelFormat::Unsupported ? "" : ", photos unavailable");
					return _imgui;
				}

				void NewFrame() override { ImGui_ImplVulkan_NewFrame(); }
				bool FilmReady() const { return _filmOk && _apMain.pipe.load() != VK_NULL_HANDLE && (!_accOk || _apAcc.pipe.load() != VK_NULL_HANDLE); }

				bool Submit(IDXGISwapChain*, const FilmParams& film, const CaptureRequest& cap, const SourceFrame* source, ImDrawData* draw) override
				{
					PumpRetiredVk(_dev);
					if (g_cur.swapchain != _swap || g_cur.image >= _frames.size()) return !cap.color;
					const bool canCap = cap.color && _transferSrc && FormatOf(_format) != PixelFormat::Unsupported;
					// video recording: is a frame of the video due at this present? (asked once a present)
					std::int64_t recT = 0;
					const bool   recDue = _rec && _transferSrc && (FormatOf(_format) == PixelFormat::RGBA8 || FormatOf(_format) == PixelFormat::BGRA8) && _rec->WantFrame(recT);
					const bool doDraw = draw && draw->CmdListsCount > 0;
					const bool pipeOk = _apMain.pipe.load() != VK_NULL_HANDLE;  // (built in the background: the game never waits for the driver's compile)
					const bool wantSource = _filmOk && pipeOk && source && source->rgba && source->w && source->h;
					const bool doFilm = _filmOk && pipeOk && (film.enabled > 0.5F || wantSource);
					const bool doRot = _filmOk && pipeOk && film.rotate != 0.0F;
					if (!canCap && !doDraw && !doFilm && !doRot && !recDue) return !cap.color;
					auto& f = _frames[g_cur.image];
					// The last use of this frame's command buffer must be finished before it is reset. Until 2026-12-04 a timeout
					// (2 s) was ignored and the buffer reset while the GPU could still be running it: undefined, and a likely
					// device loss on a slow GPU (AMD integrated graphics). Now photomode skips its work for this present instead.
					if (const VkResult w = vkWaitForFences(_dev, 1, &f.fence, VK_TRUE, 2'000'000'000ULL); w != VK_SUCCESS) {
						static std::atomic<int> logged{ 0 };
						if (logged.fetch_add(1) < 10) log::Info("vulkan: photomode's last frame on this image is not finished after 2 s (result {}): skipped this present", static_cast<int>(w));
						return !cap.color;
					}
					RecPump(static_cast<int>(g_cur.image));  // (before this frame's fence is reset: finished copies go to the recorder)
					vkResetFences(_dev, 1, &f.fence);
					vkResetCommandBuffer(f.cmd, 0);
					VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
					bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
					vkBeginCommandBuffer(f.cmd, &bi);
					const int tq = TimerBegin(f.cmd, 1);
					const VkImage img = _images[g_cur.image];
					const std::size_t bytes = static_cast<std::size_t>(_extent.width) * _extent.height * 4;
					bool copied = false;
					auto capture = [&] {  // the image as it is now (before the overlay) into a host buffer
						if (!canCap || copied || !EnsureReadback(bytes)) return;
						Barrier(f.cmd, img, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
							VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
						VkBufferImageCopy rg{};
						rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
						rg.imageExtent = { _extent.width, _extent.height, 1 };
						vkCmdCopyImageToBuffer(f.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _rb, 1, &rg);
						Barrier(f.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0,
							VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
						VkBufferMemoryBarrier hb{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
						hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
						hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
						hb.srcQueueFamilyIndex = hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
						hb.buffer = _rb;
						hb.size = VK_WHOLE_SIZE;
						vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb, 0, nullptr);
						copied = true;
					};
					// replay frames and the recipe table: copied in from this frame's staging buffer
					{
						std::size_t need = 0;
						if (wantSource && source->version != _srcVersion)
							need += static_cast<std::size_t>(source->w) * source->h * 4 + static_cast<std::size_t>(source->dw) * source->dh * 2 + 64;
						if (doFilm && (film.gradeOn > 0.5F || film.lightsOn > 1.5F || film.backdropOn > 0.5F) && _lut.rgba && _lut.version != _lutVersion) need += static_cast<std::size_t>(_lut.n) * _lut.n * _lut.rows * 4 + 64;
						f.upUsed = 0;
						if (need && !EnsureUpload(f, need)) f.upSize = 0;
					}
					const bool useSource = wantSource && UploadSource(f, *source);
					const bool lutOk = doFilm && (film.gradeOn > 0.5F || film.lightsOn > 1.5F || film.backdropOn > 0.5F) && UploadLut(f);  // (the screen lights & 3D wall live in the LUT's extra rows)
					// the game's scene depth (VkDepth): resolved into a float image for the film pass, autofocus and recordings
					VkImageView liveDepth = VK_NULL_HANDLE;
					std::uint32_t liveDw = 0, liveDh = 0;
					bool depthRb = false;
					// The film pass already ran on each game frame before frame generation (FilmBeforeFramegen): the picture here is
					// developed already, so only the parameters are handed over for the next game frame.
					const bool pfDone = doFilm && !useSource && _pfWanted.load() && !(_accOk && _apAcc.pipe.load() && _accAlpha > 0.0F) &&
						static_cast<long long>(GetTickCount64()) - _pfLastMs.load() < 150;
					if (doFilm && !useSource) {
						std::scoped_lock l(_pfMu);
						_pfFilm = film;
						_pfHave = true;
						_pfLutOk = lutOk;
					}
					{
						std::scoped_lock dl(g_depthPrep);
						if (!useSource && ((doFilm && !pfDone && NeedsDepth(film)) || cap.depth || _probeWant) && vkdepth::Prepare(_dev, f.cmd, &liveDepth, &liveDw, &liveDh, film.reversed > 0.5F)) {
							if (_probeWant) vkdepth::RecordProbe(f.cmd, _probeU, _probeV);
							if (cap.depth) depthRb = vkdepth::RecordReadback(f.cmd);
						}
					}
					_probeWant = false;
					if (cap.beforeFilm) capture();  // the raw game frame (recording)
					if (doFilm && !pfDone) {
						FilmParams fp = film;
						fp.apiFlags = _srgb ? kFilmFlagOutLinear : 0.0F;
						fp.depthTexW = fp.depthTexH = 0.0F;
						if (useSource && _srcHasDepth) {  // a recorded frame's own depth (log distance)
							fp.depthMode = 1.0F;
							fp.depthUsedW = fp.depthUsedH = 0.0F;
							fp.depthTexW = static_cast<float>(_srcDw);
							fp.depthTexH = static_cast<float>(_srcDh);
						} else if (liveDepth) {  // the game's device depth (VkDepth's R32 copy)
							fp.depthTexW = static_cast<float>(liveDw);
							fp.depthTexH = static_cast<float>(liveDh);
						} else {
							WithoutDepth(fp);
						}
						if (!lutOk) {
							fp.gradeOn = 0.0F;
							if (fp.lightsOn > 1.5F) fp.lightsOn = 1.0F;  // the older two-light path
						}
						const bool accumulate = !useSource && _accOk && _apAcc.pipe.load() && _accAlpha > 0.0F;
						const bool accKeep = accumulate && !_accFresh && _accAlpha <= 1e-5F;  // (LiveDof holding _acc: skip redundant 4K blur pass)
						// the light pass: the backdrop, lights and night lift at the sharp depth into _lit, which the blur then reads
						const bool lit = !useSource && !accKeep && _litOk && _apAcc.pipe.load() && liveDepth && fp.depthTexW > 0.0F && fp.dofOn > 0.5F &&
							fp.depthView < 0.5F && (fp.lightsOn > 0.5F || fp.backdropOn > 0.5F) && g_pmLightPass.load();
						bool filmCopied = false;
						if (lit) {
							CopyToFilm(f.cmd, img);
							filmCopied = true;
							if (_litFresh) {
								Barrier(f.cmd, _lit.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT,
									VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, _lit.mips);
								_litFresh = false;
							}
							FilmParams lp = fp;
							lp.apiFlags = kFilmFlagLightPass + (_film.mips > 1 ? kFilmFlagSrcMips : 0.0F);
							lp.zoom = 1.0F;
							WriteSet(f.setLit, _filmView, liveDepth, _lutView ? _lutView : _filmView, &lp);
							VkRenderPassBeginInfo rb{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
							rb.renderPass = _accRp;
							rb.framebuffer = _litFb;
							rb.renderArea.extent = _extent;
							vkCmdBeginRenderPass(f.cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
							vkCmdBindPipeline(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _apAcc.pipe.load());
							VkViewport vpl{ 0, 0, static_cast<float>(_extent.width), static_cast<float>(_extent.height), 0, 1 };
							VkRect2D   scl{ { 0, 0 }, _extent };
							vkCmdSetViewport(f.cmd, 0, 1, &vpl);
							vkCmdSetScissor(f.cmd, 0, 1, &scl);
							const float one[4] = { 1.0F, 1.0F, 1.0F, 1.0F };
							vkCmdSetBlendConstants(f.cmd, one);
							vkCmdBindDescriptorSets(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _pipeLayout, 0, 1, &f.setLit, 0, nullptr);
							vkCmdPushConstants(f.cmd, _pipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FilmParams), &lp);
							vkCmdDraw(f.cmd, 3, 1, 0, 0);
							vkCmdEndRenderPass(f.cmd);
							BuildMips(f.cmd, _lit);
						}
						const VkImageView colView = lit ? _lit.view : _filmView;  // (what the blur reads)
						const float       colFlags = lit ? kFilmFlagSrcLit + (_lit.mips > 1 ? kFilmFlagSrcMips : 0.0F) : (_film.mips > 1 ? kFilmFlagSrcMips : 0.0F);
						if (accKeep) {
							fp.dofOn = 0.0F;
							fp.apiFlags += kFilmFlagSrcLinear;
							if (_accWasLit) fp.apiFlags += kFilmFlagSrcLit;
						} else if (accumulate) {
							// On the first (base-camera) frame of a LiveDoF blend (_accAlpha == 1), snapshot the un-jittered scene depth
							// into _accDepth so post-accumulation weather / masks / lights stay rock-steady while the camera steps the lens.
							if (_accAlpha >= 0.999F && liveDepth && liveDw > 0 && liveDh > 0) {
								if (VkImage srcDepth = vkdepth::ResolvedImage(liveDepth)) {
									if (_accDepth.w != liveDw || _accDepth.h != liveDh) {
										if (_accDepth.image) {
											RetiredVk ret = MakeRetired(2000);
											TakeImg(ret, _accDepth);
											PushRetired(std::move(ret));
										}
										_accDepthOk = MakeImage(_accDepth, VK_FORMAT_R32_SFLOAT, liveDw, liveDh,
											VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
									} else {
										_accDepthOk = _accDepth.image != VK_NULL_HANDLE;
									}
									if (_accDepthOk) {
										Barrier(f.cmd, srcDepth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
											VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
											VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
										Barrier(f.cmd, _accDepth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
											VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
										VkImageCopy cp{};
										cp.srcSubresource = cp.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
										cp.extent = { liveDw, liveDh, 1 };
										vkCmdCopyImage(f.cmd, srcDepth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _accDepth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
										Barrier(f.cmd, srcDepth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
											VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
										Barrier(f.cmd, _accDepth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
											VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
									}
								}
							}
							if (!filmCopied) CopyToFilm(f.cmd, img);
							filmCopied = true;
							if (_accFresh) {  // (its first use: from nothing to the layout the pass expects)
								Barrier(f.cmd, _acc.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT,
									VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
								_accFresh = false;
							}
							// (this frame goes in with the fill blur, from this frame's own depth; the pass after it then only develops)
							FilmParams ap = fp;
							ap.apiFlags = kFilmFlagAccumulate + colFlags;
							ap.zoom = 1.0F;
							ap.depthView = 0.0F;
							ap.backdropOn = 0.0F;
							if (ap.depthTexW <= 0.0F || useSource) ap.dofOn = 0.0F;
							WriteSet(f.setAcc, colView, ap.dofOn > 0.5F ? liveDepth : _filmView, _lutView ? _lutView : _filmView, &ap);
							fp.dofOn = 0.0F;
							VkRenderPassBeginInfo rb{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
							rb.renderPass = _accRp;
							rb.framebuffer = _accFb;
							rb.renderArea.extent = _extent;
							vkCmdBeginRenderPass(f.cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
							vkCmdBindPipeline(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _apAcc.pipe.load());
							VkViewport vpa{ 0, 0, static_cast<float>(_extent.width), static_cast<float>(_extent.height), 0, 1 };
							VkRect2D   sca{ { 0, 0 }, _extent };
							vkCmdSetViewport(f.cmd, 0, 1, &vpa);
							vkCmdSetScissor(f.cmd, 0, 1, &sca);
							const float bc[4] = { _accAlpha, _accAlpha, _accAlpha, std::min(_accAlpha, 1.0F) };
							vkCmdSetBlendConstants(f.cmd, bc);
							vkCmdBindDescriptorSets(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _pipeLayout, 0, 1, &f.setAcc, 0, nullptr);
							vkCmdPushConstants(f.cmd, _pipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FilmParams), &ap);
							vkCmdDraw(f.cmd, 3, 1, 0, 0);
							vkCmdEndRenderPass(f.cmd);
							fp.apiFlags += kFilmFlagSrcLinear;
							_accWasLit = lit;
							if (lit) fp.apiFlags += kFilmFlagSrcLit;  // (the accumulated image is lit already)
						}
						// the half-resolution blur (2026-11-30, the user at 4K: the blur cost a lot of frame rate): at 1080p+ the blur's
						// gather runs at half resolution into _half, and the final pass lays it over the sharp full-resolution pixel only
						// as far as that pixel is blurred. Photos keep the full-resolution blur.
						const int  halfMode = g_pmHalfBlur.load();
						const bool half = !cap.color && !useSource && !accumulate && _halfOk && _apAcc.pipe.load() && liveDepth && fp.depthTexW > 0.0F &&
							fp.dofOn > 0.5F && fp.dofOn < 1.5F && fp.depthView < 0.5F && fp.maxRadiusPx >= 0.25F &&
							(halfMode >= 2 || (halfMode == 1 && _extent.height >= 1000));
						if (half) {
							if (!filmCopied) CopyToFilm(f.cmd, img);
							filmCopied = true;
							if (_halfFresh) {
								Barrier(f.cmd, _half.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT,
									VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
								_halfFresh = false;
							}
							FilmParams hp = fp;
							hp.apiFlags = kFilmFlagAccumulate + kFilmFlagHalfOut + colFlags;
							WriteSet(f.setHalf, colView, liveDepth, _lutView ? _lutView : _filmView, &hp);
							VkRenderPassBeginInfo rb{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
							rb.renderPass = _accRp;
							rb.framebuffer = _halfFb;
							rb.renderArea.extent = { _half.w, _half.h };
							vkCmdBeginRenderPass(f.cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
							vkCmdBindPipeline(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _apAcc.pipe.load());
							VkViewport vph{ 0, 0, static_cast<float>(_half.w), static_cast<float>(_half.h), 0, 1 };
							VkRect2D   sch{ { 0, 0 }, { _half.w, _half.h } };
							vkCmdSetViewport(f.cmd, 0, 1, &vph);
							vkCmdSetScissor(f.cmd, 0, 1, &sch);
							const float one[4] = { 1.0F, 1.0F, 1.0F, 1.0F };  // (blend constants 1 = a plain write)
							vkCmdSetBlendConstants(f.cmd, one);
							vkCmdBindDescriptorSets(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _pipeLayout, 0, 1, &f.setHalf, 0, nullptr);
							vkCmdPushConstants(f.cmd, _pipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FilmParams), &hp);
							vkCmdDraw(f.cmd, 3, 1, 0, 0);
							vkCmdEndRenderPass(f.cmd);
							fp.apiFlags += kFilmFlagHalfBlur;
						}
						if (!accumulate) _accDepthOk = false;
						const VkImageView srcView = useSource ? _srcView : accumulate ? _acc.view : colView;
						const VkImageView finalDepth = (accumulate && _accDepthOk && _accDepth.w == liveDw && _accDepth.h == liveDh) ? _accDepth.view : liveDepth;
						const VkImageView depthView = fp.depthTexW > 0 ? (useSource ? _srcDepthView : finalDepth) : srcView;
						if (srcView == colView && !accumulate) fp.apiFlags += colFlags;
						WriteSet(f.setFilm, srcView, depthView, _lutView ? _lutView : srcView, &fp, half ? _half.view : VK_NULL_HANDLE);
						if (!useSource && !filmCopied) CopyToFilm(f.cmd, img);
						DrawPass(f, f.setFilm, fp);
					}
					if (!cap.beforeFilm && !cap.withOverlay) capture();  // the developed photo
					if (doRot) {  // a vertical frame rendered sideways, shown upright
						FilmParams fp = film;
						fp.apiFlags = kFilmFlagRotate + (_srgb ? kFilmFlagOutLinear : 0.0F);
						WriteSet(f.setRot, _filmView, _filmView, _filmView);
						CopyToFilm(f.cmd, img);
						DrawPass(f, f.setRot, fp);
					}
					if (doDraw) {
						VkRenderPassBeginInfo rb{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
						rb.renderPass = _rp;
						rb.framebuffer = f.fb;
						rb.renderArea.extent = _extent;
						vkCmdBeginRenderPass(f.cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
						ImGui_ImplVulkan_RenderDrawData(draw, f.cmd);
						vkCmdEndRenderPass(f.cmd);
					}
					if (cap.withOverlay) capture();  // photo including ImGui overlay & gizmos
					if (recDue) RecCopy(f.cmd, img, recT);  // the frame as shown (film, aspect bars; the menus are hidden while recording)
					TimerEnd(f.cmd, tq);
					vkEndCommandBuffer(f.cmd);
					std::vector<VkPipelineStageFlags> stages(g_cur.waits.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
					VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
					si.waitSemaphoreCount = static_cast<uint32_t>(g_cur.waits.size());
					si.pWaitSemaphores = g_cur.waits.data();
					si.pWaitDstStageMask = stages.data();
					si.commandBufferCount = 1;
					si.pCommandBuffers = &f.cmd;
					si.signalSemaphoreCount = 1;
					si.pSignalSemaphores = &f.done;
					if (vkQueueSubmit(_queue, 1, &si, f.fence) != VK_SUCCESS) {
						log::Info("vulkan: our submit failed");
						return !cap.color;
					}
					g_cur.signal = f.done;  // the present waits on this now
					if (g_pmLowLatency.load() && doFilm && _lastSubmit >= 0 && static_cast<std::size_t>(_lastSubmit) < _frames.size() && _lastSubmit != static_cast<int>(g_cur.image)) {
						LARGE_INTEGER t0{}, t1{}, fq{};
						QueryPerformanceCounter(&t0);
						vkWaitForFences(_dev, 1, &_frames[static_cast<std::size_t>(_lastSubmit)].fence, VK_TRUE, 100'000'000ULL);
						QueryPerformanceCounter(&t1);
						QueryPerformanceFrequency(&fq);
						_llSum += static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart);
						if (++_llCount >= 300) {
							log::Info("vulkan: low latency: the present waited {:.2f} ms on average for the frame before", _llSum / _llCount);
							_llSum = 0, _llCount = 0;
						}
					}
					_lastSubmit = static_cast<int>(g_cur.image);
					if (!copied && !depthRb) return !cap.color;
					vkWaitForFences(_dev, 1, &f.fence, VK_TRUE, 5'000'000'000ULL);  // a photo: the pixels are needed now
					if (depthRb) vkdepth::FinishReadback(*cap.depth);
					if (!copied) return !cap.color;
					void* m = nullptr;
					if (vkMapMemory(_dev, _rbMem, 0, VK_WHOLE_SIZE, 0, &m) != VK_SUCCESS) return false;
					if (!_rbCoherent) {
						VkMappedMemoryRange r{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
						r.memory = _rbMem;
						r.size = VK_WHOLE_SIZE;
						vkInvalidateMappedMemoryRanges(_dev, 1, &r);
					}
					(*cap.color)(static_cast<const std::uint8_t*>(m), _extent.width * 4, _extent.width, _extent.height, FormatOf(_format));
					vkUnmapMemory(_dev, _rbMem);
					return true;
				}

				void SetGradeLut(const GradeLut& lut) override { _lut = lut; }
				void SetRecorder(rec::Recorder* r) override
				{
					if (r == _rec) return;
					_rec = r;
					for (auto& s : _recSlots) {  // copies still on their way belonged to the old recording
						int one = 1;
						s.state.compare_exchange_strong(one, 0);
					}
				}
				void SetFramegenFilm(bool on) override { _pfWanted = on && _filmOk && !_pfBroken; }

				// vk::FilmBeforeFramegen, on the game's render thread: the film pass on the active crop of the game frame (src, GENERAL),
				// in the game's command buffer, before frame generation reads it. Returns an output view (GENERAL, same container size as
				// src) or null. Handles arbitrary game resolutions and dynamic crop rects independently of the swapchain resolution.
				VkImageView FilmBeforeFramegen(VkCommandBuffer cmd, VkImageView src, const int* crop)
				{
					if (!_pfWanted.load() || !_dev) return VK_NULL_HANDLE;
					vkdepth::ColorViewInfo ci;
					if (!vkdepth::ColorView(src, ci) || ci.mip != 0 || ci.layer != 0 || ci.w < 64 || ci.h < 64 ||
						(ci.format != VK_FORMAT_R8G8B8A8_UNORM && ci.format != VK_FORMAT_B8G8R8A8_UNORM && ci.format != VK_FORMAT_A2B10G10R10_UNORM_PACK32) ||
						!(ci.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
						return VK_NULL_HANDLE;
					uint32_t cx = 0, cy = 0, cw = ci.w, ch = ci.h;
					if (crop && crop[0] >= 0 && crop[1] >= 0 && crop[2] >= 64 && crop[3] >= 64 &&
						static_cast<uint32_t>(crop[0] + crop[2]) <= ci.w && static_cast<uint32_t>(crop[1] + crop[3]) <= ci.h) {
						cx = static_cast<uint32_t>(crop[0]);
						cy = static_cast<uint32_t>(crop[1]);
						cw = static_cast<uint32_t>(crop[2]);
						ch = static_cast<uint32_t>(crop[3]);
					}
					const bool needWork = cx != 0 || cy != 0;
					FilmParams fp;
					bool       lutOk;
					{
						std::scoped_lock l(_pfMu);
						if (!_pfHave) return VK_NULL_HANDLE;
						fp = _pfFilm;
						lutOk = _pfLutOk;
					}
					if (fp.enabled < 0.5F) return VK_NULL_HANDLE;
					if (!EnsurePf(ci.format, ci.w, ci.h, cw, ch, needWork)) {
						_pfBroken = true, _pfWanted = false;
						log::Info("vulkan: the film pass before frame generation could not be set up ({}x{} crop {}x{} format {}): the blur stays at present",
							ci.w, ci.h, cw, ch, static_cast<int>(ci.format));
						return VK_NULL_HANDLE;
					}
					const VkPipeline pfPipe = _apPf.pipe.load();
					if (!pfPipe) return VK_NULL_HANDLE;  // (still compiling in the background: frame generation gets the game's own frame meanwhile)
					const unsigned i = _pfNext++ % kPfRing;
					const int      tq = TimerBegin(cmd, 0);
					// active game crop -> _pfCopy (cw x ch + its smaller levels); the game's image stays GENERAL and untouched
					{
						VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
						mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
						mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
						vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
					}
					const bool needMips = fp.dofOn > 0.5F || fp.lightsOn > 0.5F || fp.gradeOn > 0.5F;
					CopyIntoMips(cmd, ci.image, VK_IMAGE_LAYOUT_GENERAL, _pfCopy, needMips, static_cast<int32_t>(cx), static_cast<int32_t>(cy));
					VkImageView   depth = VK_NULL_HANDLE;
					std::uint32_t dw = 0, dh = 0;
					{
						std::scoped_lock dl(g_depthPrep);
						if (!(NeedsDepth(fp) && vkdepth::Prepare(_dev, cmd, &depth, &dw, &dh, fp.reversed > 0.5F))) depth = VK_NULL_HANDLE;
					}
					// Scale FilmParams from swapchain coordinates (_extent) to the active game crop (cw x ch) so UVs, DoF circle of
					// confusion, film grain, lights, weather, masks, and depth sampling all align 1:1 at any game resolution.
					const float scaleX = _extent.width > 0 ? static_cast<float>(cw) / static_cast<float>(_extent.width) : 1.0F;
					const float scaleY = _extent.height > 0 ? static_cast<float>(ch) / static_cast<float>(_extent.height) : 1.0F;
					fp.outW = static_cast<float>(cw);
					fp.outH = static_cast<float>(ch);
					fp.maxRadiusPx *= scaleX;
					fp.grainPx = std::max(0.5F, fp.grainPx * scaleY);
					fp.viewX = fp.viewY = fp.viewW = fp.viewH = 0.0F;
					if (depth && dw > 0 && dh > 0) {
						const float da = static_cast<float>(dw) / static_cast<float>(dh);
						const float ca = static_cast<float>(cw) / static_cast<float>(ch);
						if (std::abs(da - ca) > da * 0.03F) {
							fp.viewW = std::min(fp.outW, fp.outH * da);
							fp.viewH = std::min(fp.outH, fp.outW / da);
							fp.viewX = (fp.outW - fp.viewW) * 0.5F;
							fp.viewY = (fp.outH - fp.viewH) * 0.5F;
						}
					}
					fp.apiFlags = (needMips && _pfCopy.mips > 1) ? kFilmFlagSrcMips : 0.0F;
					fp.apiFlags += 256.0F * static_cast<float>(g_pmBlurTest.load() & 63);  // test `blurtest <bits>`: 1 no search pass, 2 no blur gather, 16 the old 64-tap search per pixel, 32 no shared gather
					fp.depthTexW = fp.depthTexH = 0.0F;
					if (depth) {
						fp.depthTexW = static_cast<float>(dw);
						fp.depthTexH = static_cast<float>(dh);
					} else {
						WithoutDepth(fp);
					}
					if (!lutOk || !_lutView) {
						fp.gradeOn = 0.0F;
						if (fp.lightsOn > 1.5F) fp.lightsOn = 1.0F;
					}
					const int  halfMode = g_pmHalfBlur.load();
					const bool half = _pfHalfOk && _apAcc.pipe.load() && depth &&
						fp.depthTexW > 0.0F && fp.dofOn > 0.5F && fp.dofOn < 1.5F && fp.depthView < 0.5F && fp.maxRadiusPx >= 0.25F &&
						(halfMode >= 2 || (halfMode == 1 && ch >= 1000));
					if (half) {
						if (_pfHalfFresh) {
							Barrier(cmd, _pfHalf.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT,
								VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
							_pfHalfFresh = false;
						}
						FilmParams hp = fp;
						hp.apiFlags = kFilmFlagAccumulate + kFilmFlagHalfOut + (_pfCopy.mips > 1 ? kFilmFlagSrcMips : 0.0F);
						WriteSet(_pfHalfSet[i], _pfCopy.view, depth, _lutView ? _lutView : _pfCopy.view, &hp);
						VkRenderPassBeginInfo hrb{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
						hrb.renderPass = _accRp;
						hrb.framebuffer = _pfHalfFb;
						hrb.renderArea.extent = { _pfHalf.w, _pfHalf.h };
						vkCmdBeginRenderPass(cmd, &hrb, VK_SUBPASS_CONTENTS_INLINE);
						vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _apAcc.pipe.load());
						VkViewport vph{ 0, 0, static_cast<float>(_pfHalf.w), static_cast<float>(_pfHalf.h), 0, 1 };
						VkRect2D   sch{ { 0, 0 }, { _pfHalf.w, _pfHalf.h } };
						vkCmdSetViewport(cmd, 0, 1, &vph);
						vkCmdSetScissor(cmd, 0, 1, &sch);
						const float one[4] = { 1.0F, 1.0F, 1.0F, 1.0F };
						vkCmdSetBlendConstants(cmd, one);
						vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _pipeLayout, 0, 1, &_pfHalfSet[i], 0, nullptr);
						vkCmdPushConstants(cmd, _pipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FilmParams), &hp);
						vkCmdDraw(cmd, 3, 1, 0, 0);
						vkCmdEndRenderPass(cmd);
						fp.apiFlags += kFilmFlagHalfBlur;
					}
					WriteSet(_pfSet[i], _pfCopy.view, depth ? depth : _pfCopy.view, _lutView ? _lutView : _pfCopy.view, &fp, half ? _pfHalf.view : VK_NULL_HANDLE);
					VkClearValue          clr{};
					VkRenderPassBeginInfo rb{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
					rb.renderPass = _pfRp;
					rb.framebuffer = needWork ? _pfWorkFb : _pfFb[i];
					rb.renderArea.extent = needWork ? VkExtent2D{ cw, ch } : VkExtent2D{ _pfW, _pfH };
					rb.clearValueCount = 1;
					rb.pClearValues = &clr;
					vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
					vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pfPipe);
					VkViewport vp{ 0, 0, static_cast<float>(cw), static_cast<float>(ch), 0, 1 };
					VkRect2D   sc{ { 0, 0 }, { cw, ch } };
					vkCmdSetViewport(cmd, 0, 1, &vp);
					vkCmdSetScissor(cmd, 0, 1, &sc);
					vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _pipeLayout, 0, 1, &_pfSet[i], 0, nullptr);
					vkCmdPushConstants(cmd, _pipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FilmParams), &fp);
					vkCmdDraw(cmd, 3, 1, 0, 0);
					vkCmdEndRenderPass(cmd);
					if (needWork) {
						// Non-zero crop origin: copy the cw x ch developed crop from _pfWork (GENERAL) into _pfOut[i] at (cx, cy).
						Barrier(cmd, _pfWork.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
							VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
						Barrier(cmd, _pfOut[i].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
							VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
						VkImageCopy cp{};
						cp.srcSubresource = cp.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
						cp.dstOffset = { static_cast<int32_t>(cx), static_cast<int32_t>(cy), 0 };
						cp.extent = { cw, ch, 1 };
						vkCmdCopyImage(cmd, _pfWork.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _pfOut[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
						Barrier(cmd, _pfOut[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
							VK_ACCESS_MEMORY_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
					}
					TimerEnd(cmd, tq);
					_pfLastMs = static_cast<long long>(GetTickCount64());
					if (_pfLoggedW != _pfW || _pfLoggedH != _pfH || _pfLoggedCw != cw || _pfLoggedCh != ch) {
						_pfLoggedW = _pfW, _pfLoggedH = _pfH, _pfLoggedCw = cw, _pfLoggedCh = ch;
						log::Info("vulkan: the film pass runs on each game frame before frame generation ({}x{} crop {},{} {}x{} format {}, half {}x{}, depth {}x{})",
							_pfW, _pfH, cx, cy, cw, ch, static_cast<int>(_pfFormat), _pfHalfOk ? _pfHalf.w : 0, _pfHalfOk ? _pfHalf.h : 0, dw, dh);
					}
					return _pfOut[i].view;
				}
				bool SetAccumulate(float a) override
				{
					_accAlpha = a;
					return _accOk && _apAcc.pipe.load();
				}
				void RequestDepthProbe(float u, float v) override
				{
					_probeU = u;
					_probeV = v;
					_probeWant = true;
				}
				bool DepthProbe(float& raw) const override { return vkdepth::ProbeValue(raw); }
				int  DepthGrid(float* out, int max) const override { return vkdepth::ProbeGrid(out, max); }
				void BeforeResize() override {}

				void WaitAllFrames()
				{
					if (!_dev || !vkWaitForFences || _frames.empty()) return;
					std::vector<VkFence> fences;
					fences.reserve(_frames.size());
					for (const auto& f : _frames)
						if (f.fence) fences.push_back(f.fence);
					if (!fences.empty()) vkWaitForFences(_dev, static_cast<uint32_t>(fences.size()), fences.data(), VK_TRUE, 5'000'000'000ULL);
				}

				void Shutdown() override
				{
					if (!_dev) return;
					{
						std::scoped_lock pl(g_pfLife);  // (no film pass for frame generation is being recorded from now on)
						if (s_live == this) s_live = nullptr;
						_pfWanted = false;
					}
					// Wait only on our own submitted frame fences, NEVER vkDeviceWaitIdle(_dev): Longshot's replay/recorder
					// threads keep calling vkQueueSubmit on other queues while HkDestroySwap runs, and concurrent
					// vkDeviceWaitIdle + vkQueueSubmit violates Vulkan external sync -> VK_ERROR_DEVICE_LOST.
					WaitAllFrames();
					if (_imgui) ImGui_ImplVulkan_Shutdown();
					_imgui = false;
					for (auto& f : _frames) {
						if (f.fb) vkDestroyFramebuffer(_dev, f.fb, nullptr);
						if (f.view) vkDestroyImageView(_dev, f.view, nullptr);
						if (f.fence) vkDestroyFence(_dev, f.fence, nullptr);
						if (f.done) vkDestroySemaphore(_dev, f.done, nullptr);
						if (f.up) vkDestroyBuffer(_dev, f.up, nullptr);
						if (f.upMem) vkFreeMemory(_dev, f.upMem, nullptr);
					}
					DestroyFilm();
					FreeRecSlots();
					_frames.clear();
					_lastSubmit = -1;
					if (_pool) vkDestroyCommandPool(_dev, _pool, nullptr);
					if (_rp) vkDestroyRenderPass(_dev, _rp, nullptr);
					if (_rb) vkDestroyBuffer(_dev, _rb, nullptr);
					if (_rbMem) vkFreeMemory(_dev, _rbMem, nullptr);
					_pool = VK_NULL_HANDLE;
					_rp = VK_NULL_HANDLE;
					_rb = VK_NULL_HANDLE;
					_rbMem = VK_NULL_HANDLE;
					_dev = VK_NULL_HANDLE;
				}

			private:
				struct FrameRes
				{
					VkImageView     view = VK_NULL_HANDLE;
					VkFramebuffer   fb = VK_NULL_HANDLE;
					VkCommandBuffer cmd = VK_NULL_HANDLE;
					VkFence         fence = VK_NULL_HANDLE;
					VkSemaphore     done = VK_NULL_HANDLE;
					// film pass: descriptor sets and an upload buffer of this frame's own (free once its fence signalled)
VkDescriptorSet setFilm = VK_NULL_HANDLE, setRot = VK_NULL_HANDLE, setAcc = VK_NULL_HANDLE, setLit = VK_NULL_HANDLE, setHalf = VK_NULL_HANDLE;
					VkBuffer        up = VK_NULL_HANDLE;
					VkDeviceMemory  upMem = VK_NULL_HANDLE;
					std::uint8_t*   upMap = nullptr;
					std::size_t     upSize = 0, upUsed = 0;
					bool            upCoherent = true;
				};

				// ---- film pass ----
				int FindMemory(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags* got = nullptr)
				{
					VkPhysicalDeviceMemoryProperties mp{};
					vkGetPhysicalDeviceMemoryProperties(_phys, &mp);
					for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
						if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) {
							if (got) *got = mp.memoryTypes[i].propertyFlags;
							return static_cast<int>(i);
						}
					}
					return -1;
				}

				struct Img
				{
					VkImage        image = VK_NULL_HANDLE;
					VkDeviceMemory mem = VK_NULL_HANDLE;
					VkImageView    view = VK_NULL_HANDLE;
					uint32_t       w = 0, h = 0, mips = 1;
				};
				bool MakeImage(Img& im, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage, uint32_t mips = 1)
				{
					FreeImage(im);
					VkImageCreateInfo ic{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
					ic.imageType = VK_IMAGE_TYPE_2D;
					ic.format = fmt;
					ic.extent = { w, h, 1 };
					ic.mipLevels = mips;
					ic.arrayLayers = 1;
					ic.samples = VK_SAMPLE_COUNT_1_BIT;
					ic.tiling = VK_IMAGE_TILING_OPTIMAL;
					ic.usage = usage;
					ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
					if (vkCreateImage(_dev, &ic, nullptr, &im.image) != VK_SUCCESS) return false;
					VkMemoryRequirements req{};
					vkGetImageMemoryRequirements(_dev, im.image, &req);
					int type = FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
					if (type < 0) type = FindMemory(req.memoryTypeBits, 0);
					VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
					ai.allocationSize = req.size;
					ai.memoryTypeIndex = static_cast<uint32_t>(type);
					if (type < 0 || vkAllocateMemory(_dev, &ai, nullptr, &im.mem) != VK_SUCCESS || vkBindImageMemory(_dev, im.image, im.mem, 0) != VK_SUCCESS) {
						FreeImage(im);
						return false;
					}
					VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
					vi.image = im.image;
					vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
					vi.format = fmt;
					vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, 1 };
					if (vkCreateImageView(_dev, &vi, nullptr, &im.view) != VK_SUCCESS) {
						FreeImage(im);
						return false;
					}
					im.mips = mips;
					im.w = w;
					im.h = h;
					return true;
				}
				void FreeImage(Img& im)
				{
					if (im.view) vkDestroyImageView(_dev, im.view, nullptr);
					if (im.image) vkDestroyImage(_dev, im.image, nullptr);
					if (im.mem) vkFreeMemory(_dev, im.mem, nullptr);
					im = {};
				}

				static VkFormat UnormOf(VkFormat f)
				{
					switch (f) {
					case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
					case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
					case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
					default: return f;
					}
				}

				bool InitFilm()
				{
					if (!_transferSrc) return false;  // the game image can't be copied out
					VkPhysicalDeviceProperties props{};
					vkGetPhysicalDeviceProperties(_phys, &props);
					if (props.limits.maxPushConstantsSize < sizeof(FilmParams)) {
						log::Info("vulkan: push constants {} bytes (< {}): no film pass", props.limits.maxPushConstantsSize, sizeof(FilmParams));
						return false;
					}
					_srgb = UnormOf(_format) != _format;
					// the copy of the game image: the same bits, read as UNORM (display-encoded values, as the DX11 pass)
					// With smaller copies of itself (mip levels, made by blits after each copy) where the format allows: a big blur disc has
					// far more pixels than taps, and taps reading single pixels gave streaks and noise; reading a level whose texels are
					// about the tap spacing, every pixel of the disc counts.
					{
						VkFormatProperties bp{};
						vkGetPhysicalDeviceFormatProperties(_phys, UnormOf(_format), &bp);
						const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
						const uint32_t mips = (bp.optimalTilingFeatures & need) == need && vkCmdBlitImage && _extent.width >= 256 && _extent.height >= 256 ? 5 : 1;
						if (!MakeImage(_film, UnormOf(_format), _extent.width, _extent.height,
								VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | (mips > 1 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0), mips))
							return false;
						log::Info("vulkan film pass: the picture copy has {} mip level(s)", mips);
					}
					_filmView = _film.view;
					VkFormatProperties fp{};
					vkGetPhysicalDeviceFormatProperties(_phys, VK_FORMAT_R16_UNORM, &fp);
					_r16Ok = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;

					VkSamplerCreateInfo sc{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
					sc.magFilter = sc.minFilter = VK_FILTER_LINEAR;
					sc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;  // (the shader names the level itself: textureLod everywhere)
					sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
					sc.maxLod = 16.0F;
					if (vkCreateSampler(_dev, &sc, nullptr, &_linear) != VK_SUCCESS) return false;
					sc.magFilter = sc.minFilter = VK_FILTER_NEAREST;
					sc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
					sc.maxLod = 0.0F;
					if (vkCreateSampler(_dev, &sc, nullptr, &_nearest) != VK_SUCCESS) return false;

					VkDescriptorSetLayoutBinding b[5]{};  // colour, depth, LUT, the blur's nearest depth, the half-resolution blur
					for (uint32_t i = 0; i < 5; ++i) {
						b[i].binding = i;
						b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
						b[i].descriptorCount = 1;
						b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
					}
					VkDescriptorSetLayoutCreateInfo dl{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
					dl.bindingCount = 5;
					dl.pBindings = b;
					if (vkCreateDescriptorSetLayout(_dev, &dl, nullptr, &_setLayout) != VK_SUCCESS) return false;
					VkPushConstantRange pr{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FilmParams) };
					VkPipelineLayoutCreateInfo pl{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
					pl.setLayoutCount = 1;
					pl.pSetLayouts = &_setLayout;
					pl.pushConstantRangeCount = 1;
					pl.pPushConstantRanges = &pr;
					if (vkCreatePipelineLayout(_dev, &pl, nullptr, &_pipeLayout) != VK_SUCCESS) return false;

					const uint32_t        sets = static_cast<uint32_t>(_frames.size()) * 5;
					VkDescriptorPoolSize  ps{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets * 5 };
					VkDescriptorPoolCreateInfo dp{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
					dp.maxSets = sets;
					dp.poolSizeCount = 1;
					dp.pPoolSizes = &ps;
					if (vkCreateDescriptorPool(_dev, &dp, nullptr, &_descPool) != VK_SUCCESS) return false;
					for (auto& fr : _frames) {
						VkDescriptorSetLayout three[5] = { _setLayout, _setLayout, _setLayout, _setLayout, _setLayout };
						VkDescriptorSet       out[5]{};
						VkDescriptorSetAllocateInfo da{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
						da.descriptorPool = _descPool;
						da.descriptorSetCount = 5;
						da.pSetLayouts = three;
						if (vkAllocateDescriptorSets(_dev, &da, out) != VK_SUCCESS) return false;
						fr.setFilm = out[0];
						fr.setRot = out[1];
						fr.setAcc = out[2];
						fr.setLit = out[3];
						fr.setHalf = out[4];
					}

					auto module = [&](const uint32_t* code, std::size_t bytes) {
						VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
						mi.codeSize = bytes;
						mi.pCode = code;
						VkShaderModule m = VK_NULL_HANDLE;
						vkCreateShaderModule(_dev, &mi, nullptr, &m);
						return m;
					};
					VkShaderModule vs = module(spv::kFilmVertSpv, sizeof(spv::kFilmVertSpv));
					VkShaderModule fs = module(spv::kFilmFragSpv, sizeof(spv::kFilmFragSpv));
					bool           ok = vs && fs;
					if (ok) {
						VkPipelineShaderStageCreateInfo st[2]{ { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
						st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
						st[0].module = vs;
						st[0].pName = "main";
						st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
						st[1].module = fs;
						st[1].pName = "main";
						VkPipelineVertexInputStateCreateInfo   vin{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
						VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
						ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
						VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
						vp.viewportCount = 1;
						vp.scissorCount = 1;
						VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
						rs.polygonMode = VK_POLYGON_MODE_FILL;
						rs.cullMode = VK_CULL_MODE_NONE;
						rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
						rs.lineWidth = 1.0F;
						VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
						ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
						VkPipelineColorBlendAttachmentState cba{};
						cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
						VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
						cb.attachmentCount = 1;
						cb.pAttachments = &cba;
						const VkDynamicState             dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
						VkPipelineDynamicStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
						ds.dynamicStateCount = 2;
						ds.pDynamicStates = dyn;
						VkGraphicsPipelineCreateInfo gp{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
						gp.stageCount = 2;
						gp.pStages = st;
						gp.pVertexInputState = &vin;
						gp.pInputAssemblyState = &ia;
						gp.pViewportState = &vp;
						gp.pRasterizationState = &rs;
						gp.pMultisampleState = &ms;
						gp.pColorBlendState = &cb;
						gp.pDynamicState = &ds;
						gp.layout = _pipeLayout;
						gp.renderPass = _rp;
						gp.subpass = 0;
							StartPipe(_apMain, _rp, false, "film");
							ok = true;
							// live accumulation: RGBA16F, result = this frame * a + accumulated * (1 - a)
							if (ok && MakeImage(_acc, VK_FORMAT_R16G16B16A16_SFLOAT, _extent.width, _extent.height, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) {
								VkAttachmentDescription aa{};
								aa.format = VK_FORMAT_R16G16B16A16_SFLOAT;
								aa.samples = VK_SAMPLE_COUNT_1_BIT;
								aa.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
								aa.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
								aa.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
								aa.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
								aa.initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
								aa.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
								VkAttachmentReference ar{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
								VkSubpassDescription  sd{};
								sd.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
								sd.colorAttachmentCount = 1;
								sd.pColorAttachments = &ar;
								VkSubpassDependency dd{};
								dd.srcSubpass = VK_SUBPASS_EXTERNAL;
								dd.dstSubpass = 0;
								dd.srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
								dd.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
								dd.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
								dd.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
								VkSubpassDependency dd2 = dd;  // (the film pass samples it afterwards)
								dd2.srcSubpass = 0;
								dd2.dstSubpass = VK_SUBPASS_EXTERNAL;
								dd2.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
								dd2.dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
								dd2.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
								dd2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
								VkSubpassDependency deps[2] = { dd, dd2 };
								VkRenderPassCreateInfo rpi{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
								rpi.attachmentCount = 1;
								rpi.pAttachments = &aa;
								rpi.subpassCount = 1;
								rpi.pSubpasses = &sd;
								rpi.dependencyCount = 2;
								rpi.pDependencies = deps;
								VkFramebufferCreateInfo fbi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
								fbi.attachmentCount = 1;
								fbi.pAttachments = &_acc.view;
								fbi.width = _extent.width;
								fbi.height = _extent.height;
								fbi.layers = 1;
								VkPipelineColorBlendAttachmentState ab = cba;
								ab.blendEnable = VK_TRUE;
								ab.srcColorBlendFactor = ab.srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
								ab.dstColorBlendFactor = ab.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
								ab.colorBlendOp = ab.alphaBlendOp = VK_BLEND_OP_ADD;
								VkPipelineColorBlendStateCreateInfo cb2 = cb;
								cb2.pAttachments = &ab;
								const VkDynamicState             dyn2[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
								VkPipelineDynamicStateCreateInfo ds2 = ds;
								ds2.dynamicStateCount = 3;
								ds2.pDynamicStates = dyn2;
								VkGraphicsPipelineCreateInfo gp2 = gp;
								gp2.pColorBlendState = &cb2;
								gp2.pDynamicState = &ds2;
								_accOk = vkCreateRenderPass(_dev, &rpi, nullptr, &_accRp) == VK_SUCCESS && (fbi.renderPass = _accRp, vkCreateFramebuffer(_dev, &fbi, nullptr, &_accFb) == VK_SUCCESS) &&
									(StartPipe(_apAcc, _accRp, true, "accumulation"), true);
								(void)gp2;
								_accFresh = true;
								log::Info("vulkan: live accumulation {}", _accOk ? "ready" : "unavailable");
								// the light image (light pass, see kFilmFlagLightPass): same format as the accumulation image, so the
								// accumulation pipeline draws it (blend constants 1 = a plain write) and no other shader is compiled
								if (_accOk && MakeImage(_lit, VK_FORMAT_R16G16B16A16_SFLOAT, _extent.width, _extent.height,
										VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
										std::max(1u, _film.mips))) {
									VkImageViewCreateInfo lv{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
									lv.image = _lit.image;
									lv.viewType = VK_IMAGE_VIEW_TYPE_2D;
									lv.format = VK_FORMAT_R16G16B16A16_SFLOAT;
									lv.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
									VkFramebufferCreateInfo lf = fbi;
									lf.renderPass = _accRp;
									lf.pAttachments = &_litRt;
									_litOk = vkCreateImageView(_dev, &lv, nullptr, &_litRt) == VK_SUCCESS && vkCreateFramebuffer(_dev, &lf, nullptr, &_litFb) == VK_SUCCESS;
									_litFresh = true;
								}
								log::Info("vulkan: light pass {}", _litOk ? "ready" : "unavailable");
								// the half-resolution blur image (4K: see kFilmFlagHalfOut): the accumulation pipeline draws it too
								if (_accOk && MakeImage(_half, VK_FORMAT_R16G16B16A16_SFLOAT, (_extent.width + 1) / 2, (_extent.height + 1) / 2,
										VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) {
									VkFramebufferCreateInfo hf = fbi;
									hf.renderPass = _accRp;
									hf.pAttachments = &_half.view;
									hf.width = _half.w;
									hf.height = _half.h;
									_halfOk = vkCreateFramebuffer(_dev, &hf, nullptr, &_halfFb) == VK_SUCCESS;
									_halfFresh = true;
								}
								log::Info("vulkan: half-resolution blur {} ({}x{})", _halfOk ? "ready" : "unavailable", _half.w, _half.h);
							}
					}
					if (vs) vkDestroyShaderModule(_dev, vs, nullptr);
					if (fs) vkDestroyShaderModule(_dev, fs, nullptr);
					return ok;
				}

				RetiredVk MakeRetired(ULONGLONG delayMs = 5000) const
				{
					RetiredVk r;
					r.dev = _dev;
					r.retireAt = GetTickCount64() + delayMs;
					r.vkDestroyImageView = vkDestroyImageView;
					r.vkDestroyImage = vkDestroyImage;
					r.vkFreeMemory = vkFreeMemory;
					r.vkDestroyFramebuffer = vkDestroyFramebuffer;
					r.vkDestroyDescriptorPool = vkDestroyDescriptorPool;
					r.vkDestroyRenderPass = vkDestroyRenderPass;
					r.vkDestroyPipeline = vkDestroyPipeline;
					r.vkDestroyPipelineLayout = vkDestroyPipelineLayout;
					r.vkDestroyDescriptorSetLayout = vkDestroyDescriptorSetLayout;
					r.vkDestroySampler = vkDestroySampler;
					r.vkDestroyQueryPool = vkDestroyQueryPool;
					return r;
				}
				static void TakeImg(RetiredVk& r, Img& im)
				{
					if (im.image || im.view || im.mem) r.images.push_back({ im.image, im.mem, im.view });
					im = {};
				}
				static void PushRetired(RetiredVk&& r)
				{
					std::scoped_lock l(g_retiredMu);
					g_retiredVk.push_back(std::move(r));
				}

				void DestroyFilm()
				{
					const bool deferPf = _pfLastMs.load() != 0 || _pfRp != VK_NULL_HANDLE;
					if (deferPf) {
						RetiredVk ret = MakeRetired(5000);
						for (unsigned i = 0; i < kPfRing; ++i) {
							if (_pfFb[i]) ret.framebuffers.push_back(_pfFb[i]);
							_pfFb[i] = VK_NULL_HANDLE;
							_pfSet[i] = VK_NULL_HANDLE;
							_pfHalfSet[i] = VK_NULL_HANDLE;
							TakeImg(ret, _pfOut[i]);
						}
						if (_pfWorkFb) ret.framebuffers.push_back(_pfWorkFb);
						_pfWorkFb = VK_NULL_HANDLE;
						TakeImg(ret, _pfWork);
						if (_pfHalfFb) ret.framebuffers.push_back(_pfHalfFb);
						_pfHalfFb = VK_NULL_HANDLE;
						TakeImg(ret, _pfHalf);
						_pfHalfOk = false;
						_pfHalfFresh = true;
						TakeImg(ret, _pfCopy);
						if (_pfPool) ret.descPools.push_back(_pfPool);
						_pfPool = VK_NULL_HANDLE;
						if (_apPf.th.joinable()) _apPf.th.join();
						if (const VkPipeline p = _apPf.pipe.exchange(VK_NULL_HANDLE)) ret.pipelines.push_back(p);
						if (_pfRp) ret.renderPasses.push_back(_pfRp);
						_pfRp = VK_NULL_HANDLE;
						_pfFormat = VK_FORMAT_UNDEFINED;
						_pfW = _pfH = _pfCropW = _pfCropH = 0;

						// Also retire handles shared with FilmBeforeFramegen's half-res blur pass and descriptor sets
						if (_apAcc.th.joinable()) _apAcc.th.join();
						if (const VkPipeline p = _apAcc.pipe.exchange(VK_NULL_HANDLE)) ret.pipelines.push_back(p);
						if (_accRp) ret.renderPasses.push_back(_accRp);
						_accRp = VK_NULL_HANDLE;
						if (_pipeLayout) ret.pipeLayouts.push_back(_pipeLayout);
						_pipeLayout = VK_NULL_HANDLE;
						if (_setLayout) ret.setLayouts.push_back(_setLayout);
						_setLayout = VK_NULL_HANDLE;
						if (_linear) ret.samplers.push_back(_linear);
						if (_nearest) ret.samplers.push_back(_nearest);
						_linear = _nearest = VK_NULL_HANDLE;
						TakeImg(ret, _lutImg);
						{
							std::scoped_lock tl(_tqMu);
							if (_tq) ret.queryPools.push_back(_tq);
							_tq = VK_NULL_HANDLE;
						}
						PushRetired(std::move(ret));
					} else {
						FreePf();
						JoinPipe(_apAcc);
						if (_accRp) vkDestroyRenderPass(_dev, _accRp, nullptr);
						_accRp = VK_NULL_HANDLE;
						if (_pipeLayout) vkDestroyPipelineLayout(_dev, _pipeLayout, nullptr);
						if (_setLayout) vkDestroyDescriptorSetLayout(_dev, _setLayout, nullptr);
						if (_linear) vkDestroySampler(_dev, _linear, nullptr);
						if (_nearest) vkDestroySampler(_dev, _nearest, nullptr);
						_pipeLayout = VK_NULL_HANDLE;
						_setLayout = VK_NULL_HANDLE;
						_linear = _nearest = VK_NULL_HANDLE;
						FreeImage(_lutImg);
						{
							std::scoped_lock tl(_tqMu);
							if (_tq && vkDestroyQueryPool) vkDestroyQueryPool(_dev, _tq, nullptr);
							_tq = VK_NULL_HANDLE;
						}
					}
					JoinPipe(_apMain);
					if (_accFb) vkDestroyFramebuffer(_dev, _accFb, nullptr);
					FreeImage(_acc);
					FreeImage(_accDepth);
					_accDepthOk = false;
					if (_litFb) vkDestroyFramebuffer(_dev, _litFb, nullptr);
					if (_litRt) vkDestroyImageView(_dev, _litRt, nullptr);
					FreeImage(_lit);
					if (_halfFb) vkDestroyFramebuffer(_dev, _halfFb, nullptr);
					FreeImage(_half);
					_halfFb = VK_NULL_HANDLE;
					_halfOk = false;
					_litFb = VK_NULL_HANDLE;
					_litRt = VK_NULL_HANDLE;
					_litOk = false;
					_accPipe = VK_NULL_HANDLE;
					_accFb = VK_NULL_HANDLE;
					_accOk = false;
					if (_descPool) vkDestroyDescriptorPool(_dev, _descPool, nullptr);
					FreeImage(_film);
					FreeImage(_src);
					FreeImage(_srcDepth);
					_pipe = VK_NULL_HANDLE;
					_descPool = VK_NULL_HANDLE;
					_filmView = _srcView = _srcDepthView = _lutView = VK_NULL_HANDLE;
					_filmOk = false;
				}

				// fp: the pass's parameters. When depth is the live depth and its nearest-depth image (VkDepth NearView) was made
				// for fp's depth direction, that image goes in binding 3 and fp gets kFilmFlagNearDepth (one read per blur tap
				// instead of five); else binding 3 is a stand-in (the depth view) the shader never reads.
				void WriteSet(VkDescriptorSet set, VkImageView color, VkImageView depth, VkImageView lut, FilmParams* fp = nullptr, VkImageView halfView = VK_NULL_HANDLE)
				{
					VkImageView nearV = fp ? vkdepth::NearView(depth, fp->reversed > 0.5F) : VK_NULL_HANDLE;
					if (nearV) fp->apiFlags += kFilmFlagNearDepth;
					VkDescriptorImageInfo ii[5] = { { _linear, color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
						{ _nearest, depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }, { _linear, lut, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
						{ _nearest, nearV ? nearV : depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
						{ _linear, halfView ? halfView : color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };  // (a stand-in the shader never reads)
					VkWriteDescriptorSet w[5]{};
					for (uint32_t i = 0; i < 5; ++i) {
						w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
						w[i].dstSet = set;
						w[i].dstBinding = i;
						w[i].descriptorCount = 1;
						w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
						w[i].pImageInfo = &ii[i];
					}
					vkUpdateDescriptorSets(_dev, 5, w, 0, nullptr);
				}

				// a rendered image's smaller levels from its level 0 (level 0 SHADER_READ_ONLY after its render pass; all levels end so)
				void BuildMips(VkCommandBuffer c, Img& im)
				{
					if (im.mips <= 1) return;
					Barrier(c, im.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
						VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1);
					Barrier(c, im.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
						VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 1, im.mips - 1);
					for (uint32_t i = 1; i < im.mips; ++i) {
						VkImageBlit bl{};
						bl.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1 };
						bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1 };
						bl.srcOffsets[1] = { static_cast<int32_t>(std::max(1u, im.w >> (i - 1))), static_cast<int32_t>(std::max(1u, im.h >> (i - 1))), 1 };
						bl.dstOffsets[1] = { static_cast<int32_t>(std::max(1u, im.w >> i)), static_cast<int32_t>(std::max(1u, im.h >> i)), 1 };
						vkCmdBlitImage(c, im.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
						Barrier(c, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
							VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, i, 1);
					}
					Barrier(c, im.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
						VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, im.mips);
				}

				// swapchain image -> _film (the swapchain image stays PRESENT_SRC outside our copies, as the render pass expects)
				void CopyToFilm(VkCommandBuffer c, VkImage img)
				{
					Barrier(c, img, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
						VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
					// (its old contents don't matter; waits for earlier passes still sampling it)
					Barrier(c, _film.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
						VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, _film.mips);
					VkImageCopy rg{};
					rg.srcSubresource = rg.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
					rg.extent = { _extent.width, _extent.height, 1 };
					vkCmdCopyImage(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _film.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
					// the smaller copies: each level from the one above, halved (linear filter)
					for (uint32_t i = 1; i < _film.mips; ++i) {
						Barrier(c, _film.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
							VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, i - 1, 1);
						VkImageBlit bl{};
						bl.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1 };
						bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1 };
						bl.srcOffsets[1] = { static_cast<int32_t>(std::max(1u, _extent.width >> (i - 1))), static_cast<int32_t>(std::max(1u, _extent.height >> (i - 1))), 1 };
						bl.dstOffsets[1] = { static_cast<int32_t>(std::max(1u, _extent.width >> i)), static_cast<int32_t>(std::max(1u, _extent.height >> i)), 1 };
						vkCmdBlitImage(c, _film.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, _film.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
					}
					if (_film.mips > 1)
						Barrier(c, _film.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
							VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, _film.mips - 1);
					Barrier(c, _film.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
						VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, _film.mips - 1, 1);
					Barrier(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
						VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
				}

				// ---- the film pass before frame generation (FilmBeforeFramegen) ----
				// src region (srcX, srcY, dst.w, dst.h) (layout srcLayout, left as it is) -> dst level 0 + its smaller levels; dst ends SHADER_READ_ONLY
				void CopyIntoMips(VkCommandBuffer c, VkImage src, VkImageLayout srcLayout, Img& dst, bool genMips = true, int32_t srcX = 0, int32_t srcY = 0)
				{
					const uint32_t mips = genMips ? dst.mips : 1u;
					Barrier(c, dst.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
						VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, mips);
					VkImageCopy rg{};
					rg.srcSubresource = rg.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
					rg.srcOffset = { srcX, srcY, 0 };
					rg.extent = { dst.w, dst.h, 1 };
					vkCmdCopyImage(c, src, srcLayout, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
					for (uint32_t i = 1; i < mips; ++i) {
						Barrier(c, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
							VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, i - 1, 1);
						VkImageBlit bl{};
						bl.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1 };
						bl.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1 };
						bl.srcOffsets[1] = { static_cast<int32_t>(std::max(1u, dst.w >> (i - 1))), static_cast<int32_t>(std::max(1u, dst.h >> (i - 1))), 1 };
						bl.dstOffsets[1] = { static_cast<int32_t>(std::max(1u, dst.w >> i)), static_cast<int32_t>(std::max(1u, dst.h >> i)), 1 };
						vkCmdBlitImage(c, dst.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
					}
					if (mips > 1)
						Barrier(c, dst.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
							VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, mips - 1);
					Barrier(c, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
						VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, mips - 1, 1);
				}

				// the film pipeline for another render pass (the state InitFilm gives _pipe)
				VkPipeline MakeFilmPipe(VkRenderPass rp, bool acc = false)
				{
					auto module = [&](const uint32_t* code, std::size_t bytes) {
						VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
						mi.codeSize = bytes;
						mi.pCode = code;
						VkShaderModule m = VK_NULL_HANDLE;
						vkCreateShaderModule(_dev, &mi, nullptr, &m);
						return m;
					};
					VkShaderModule vs = module(spv::kFilmVertSpv, sizeof(spv::kFilmVertSpv));
					VkShaderModule fs = module(spv::kFilmFragSpv, sizeof(spv::kFilmFragSpv));
					VkPipeline     pipe = VK_NULL_HANDLE;
					if (vs && fs) {
						VkPipelineShaderStageCreateInfo st[2]{ { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
						st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
						st[0].module = vs;
						st[0].pName = "main";
						st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
						st[1].module = fs;
						st[1].pName = "main";
						VkPipelineVertexInputStateCreateInfo   vin{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
						VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
						ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
						VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
						vp.viewportCount = 1;
						vp.scissorCount = 1;
						VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
						rs.polygonMode = VK_POLYGON_MODE_FILL;
						rs.cullMode = VK_CULL_MODE_NONE;
						rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
						rs.lineWidth = 1.0F;
						VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
						ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
						VkPipelineColorBlendAttachmentState cba{};
						cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
						if (acc) {  // (live accumulation: result = this frame * a + accumulated * (1 - a), a = the blend constant)
							cba.blendEnable = VK_TRUE;
							cba.srcColorBlendFactor = cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
							cba.dstColorBlendFactor = cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
							cba.colorBlendOp = cba.alphaBlendOp = VK_BLEND_OP_ADD;
						}
						VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
						cb.attachmentCount = 1;
						cb.pAttachments = &cba;
						const VkDynamicState             dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
						VkPipelineDynamicStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
						ds.dynamicStateCount = acc ? 3 : 2;
						ds.pDynamicStates = dyn;
						VkGraphicsPipelineCreateInfo gp{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
						gp.stageCount = 2;
						gp.pStages = st;
						gp.pVertexInputState = &vin;
						gp.pInputAssemblyState = &ia;
						gp.pViewportState = &vp;
						gp.pRasterizationState = &rs;
						gp.pMultisampleState = &ms;
						gp.pColorBlendState = &cb;
						gp.pDynamicState = &ds;
						gp.layout = _pipeLayout;
						gp.renderPass = rp;
						gp.subpass = 0;
						VkPipelineCache cache = VK_NULL_HANDLE;
						if (vkCreatePipelineCache) {
							std::lock_guard lk(g_pipeCacheMu);
							auto& c = g_pipeCaches[_dev];
							if (!c) {
								VkPipelineCacheCreateInfo ci{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
								if (vkCreatePipelineCache(_dev, &ci, nullptr, &c) != VK_SUCCESS) c = VK_NULL_HANDLE;
							}
							cache = c;
						}
						log::Info("vulkan: compiling the {} film pipeline", acc ? "accumulation" : "screen");
						CompileOnBigStack([&] {
							if (vkCreateGraphicsPipelines(_dev, cache, 1, &gp, nullptr, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
						});
					}
					if (vs) vkDestroyShaderModule(_dev, vs, nullptr);
					if (fs) vkDestroyShaderModule(_dev, fs, nullptr);
					return pipe;
				}

				// The film shader takes the driver ~50 s to compile the first time after a change (lab 2026-11-28: RTX 5070, 52 s per
				// pipeline, three pipelines), and the game waited for it: photomode "froze the game" on its first open after every update.
				// Each pipeline is now compiled on its own thread; until it is ready the pass it belongs to is skipped (no blur / look for
				// that time). Later opens hit the driver's shader cache.
				struct AsyncPipe
				{
					std::atomic<VkPipeline> pipe{ VK_NULL_HANDLE };
					std::thread             th;
				};
				void StartPipe(AsyncPipe& a, VkRenderPass rp, bool acc, const char* what)
				{
					JoinPipe(a);
					a.th = std::thread([this, &a, rp, acc, what] {
						const auto t0 = GetTickCount64();
						const VkPipeline p = MakeFilmPipe(rp, acc);
						a.pipe = p;
						log::Info("vulkan: {} pipeline {} after {:.1f} s (compiled in the background)", what, p ? "ready" : "FAILED", (GetTickCount64() - t0) / 1000.0);
					});
				}
				void JoinPipe(AsyncPipe& a)
				{
					if (a.th.joinable()) a.th.join();
					const VkPipeline p = a.pipe.exchange(VK_NULL_HANDLE);
					if (p) vkDestroyPipeline(_dev, p, nullptr);
				}

				void FreePf(bool freePipe = true)
				{
					for (unsigned i = 0; i < kPfRing; ++i) {
						if (_pfFb[i]) vkDestroyFramebuffer(_dev, _pfFb[i], nullptr);
						_pfFb[i] = VK_NULL_HANDLE;
						_pfSet[i] = VK_NULL_HANDLE;
						_pfHalfSet[i] = VK_NULL_HANDLE;
						FreeImage(_pfOut[i]);
					}
					if (_pfWorkFb) vkDestroyFramebuffer(_dev, _pfWorkFb, nullptr);
					_pfWorkFb = VK_NULL_HANDLE;
					FreeImage(_pfWork);
					if (_pfHalfFb) vkDestroyFramebuffer(_dev, _pfHalfFb, nullptr);
					_pfHalfFb = VK_NULL_HANDLE;
					FreeImage(_pfHalf);
					_pfHalfOk = false;
					_pfHalfFresh = true;
					FreeImage(_pfCopy);
					if (_pfPool) vkDestroyDescriptorPool(_dev, _pfPool, nullptr);
					_pfPool = VK_NULL_HANDLE;
					if (freePipe) {
						JoinPipe(_apPf);
						if (_pfRp) vkDestroyRenderPass(_dev, _pfRp, nullptr);
						_pfRp = VK_NULL_HANDLE;
						_pfFormat = VK_FORMAT_UNDEFINED;
					}
					_pfW = _pfH = _pfCropW = _pfCropH = 0;
				}

				void RetirePf(bool retirePipe)
				{
					RetiredVk ret = MakeRetired(5000);
					for (unsigned i = 0; i < kPfRing; ++i) {
						if (_pfFb[i]) ret.framebuffers.push_back(_pfFb[i]);
						_pfFb[i] = VK_NULL_HANDLE;
						_pfSet[i] = VK_NULL_HANDLE;
						_pfHalfSet[i] = VK_NULL_HANDLE;
						TakeImg(ret, _pfOut[i]);
					}
					if (_pfWorkFb) ret.framebuffers.push_back(_pfWorkFb);
					_pfWorkFb = VK_NULL_HANDLE;
					TakeImg(ret, _pfWork);
					if (_pfHalfFb) ret.framebuffers.push_back(_pfHalfFb);
					_pfHalfFb = VK_NULL_HANDLE;
					TakeImg(ret, _pfHalf);
					_pfHalfOk = false;
					_pfHalfFresh = true;
					TakeImg(ret, _pfCopy);
					if (_pfPool) ret.descPools.push_back(_pfPool);
					_pfPool = VK_NULL_HANDLE;
					if (retirePipe) {
						if (_apPf.th.joinable()) _apPf.th.join();
						if (const VkPipeline p = _apPf.pipe.exchange(VK_NULL_HANDLE)) ret.pipelines.push_back(p);
						if (_pfRp) ret.renderPasses.push_back(_pfRp);
						_pfRp = VK_NULL_HANDLE;
						_pfFormat = VK_FORMAT_UNDEFINED;
					}
					_pfW = _pfH = _pfCropW = _pfCropH = 0;
					PushRetired(std::move(ret));
				}

				// images, render pass, pipeline and sets for frames of this size, active crop, and format (made again when any changes;
				// keeps _pfRp and _apPf alive across resolution / crop changes when the format is unchanged, so there is zero recompile)
				bool EnsurePf(VkFormat fmt, uint32_t outW, uint32_t outH, uint32_t cropW, uint32_t cropH, bool needWork)
				{
					const bool haveWork = _pfWork.image != VK_NULL_HANDLE;
					if (_pfRp && _pfFormat == fmt && _pfW == outW && _pfH == outH && _pfCropW == cropW && _pfCropH == cropH && haveWork == needWork) return true;
					const bool keepPipe = _pfRp != VK_NULL_HANDLE && _pfFormat == fmt;
					if (_pfRp) {
						log::Info("vulkan: frame generation input changed to {}x{} crop {}x{} format {}: film images made again", outW, outH, cropW, cropH, static_cast<int>(fmt));
						RetirePf(!keepPipe);
					} else {
						FreePf(true);
					}
					VkFormatProperties bp{};
					vkGetPhysicalDeviceFormatProperties(_phys, fmt, &bp);
					const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
					const uint32_t mips = (bp.optimalTilingFeatures & need) == need && vkCmdBlitImage && cropW >= 256 && cropH >= 256 ? 5 : 1;
					if (!(bp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return FreePf(true), false;
					if (!MakeImage(_pfCopy, fmt, cropW, cropH, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | (mips > 1 ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0), mips))
						return FreePf(true), false;
					if (!keepPipe) {
						VkAttachmentDescription att{};
						att.format = fmt;
						att.samples = VK_SAMPLE_COUNT_1_BIT;
						att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;  // (clears any padding outside cropW x cropH to clean black)
						att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
						att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
						att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
						att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
						att.finalLayout = VK_IMAGE_LAYOUT_GENERAL;  // (as the game's own frame: frame generation samples it in GENERAL)
						VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
						VkSubpassDescription  sub{};
						sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
						sub.colorAttachmentCount = 1;
						sub.pColorAttachments = &ref;
						VkSubpassDependency dep[2]{};
						dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;  // (frame generation may still be reading this ring image from 4 frames ago)
						dep[0].dstSubpass = 0;
						dep[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
						dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
						dep[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
						dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
						dep[1].srcSubpass = 0;
						dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
						dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
						dep[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
						dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
						dep[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
						VkRenderPassCreateInfo rp{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
						rp.attachmentCount = 1;
						rp.pAttachments = &att;
						rp.subpassCount = 1;
						rp.pSubpasses = &sub;
						rp.dependencyCount = 2;
						rp.pDependencies = dep;
						if (vkCreateRenderPass(_dev, &rp, nullptr, &_pfRp) != VK_SUCCESS) return FreePf(true), false;
						StartPipe(_apPf, _pfRp, false, "frame generation film");
					}
					VkDescriptorPoolSize       ps{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kPfRing * 2 * 5 };
					VkDescriptorPoolCreateInfo dp{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
					dp.maxSets = kPfRing * 2;
					dp.poolSizeCount = 1;
					dp.pPoolSizes = &ps;
					if (vkCreateDescriptorPool(_dev, &dp, nullptr, &_pfPool) != VK_SUCCESS) return FreePf(true), false;
					for (unsigned i = 0; i < kPfRing; ++i) {
						if (!MakeImage(_pfOut[i], fmt, outW, outH, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
							return FreePf(true), false;
						VkFramebufferCreateInfo fb{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
						fb.renderPass = _pfRp;
						fb.attachmentCount = 1;
						fb.pAttachments = &_pfOut[i].view;
						fb.width = outW;
						fb.height = outH;
						fb.layers = 1;
						if (vkCreateFramebuffer(_dev, &fb, nullptr, &_pfFb[i]) != VK_SUCCESS) return FreePf(true), false;
						VkDescriptorSetAllocateInfo da{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
						da.descriptorPool = _pfPool;
						da.descriptorSetCount = 1;
						da.pSetLayouts = &_setLayout;
						if (vkAllocateDescriptorSets(_dev, &da, &_pfSet[i]) != VK_SUCCESS) return FreePf(true), false;
						if (vkAllocateDescriptorSets(_dev, &da, &_pfHalfSet[i]) != VK_SUCCESS) return FreePf(true), false;
					}
					if (needWork) {
						if (!MakeImage(_pfWork, fmt, cropW, cropH, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return FreePf(true), false;
						VkFramebufferCreateInfo fb{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
						fb.renderPass = _pfRp;
						fb.attachmentCount = 1;
						fb.pAttachments = &_pfWork.view;
						fb.width = cropW;
						fb.height = cropH;
						fb.layers = 1;
						if (vkCreateFramebuffer(_dev, &fb, nullptr, &_pfWorkFb) != VK_SUCCESS) return FreePf(true), false;
					}
					if (_accOk && MakeImage(_pfHalf, VK_FORMAT_R16G16B16A16_SFLOAT, (cropW + 1) / 2, (cropH + 1) / 2,
							VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) {
						VkFramebufferCreateInfo hf{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
						hf.renderPass = _accRp;
						hf.attachmentCount = 1;
						hf.pAttachments = &_pfHalf.view;
						hf.width = _pfHalf.w;
						hf.height = _pfHalf.h;
						hf.layers = 1;
						_pfHalfOk = vkCreateFramebuffer(_dev, &hf, nullptr, &_pfHalfFb) == VK_SUCCESS;
						_pfHalfFresh = true;
					}
					_pfFormat = fmt;
					_pfW = outW;
					_pfH = outH;
					_pfCropW = cropW;
					_pfCropH = cropH;
					log::Info("vulkan: film before frame generation set up ({}x{} crop {}x{} format {}, {} mip level(s), half {}x{})",
						outW, outH, cropW, cropH, static_cast<int>(fmt), mips, _pfHalfOk ? _pfHalf.w : 0, _pfHalfOk ? _pfHalf.h : 0);
					return true;
				}

				void DrawPass(FrameRes& f, VkDescriptorSet set, const FilmParams& p)
				{
					VkRenderPassBeginInfo rb{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
					rb.renderPass = _rp;
					rb.framebuffer = f.fb;
					rb.renderArea.extent = _extent;
					vkCmdBeginRenderPass(f.cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
					vkCmdBindPipeline(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _apMain.pipe.load());
					VkViewport vp{ 0, 0, static_cast<float>(_extent.width), static_cast<float>(_extent.height), 0, 1 };
					VkRect2D   sc{ { 0, 0 }, _extent };
					vkCmdSetViewport(f.cmd, 0, 1, &vp);
					vkCmdSetScissor(f.cmd, 0, 1, &sc);
					vkCmdBindDescriptorSets(f.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, _pipeLayout, 0, 1, &set, 0, nullptr);
					vkCmdPushConstants(f.cmd, _pipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FilmParams), &p);
					vkCmdDraw(f.cmd, 3, 1, 0, 0);
					vkCmdEndRenderPass(f.cmd);
				}

				bool EnsureUpload(FrameRes& f, std::size_t bytes)
				{
					if (f.up && f.upSize >= bytes) return true;
					if (f.upMap) vkUnmapMemory(_dev, f.upMem);
					if (f.up) vkDestroyBuffer(_dev, f.up, nullptr);
					if (f.upMem) vkFreeMemory(_dev, f.upMem, nullptr);
					f.up = VK_NULL_HANDLE;
					f.upMem = VK_NULL_HANDLE;
					f.upMap = nullptr;
					f.upSize = 0;
					VkBufferCreateInfo bc{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
					bc.size = bytes;
					bc.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
					if (vkCreateBuffer(_dev, &bc, nullptr, &f.up) != VK_SUCCESS) return false;
					VkMemoryRequirements req{};
					vkGetBufferMemoryRequirements(_dev, f.up, &req);
					VkMemoryPropertyFlags got = 0;
					const int type = FindMemory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &got);
					VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
					ai.allocationSize = req.size;
					ai.memoryTypeIndex = static_cast<uint32_t>(type);
					void* m = nullptr;
					if (type < 0 || vkAllocateMemory(_dev, &ai, nullptr, &f.upMem) != VK_SUCCESS || vkBindBufferMemory(_dev, f.up, f.upMem, 0) != VK_SUCCESS ||
						vkMapMemory(_dev, f.upMem, 0, VK_WHOLE_SIZE, 0, &m) != VK_SUCCESS)
						return false;
					f.upMap = static_cast<std::uint8_t*>(m);
					f.upCoherent = (got & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
					f.upSize = bytes;
					return true;
				}

				// copies host bytes into a whole image through this frame's upload buffer (the image ends SHADER_READ_ONLY)
				bool UploadImage(FrameRes& f, const Img& im, const void* data, std::size_t bytes)
				{
					const std::size_t off = (f.upUsed + 15) & ~static_cast<std::size_t>(15);
					if (!f.upMap || off + bytes > f.upSize) return false;
					std::memcpy(f.upMap + off, data, bytes);
					f.upUsed = off + bytes;
					if (!f.upCoherent) {
						VkMappedMemoryRange r{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
						r.memory = f.upMem;
						r.size = VK_WHOLE_SIZE;
						vkFlushMappedMemoryRanges(_dev, 1, &r);
					}
					Barrier(f.cmd, im.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
						VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
					VkBufferImageCopy rg{};
					rg.bufferOffset = off;
					rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
					rg.imageExtent = { im.w, im.h, 1 };
					vkCmdCopyBufferToImage(f.cmd, f.up, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
					Barrier(f.cmd, im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
						VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
					return true;
				}

				bool UploadSource(FrameRes& f, const SourceFrame& s)
				{
					const VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
					if (_src.w != s.w || _src.h != s.h) {
						_srcVersion = ~0ULL;
						if (!MakeImage(_src, VK_FORMAT_R8G8B8A8_UNORM, s.w, s.h, use)) return false;
						_srcView = _src.view;
					}
					const bool wantDepth = s.depth && s.dw && s.dh && _r16Ok;
					if (wantDepth && (_srcDepth.w != s.dw || _srcDepth.h != s.dh)) {
						_srcVersion = ~0ULL;
						if (!MakeImage(_srcDepth, VK_FORMAT_R16_UNORM, s.dw, s.dh, use)) return false;
						_srcDepthView = _srcDepth.view;
					}
					if (s.version != _srcVersion) {
						if (!UploadImage(f, _src, s.rgba, static_cast<std::size_t>(s.w) * s.h * 4)) return false;
						_srcHasDepth = wantDepth && UploadImage(f, _srcDepth, s.depth, static_cast<std::size_t>(s.dw) * s.dh * 2);
						_srcDw = s.dw;
						_srcDh = s.dh;
						_srcVersion = s.version;
					}
					return true;
				}

				bool UploadLut(FrameRes& f)
				{
					if (!_lut.rgba || _lut.n < 2 || _lut.rows < _lut.n + kLutExtraRows) return false;
					if (_lutView && _lutVersion == _lut.version) return true;
					// (the texture's height is the buffer's: n + kLutExtraRows + the Editor masks' own LUTs, kLutMaskRows)
					if (_lutImg.w != _lut.n * _lut.n || _lutImg.h != _lut.rows) {
						_lutView = VK_NULL_HANDLE;
						if (!MakeImage(_lutImg, VK_FORMAT_R8G8B8A8_UNORM, _lut.n * _lut.n, _lut.rows, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) return false;
					}
					if (!UploadImage(f, _lutImg, _lut.rgba, static_cast<std::size_t>(_lut.n) * _lut.n * _lut.rows * 4)) return false;
					_lutView = _lutImg.view;
					_lutVersion = _lut.version;
					return true;
				}

				bool LoadAll()
				{
#define PM_VK(n) n = _f.Get<PFN_##n>(#n); if (!n) { log::Info("vulkan: missing " #n); return false; }
					PM_VK(vkCreateRenderPass) PM_VK(vkDestroyRenderPass) PM_VK(vkCreateCommandPool) PM_VK(vkDestroyCommandPool) PM_VK(vkCreateImageView)
					PM_VK(vkDestroyImageView) PM_VK(vkCreateFramebuffer) PM_VK(vkDestroyFramebuffer) PM_VK(vkAllocateCommandBuffers) PM_VK(vkCreateFence)
					PM_VK(vkDestroyFence) PM_VK(vkCreateSemaphore) PM_VK(vkDestroySemaphore) PM_VK(vkWaitForFences) PM_VK(vkResetFences)
					PM_VK(vkResetCommandBuffer) PM_VK(vkBeginCommandBuffer) PM_VK(vkEndCommandBuffer) PM_VK(vkCmdPipelineBarrier) PM_VK(vkCmdCopyImageToBuffer)
					PM_VK(vkCmdBeginRenderPass) PM_VK(vkCmdEndRenderPass) PM_VK(vkQueueSubmit) PM_VK(vkDeviceWaitIdle) PM_VK(vkCreateBuffer) PM_VK(vkDestroyBuffer)
					PM_VK(vkGetBufferMemoryRequirements) PM_VK(vkAllocateMemory) PM_VK(vkFreeMemory) PM_VK(vkBindBufferMemory) PM_VK(vkMapMemory) PM_VK(vkUnmapMemory)
					PM_VK(vkInvalidateMappedMemoryRanges) PM_VK(vkGetFenceStatus)
					PM_VK(vkCreateImage) PM_VK(vkDestroyImage) PM_VK(vkGetImageMemoryRequirements) PM_VK(vkBindImageMemory) PM_VK(vkCreateSampler) PM_VK(vkDestroySampler)
					PM_VK(vkCreateDescriptorSetLayout) PM_VK(vkDestroyDescriptorSetLayout) PM_VK(vkCreateDescriptorPool) PM_VK(vkDestroyDescriptorPool)
					PM_VK(vkAllocateDescriptorSets) PM_VK(vkUpdateDescriptorSets) PM_VK(vkCreatePipelineLayout) PM_VK(vkDestroyPipelineLayout) PM_VK(vkCreateShaderModule)
					PM_VK(vkDestroyShaderModule) PM_VK(vkCreateGraphicsPipelines) PM_VK(vkDestroyPipeline) PM_VK(vkCmdCopyImage) PM_VK(vkCmdBlitImage) PM_VK(vkCmdCopyBufferToImage)
					PM_VK(vkCmdBindPipeline) PM_VK(vkCmdBindDescriptorSets) PM_VK(vkCmdPushConstants) PM_VK(vkCmdSetViewport) PM_VK(vkCmdSetScissor) PM_VK(vkCmdDraw)
					PM_VK(vkFlushMappedMemoryRanges) PM_VK(vkCmdSetBlendConstants)
#undef PM_VK
					vkCreatePipelineCache = _f.Get<PFN_vkCreatePipelineCache>("vkCreatePipelineCache");
					vkCmdResetQueryPool = _f.Get<PFN_vkCmdResetQueryPool>("vkCmdResetQueryPool");
					vkCreateQueryPool = _f.Get<PFN_vkCreateQueryPool>("vkCreateQueryPool");
					vkDestroyQueryPool = _f.Get<PFN_vkDestroyQueryPool>("vkDestroyQueryPool");
					vkGetQueryPoolResults = _f.Get<PFN_vkGetQueryPoolResults>("vkGetQueryPoolResults");
					vkCmdWriteTimestamp = vkCmdResetQueryPool && vkCreateQueryPool && vkGetQueryPoolResults ? _f.Get<PFN_vkCmdWriteTimestamp>("vkCmdWriteTimestamp") : nullptr;
					auto inst =[](const char* n) { return reinterpret_cast<void*>(GetProcAddress(g_loader, n)); };
					vkGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(inst("vkGetPhysicalDeviceMemoryProperties"));
					vkGetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(inst("vkGetPhysicalDeviceProperties"));
					vkGetPhysicalDeviceFormatProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(inst("vkGetPhysicalDeviceFormatProperties"));
					return vkGetPhysicalDeviceMemoryProperties && vkGetPhysicalDeviceProperties && vkGetPhysicalDeviceFormatProperties;
				}

				void Barrier(VkCommandBuffer c, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds,
					uint32_t level = 0, uint32_t levels = 1)
				{
					VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
					b.oldLayout = from;
					b.newLayout = to;
					b.srcAccessMask = sa;
					b.dstAccessMask = da;
					b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					b.image = img;
					b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, level, levels, 0, 1 };
					vkCmdPipelineBarrier(c, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
				}

				// ---- video recording: the shown frame into one of a few host buffers, read by the recorder's thread a frame or
				// two later (never waited for on the present thread) ----
				struct RecSlot
				{
					VkBuffer         buf = VK_NULL_HANDLE;
					VkDeviceMemory   mem = VK_NULL_HANDLE;
					std::uint8_t*    map = nullptr;
					std::atomic<int> state{ 0 };  // 0 free, 1 the GPU is copying into it, 2 the recorder is reading it
					int              frame = -1;  // whose fence says the copy is done
					std::int64_t     t = 0;
					std::uint32_t    w = 0, h = 0;  // the copied area (tightly packed in the buffer)
				};
				static constexpr int kRecSlots = 4;

				bool EnsureRecSlots(std::size_t bytes)
				{
					if (_recBytes == bytes) return true;
					if (_recBytes) return false;  // (the size only changes with the swapchain, and Shutdown frees them)
					VkPhysicalDeviceMemoryProperties mp{};
					vkGetPhysicalDeviceMemoryProperties(_phys, &mp);
					for (auto& s : _recSlots) {
						VkBufferCreateInfo bc{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
						bc.size = bytes;
						bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
						bool ok = vkCreateBuffer(_dev, &bc, nullptr, &s.buf) == VK_SUCCESS;
						VkMemoryRequirements req{};
						if (ok) vkGetBufferMemoryRequirements(_dev, s.buf, &req);
						int pick = -1;
						for (int pass = 0; ok && pass < 2 && pick < 0; ++pass) {  // host-visible, cached if possible (fast CPU reads)
							for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
								const auto fl = mp.memoryTypes[i].propertyFlags;
								if (!(req.memoryTypeBits & (1u << i)) || !(fl & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
								if (pass == 0 && !(fl & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) continue;
								pick = static_cast<int>(i);
								_recCoherent = (fl & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
								_recCached = (fl & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
								break;
							}
						}
						VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
						ai.allocationSize = req.size;
						ai.memoryTypeIndex = static_cast<uint32_t>(std::max(pick, 0));
						void* m = nullptr;
						ok = ok && pick >= 0 && vkAllocateMemory(_dev, &ai, nullptr, &s.mem) == VK_SUCCESS && vkBindBufferMemory(_dev, s.buf, s.mem, 0) == VK_SUCCESS &&
							vkMapMemory(_dev, s.mem, 0, VK_WHOLE_SIZE, 0, &m) == VK_SUCCESS;
						if (!ok) {
							log::Info("vulkan: no memory for the video recording's frame buffers ({} MB each)", bytes >> 20);
							_recBytes = bytes;  // (so FreeRecSlots releases what was made)
							FreeRecSlots();
							return false;
						}
						s.map = static_cast<std::uint8_t*>(m);
						s.state = 0;
					}
					_recBytes = bytes;
					log::Info("vulkan: video recording buffers ready ({} x {} MB, {} memory)", kRecSlots, bytes >> 20, _recCached ? "cached" : "uncached");
					return true;
				}

				void FreeRecSlots()
				{
					if (!_recBytes) return;
					for (int i = 0; i < 3000; ++i) {  // the recorder's thread lets go of a frame within milliseconds
						bool reading = false;
						for (auto& s : _recSlots) reading = reading || s.state.load() == 2;
						if (!reading) break;
						Sleep(1);
					}
					for (auto& s : _recSlots) {
						if (s.map) vkUnmapMemory(_dev, s.mem);
						if (s.buf) vkDestroyBuffer(_dev, s.buf, nullptr);
						if (s.mem) vkFreeMemory(_dev, s.mem, nullptr);
						s.buf = VK_NULL_HANDLE, s.mem = VK_NULL_HANDLE, s.map = nullptr, s.state = 0, s.frame = -1;
					}
					_recBytes = 0;
				}

				// Present thread, right after this frame's own fence was waited for: copies the GPU has finished go to the recorder.
				void RecPump(int cur)
				{
					if (!_recBytes) return;
					for (auto& s : _recSlots) {
						if (s.state.load() != 1) continue;
						const bool done = s.frame == cur || s.frame < 0 || static_cast<std::size_t>(s.frame) >= _frames.size() ||
							vkGetFenceStatus(_dev, _frames[static_cast<std::size_t>(s.frame)].fence) == VK_SUCCESS;
						if (!done) continue;
						if (!_rec) {
							s.state = 0;
							continue;
						}
						if (!_recCoherent) {
							VkMappedMemoryRange r{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
							r.memory = s.mem;
							r.size = VK_WHOLE_SIZE;
							vkInvalidateMappedMemoryRanges(_dev, 1, &r);
						}
						s.state = 2;
						_rec->Frame(s.map, s.w * 4, s.w, s.h, FormatOf(_format), s.t, &s.state);
					}
				}

				void RecCopy(VkCommandBuffer cmd, VkImage img, std::int64_t t)
				{
					if (!EnsureRecSlots(static_cast<std::size_t>(_extent.width) * _extent.height * 4)) return;
					RecSlot* slot = nullptr;
					for (auto& s : _recSlots)
						if (!slot && s.state.load() == 0) slot = &s;
					if (!slot) return;  // the encoder is behind: this frame is left out (the game is never held up)
					Barrier(cmd, img, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
						VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
					// only the framing aspect's part of the picture (the user 2026-12-07: "if i make an ultra wide video it should be ultra
					// wide, same with if i make a vertical video"); the buffers stay whole-picture sized, the copy is tightly packed
					std::uint32_t cx = 0, cy = 0, cw = _extent.width, ch = _extent.height;
					if (_recCrop[2] > 0 && _recCrop[3] > 0) {
						cx = std::min(static_cast<std::uint32_t>(_recCrop[0]), _extent.width - 2);
						cy = std::min(static_cast<std::uint32_t>(_recCrop[1]), _extent.height - 2);
						cw = std::min(static_cast<std::uint32_t>(_recCrop[2]), _extent.width - cx) & ~1u;
						ch = std::min(static_cast<std::uint32_t>(_recCrop[3]), _extent.height - cy) & ~1u;
					}
					VkBufferImageCopy rg{};
					rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
					rg.imageOffset = { static_cast<std::int32_t>(cx), static_cast<std::int32_t>(cy), 0 };
					rg.imageExtent = { cw, ch, 1 };
					vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot->buf, 1, &rg);
					slot->w = cw, slot->h = ch;
					Barrier(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0,
						VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
					VkBufferMemoryBarrier hb{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
					hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
					hb.srcQueueFamilyIndex = hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					hb.buffer = slot->buf;
					hb.size = VK_WHOLE_SIZE;
					vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb, 0, nullptr);
					slot->frame = static_cast<int>(g_cur.image);
					slot->t = t;
					slot->state = 1;
				}

				rec::Recorder*                 _rec = nullptr;
				std::array<int, 4>             _recCrop{};
				void SetRecordCrop(int x, int y, int w, int h) override { _recCrop = { x, y, w, h }; }
				std::array<RecSlot, kRecSlots> _recSlots;
				std::size_t                    _recBytes = 0;
				bool                           _recCoherent = true, _recCached = false;

				bool EnsureReadback(std::size_t bytes)
				{
					if (_rb && _rbSize >= bytes) return true;
					if (_rb) vkDestroyBuffer(_dev, _rb, nullptr), _rb = VK_NULL_HANDLE;
					if (_rbMem) vkFreeMemory(_dev, _rbMem, nullptr), _rbMem = VK_NULL_HANDLE;
					VkBufferCreateInfo bc{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
					bc.size = bytes;
					bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
					if (vkCreateBuffer(_dev, &bc, nullptr, &_rb) != VK_SUCCESS) return false;
					VkMemoryRequirements req{};
					vkGetBufferMemoryRequirements(_dev, _rb, &req);
					VkPhysicalDeviceMemoryProperties mp{};
					vkGetPhysicalDeviceMemoryProperties(_phys, &mp);
					int pick = -1;
					for (int pass = 0; pass < 2 && pick < 0; ++pass) {  // host-visible, cached if possible (fast CPU reads)
						for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
							const auto fl = mp.memoryTypes[i].propertyFlags;
							if (!(req.memoryTypeBits & (1u << i)) || !(fl & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
							if (pass == 0 && !(fl & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) continue;
							pick = static_cast<int>(i);
							_rbCoherent = (fl & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
							break;
						}
					}
					if (pick < 0) return false;
					VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
					ai.allocationSize = req.size;
					ai.memoryTypeIndex = static_cast<uint32_t>(pick);
					if (vkAllocateMemory(_dev, &ai, nullptr, &_rbMem) != VK_SUCCESS || vkBindBufferMemory(_dev, _rb, _rbMem, 0) != VK_SUCCESS) return false;
					_rbSize = bytes;
					return true;
				}

				Fns                   _f;
				VkDevice              _dev = VK_NULL_HANDLE;
				VkPhysicalDevice      _phys = VK_NULL_HANDLE;
				VkSwapchainKHR        _swap = VK_NULL_HANDLE;
				VkQueue               _queue = VK_NULL_HANDLE;
				uint32_t              _family = 0;
				VkFormat              _format = VK_FORMAT_UNDEFINED;
				VkExtent2D            _extent{};
				std::vector<VkImage>  _images;
				bool                  _transferSrc = false, _imgui = false, _rbCoherent = true;
				VkRenderPass          _rp = VK_NULL_HANDLE;
				VkCommandPool         _pool = VK_NULL_HANDLE;
				std::vector<FrameRes> _frames;
				VkBuffer              _rb = VK_NULL_HANDLE;
				VkDeviceMemory        _rbMem = VK_NULL_HANDLE;
				std::size_t           _rbSize = 0;
				// film pass
				bool                  _filmOk = false, _srgb = false, _r16Ok = false, _srcHasDepth = false;
				Img                   _film, _src, _srcDepth, _lutImg;
				VkImageView           _filmView = VK_NULL_HANDLE, _srcView = VK_NULL_HANDLE, _srcDepthView = VK_NULL_HANDLE, _lutView = VK_NULL_HANDLE;
				VkSampler             _linear = VK_NULL_HANDLE, _nearest = VK_NULL_HANDLE;
				VkDescriptorSetLayout _setLayout = VK_NULL_HANDLE;
				VkDescriptorPool      _descPool = VK_NULL_HANDLE;
				VkPipelineLayout      _pipeLayout = VK_NULL_HANDLE;
				VkPipeline            _pipe = VK_NULL_HANDLE;
				// live accumulation: a linear float image the frames are blended into (+ static base-camera depth snapshot for weather/FX)
				Img                   _acc;
				Img                   _accDepth;
				bool                  _accDepthOk = false;
				Img                   _lit;  // (the light pass's image, with mip levels)
				VkImageView           _litRt = VK_NULL_HANDLE;
				VkFramebuffer         _litFb = VK_NULL_HANDLE;
				bool                  _litOk = false, _litFresh = true;
				Img                   _half;  // (the half-resolution blur, 1080p+)
				VkFramebuffer         _halfFb = VK_NULL_HANDLE;
				bool                  _halfOk = false, _halfFresh = true;
				VkRenderPass          _accRp = VK_NULL_HANDLE;
				VkFramebuffer         _accFb = VK_NULL_HANDLE;
				VkPipeline            _accPipe = VK_NULL_HANDLE;
				bool                  _accOk = false, _accFresh = true, _accWasLit = false;
				float                 _accAlpha = -1.0F;
				std::uint64_t         _srcVersion = ~0ULL, _lutVersion = ~0ULL;
				std::uint32_t         _srcDw = 0, _srcDh = 0;
				float                 _probeU = 0.5F, _probeV = 0.5F;  // autofocus probe (VkDepth)
				bool                  _probeWant = false;
				GradeLut              _lut;
				// the film pass before frame generation (Hookshot / Longshot): its own copy, output ring and pipeline at the game
				// frame's size, recorded on the game's render thread
				std::mutex                _pfMu;           // _pfFilm, _pfHave, _pfLutOk
				FilmParams                _pfFilm{};
				bool                      _pfHave = false, _pfLutOk = false;
				std::atomic<bool>         _pfWanted{ false };
				std::atomic<long long>    _pfLastMs{ 0 };  // when it last ran (GetTickCount64)
				// GPU time of photomode's own passes (test: logged every 300 measurements; `frametimes` reads the last average)
				VkQueryPool               _tq = VK_NULL_HANDLE;
				float                     _tqPeriod = 0.0F;  // ns per tick
				unsigned                  _tqNext = 0;
				std::uint64_t             _tqPending = 0;  // bit per pair written and not yet read
				int                       _tqKind[32]{};
				double                    _tqSum[2]{}, _tqMax[2]{};
				int                       _tqCount[2]{};
				static constexpr unsigned kTq = 32;
				std::mutex                _tqMu;
				int TimerBegin(VkCommandBuffer c, int kind)
				{
					std::scoped_lock l(_tqMu);
					if (!vkCmdWriteTimestamp) return -1;
					if (!_tq) {
						VkPhysicalDeviceProperties props{};
						vkGetPhysicalDeviceProperties(_phys, &props);
						_tqPeriod = props.limits.timestampPeriod;
						VkQueryPoolCreateInfo qi{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
						qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
						qi.queryCount = kTq * 2;
						if (_tqPeriod <= 0 || vkCreateQueryPool(_dev, &qi, nullptr, &_tq) != VK_SUCCESS) { vkCmdWriteTimestamp = nullptr; return -1; }
					}
					const unsigned i = _tqNext++ % kTq;
					// the longest gap between two of these passes (a hitch the user feels, and hears as music stutter: the user 2026-11-29)
					static double s_gapMax[2]{}, s_last[2]{};
					{
						LARGE_INTEGER qc, qf;
						QueryPerformanceCounter(&qc), QueryPerformanceFrequency(&qf);
						const double nowMs = static_cast<double>(qc.QuadPart) * 1000.0 / static_cast<double>(qf.QuadPart);
						const int kk = kind ? 1 : 0;
						if (s_last[kk] > 0) s_gapMax[kk] = std::max(s_gapMax[kk], nowMs - s_last[kk]);
						s_last[kk] = nowMs;
					}
					if (_tqPending & (1ULL << i)) {  // read the pair this slot held (written kTq passes ago)
						std::uint64_t t[2]{};
						if (vkGetQueryPoolResults(_dev, _tq, i * 2, 2, sizeof(t), t, sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
							const double ms = static_cast<double>(t[1] - t[0]) * _tqPeriod * 1e-6;
							const int    k = _tqKind[i];
							if (k == 0 || (k == 1 && static_cast<long long>(GetTickCount64()) - _pfLastMs.load() >= 150)) {
								const float prev = _lastGpuMs.load(std::memory_order_relaxed);
								_lastGpuMs.store(prev < 0.0F ? static_cast<float>(ms) : prev * 0.90F + static_cast<float>(ms) * 0.10F, std::memory_order_relaxed);
							}
							_tqSum[k] += ms, _tqMax[k] = std::max(_tqMax[k], ms), ++_tqCount[k];
							if (_tqCount[k] >= 300) {
								log::Info("gpu: photomode's {} pass avg {:.2f} max {:.2f} ms ({} frames), longest gap between frames {:.1f} ms", k ? "present" : "game-frame", _tqSum[k] / _tqCount[k], _tqMax[k], _tqCount[k], s_gapMax[k ? 1 : 0]);
								s_gapMax[k ? 1 : 0] = 0;
								_tqSum[k] = _tqMax[k] = 0, _tqCount[k] = 0;
							}
						}
						_tqPending &= ~(1ULL << i);
					}
					vkCmdResetQueryPool(c, _tq, i * 2, 2);
					vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, _tq, i * 2);
					_tqKind[i] = kind;
					return static_cast<int>(i);
				}
				void TimerEnd(VkCommandBuffer c, int i)
				{
					std::scoped_lock l(_tqMu);
					if (i < 0 || !vkCmdWriteTimestamp) return;
					vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, _tq, static_cast<uint32_t>(i) * 2 + 1);
					_tqPending |= 1ULL << i;
				}
				static constexpr unsigned kPfRing = 4;
				Img                       _pfCopy, _pfOut[kPfRing], _pfHalf, _pfWork;
				int                       _lastSubmit = -1;  // the swap chain image of our last submit (low latency wait)
				double                    _llSum = 0;
				int                       _llCount = 0;
				VkFramebuffer             _pfFb[kPfRing]{};
				VkFramebuffer             _pfHalfFb = VK_NULL_HANDLE;
				VkFramebuffer             _pfWorkFb = VK_NULL_HANDLE;
				bool                      _pfHalfOk = false, _pfHalfFresh = true;
				VkDescriptorSet           _pfSet[kPfRing]{};
				VkDescriptorSet           _pfHalfSet[kPfRing]{};
				VkRenderPass              _pfRp = VK_NULL_HANDLE;
				AsyncPipe                 _apMain, _apAcc, _apPf;  // (film, live accumulation, film before frame generation)
				VkDescriptorPool          _pfPool = VK_NULL_HANDLE;
				VkFormat                  _pfFormat = VK_FORMAT_UNDEFINED;
				std::uint32_t             _pfW = 0, _pfH = 0, _pfCropW = 0, _pfCropH = 0;
				std::uint32_t             _pfLoggedW = 0, _pfLoggedH = 0, _pfLoggedCw = 0, _pfLoggedCh = 0;
				unsigned                  _pfNext = 0;
				bool                      _pfBroken = false;
			public:
				static inline std::atomic<RendererVk*> s_live{ nullptr };
				[[nodiscard]] float LastGpuMs() const override { return _lastGpuMs.load(std::memory_order_relaxed); }
			private:
				std::atomic<float> _lastGpuMs{ -1.0F };

				PFN_vkCreateImage vkCreateImage = nullptr;
				PFN_vkDestroyImage vkDestroyImage = nullptr;
				PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
				PFN_vkBindImageMemory vkBindImageMemory = nullptr;
				PFN_vkCreateSampler vkCreateSampler = nullptr;
				PFN_vkDestroySampler vkDestroySampler = nullptr;
				PFN_vkCreateDescriptorSetLayout vkCreateDescriptorSetLayout = nullptr;
				PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout = nullptr;
				PFN_vkCreateDescriptorPool vkCreateDescriptorPool = nullptr;
				PFN_vkDestroyDescriptorPool vkDestroyDescriptorPool = nullptr;
				PFN_vkAllocateDescriptorSets vkAllocateDescriptorSets = nullptr;
				PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets = nullptr;
				PFN_vkCreatePipelineLayout vkCreatePipelineLayout = nullptr;
				PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout = nullptr;
				PFN_vkCreateShaderModule vkCreateShaderModule = nullptr;
				PFN_vkDestroyShaderModule vkDestroyShaderModule = nullptr;
				PFN_vkCreateGraphicsPipelines vkCreateGraphicsPipelines = nullptr;
				PFN_vkDestroyPipeline vkDestroyPipeline = nullptr;
				PFN_vkCmdCopyImage vkCmdCopyImage = nullptr;
				PFN_vkCmdBlitImage vkCmdBlitImage = nullptr;
				PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage = nullptr;
				PFN_vkCmdBindPipeline vkCmdBindPipeline = nullptr;
				PFN_vkCmdBindDescriptorSets vkCmdBindDescriptorSets = nullptr;
				PFN_vkCmdPushConstants vkCmdPushConstants = nullptr;
				PFN_vkCmdSetViewport vkCmdSetViewport = nullptr;
				PFN_vkCmdSetBlendConstants vkCmdSetBlendConstants = nullptr;
				PFN_vkCmdWriteTimestamp vkCmdWriteTimestamp = nullptr;  // (optional: GPU timers)
				PFN_vkCreatePipelineCache vkCreatePipelineCache = nullptr;  // (optional: see g_pipeCaches)
				PFN_vkCmdResetQueryPool vkCmdResetQueryPool = nullptr;
				PFN_vkCreateQueryPool   vkCreateQueryPool = nullptr;
				PFN_vkDestroyQueryPool  vkDestroyQueryPool = nullptr;
				PFN_vkGetQueryPoolResults vkGetQueryPoolResults = nullptr;
				PFN_vkCmdSetScissor vkCmdSetScissor = nullptr;
				PFN_vkCmdDraw vkCmdDraw = nullptr;
				PFN_vkFlushMappedMemoryRanges vkFlushMappedMemoryRanges = nullptr;
				PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties = nullptr;
				PFN_vkGetPhysicalDeviceFormatProperties vkGetPhysicalDeviceFormatProperties = nullptr;

				PFN_vkCreateRenderPass vkCreateRenderPass = nullptr;
				PFN_vkDestroyRenderPass vkDestroyRenderPass = nullptr;
				PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
				PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
				PFN_vkCreateImageView vkCreateImageView = nullptr;
				PFN_vkDestroyImageView vkDestroyImageView = nullptr;
				PFN_vkCreateFramebuffer vkCreateFramebuffer = nullptr;
				PFN_vkDestroyFramebuffer vkDestroyFramebuffer = nullptr;
				PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
				PFN_vkCreateFence vkCreateFence = nullptr;
				PFN_vkDestroyFence vkDestroyFence = nullptr;
				PFN_vkCreateSemaphore vkCreateSemaphore = nullptr;
				PFN_vkDestroySemaphore vkDestroySemaphore = nullptr;
				PFN_vkWaitForFences vkWaitForFences = nullptr;
			PFN_vkGetFenceStatus vkGetFenceStatus = nullptr;
				PFN_vkResetFences vkResetFences = nullptr;
				PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
				PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
				PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
				PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
				PFN_vkCmdCopyImageToBuffer vkCmdCopyImageToBuffer = nullptr;
				PFN_vkCmdBeginRenderPass vkCmdBeginRenderPass = nullptr;
				PFN_vkCmdEndRenderPass vkCmdEndRenderPass = nullptr;
				PFN_vkQueueSubmit vkQueueSubmit = nullptr;
				PFN_vkDeviceWaitIdle vkDeviceWaitIdle = nullptr;
				PFN_vkCreateBuffer vkCreateBuffer = nullptr;
				PFN_vkDestroyBuffer vkDestroyBuffer = nullptr;
				PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
				PFN_vkAllocateMemory vkAllocateMemory = nullptr;
				PFN_vkFreeMemory vkFreeMemory = nullptr;
				PFN_vkBindBufferMemory vkBindBufferMemory = nullptr;
				PFN_vkMapMemory vkMapMemory = nullptr;
				PFN_vkUnmapMemory vkUnmapMemory = nullptr;
				PFN_vkInvalidateMappedMemoryRanges vkInvalidateMappedMemoryRanges = nullptr;
				PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
			};
		}

		void* FilmBeforeFramegen(void* a_cmd, void* a_src, unsigned, unsigned, const int* a_crop)
		{
			std::scoped_lock l(g_pfLife);
			RendererVk* r = RendererVk::s_live.load();
			if (!r) return nullptr;
			return r->FilmBeforeFramegen(static_cast<VkCommandBuffer>(a_cmd), static_cast<VkImageView>(a_src), a_crop);
		}
		BlurLoad GetBlurLoad()
		{
			BlurLoad b;
			b.state = g_blurState.load();
			const double now = static_cast<double>(GetTickCount64());
			// Once the live film + accumulation pipelines are compiled and ready, blur is already working:
			// switch immediately to "Blur ready" instead of leaving "Blur loading" up for redundant warm-up stages.
			if (b.state == 1 || b.state == 2) {
				std::scoped_lock l(g_pfLife);
				if (RendererVk* r = RendererVk::s_live.load(); r && r->FilmReady()) {
					g_blurT0 = static_cast<int64_t>(now);
					g_blurState = 3;
					b.state = 3;
				}
			}
			b.elapsed = (now - static_cast<double>(g_blurT0.load())) / 1000.0;
			if (b.state == 2) {
				const int st = std::clamp(g_blurStage.load(), 0, 3), n = std::clamp(g_blurStages.load(), 1, 4);
				double total = 0, before = 0;
				for (int i = 0; i < n; ++i) {
					total += g_blurExpect[i];
					if (i < st) before += g_blurExpect[i];
				}
				const double inStage = std::min((now - static_cast<double>(g_blurStageT0.load())) / 1000.0, g_blurExpect[st] * 0.95);
				b.left = std::max(1.0, total - before - inStage);
				b.fraction = static_cast<float>(std::clamp((before + inStage) / total, 0.0, 1.0));
				b.stage = st;
				b.stages = n;
				b.measured = g_blurMeasured.load();
			}
			if (b.state == 3 && b.elapsed > 4.0) b.state = 0;
			return b;
		}

	}

	std::unique_ptr<IRenderer> CreateRendererVk() { return std::make_unique<vk::RendererVk>(); }
}
