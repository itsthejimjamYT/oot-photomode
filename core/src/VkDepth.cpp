#include "Hooks.h"
#include "VkDepth.h"

#include "Depth.h"
#include "Log.h"

#include <MinHook.h>
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace pm::vkdepth
{
	namespace
	{
		namespace spv
		{
#include "depth_resolve_ms_spv.h"
#include "depth_resolve_spv.h"
#include "film_vert_spv.h"
		}

		bool IsDepthFormat(VkFormat f)
		{
			switch (f) {
			case VK_FORMAT_D16_UNORM:
			case VK_FORMAT_X8_D24_UNORM_PACK32:
			case VK_FORMAT_D32_SFLOAT:
			case VK_FORMAT_D16_UNORM_S8_UINT:
			case VK_FORMAT_D24_UNORM_S8_UINT:
			case VK_FORMAT_D32_SFLOAT_S8_UINT: return true;
			default: return false;
			}
		}
		bool HasStencil(VkFormat f) { return f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT; }
		VkImageAspectFlags Aspects(VkFormat f) { return VK_IMAGE_ASPECT_DEPTH_BIT | (HasStencil(f) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0); }

		struct ImgInfo
		{
			VkDevice              dev = VK_NULL_HANDLE;
			VkFormat              format = VK_FORMAT_UNDEFINED;
			std::uint32_t         w = 0, h = 0, layers = 1;
			VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
			bool                  transferSrc = false;
			std::uint32_t         binds = 0, lastBinds = 0;
			int                   reversed = -1;
			std::uint64_t         lastUsed = 0;
			// the game's depth passes on this image since one started it afresh (load op not LOAD), and how many the last
			// such run had: the copy is taken only after the last one (see CopyAtEnd)
			std::uint32_t         runPasses = 0, lastRun = 0;
		};
		struct ViewInfo
		{
			VkImage       image = VK_NULL_HANDLE;
			std::uint32_t mip = 0, layer = 0;
		};
		struct PassInfo
		{
			int           depthIndex = -1;  // attachment index of the depth attachment (first subpass that has one)
			VkImageLayout finalLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			bool          store = false, clear = false;
		};
		struct FbInfo
		{
			std::vector<VkImageView> views;  // empty for imageless framebuffers (views come with vkCmdBeginRenderPass)
		};
		struct CmdState  // a render pass / dynamic rendering using a depth image, open on a command buffer
		{
			VkImage       image = VK_NULL_HANDLE;
			VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;  // the image's layout once the pass has ended
			std::uint32_t mip = 0, layer = 0;
			bool          store = false;
		};

		struct Fns
		{
			PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
			PFN_vkAllocateMemory             vkAllocateMemory = nullptr;
			PFN_vkFreeMemory                 vkFreeMemory = nullptr;
			PFN_vkBindImageMemory            vkBindImageMemory = nullptr;
			PFN_vkCmdPipelineBarrier         vkCmdPipelineBarrier = nullptr;
			PFN_vkCmdCopyImage               vkCmdCopyImage = nullptr;
			PFN_vkCmdCopyImageToBuffer       vkCmdCopyImageToBuffer = nullptr;
			PFN_vkCreateBuffer               vkCreateBuffer = nullptr;
			PFN_vkDestroyBuffer              vkDestroyBuffer = nullptr;
			PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
			PFN_vkBindBufferMemory           vkBindBufferMemory = nullptr;
			PFN_vkMapMemory                  vkMapMemory = nullptr;
			PFN_vkUnmapMemory                vkUnmapMemory = nullptr;
			PFN_vkInvalidateMappedMemoryRanges vkInvalidateMappedMemoryRanges = nullptr;
			PFN_vkCreateSampler              vkCreateSampler = nullptr;
			PFN_vkCreateDescriptorSetLayout  vkCreateDescriptorSetLayout = nullptr;
			PFN_vkCreatePipelineLayout       vkCreatePipelineLayout = nullptr;
			PFN_vkCreateDescriptorPool       vkCreateDescriptorPool = nullptr;
			PFN_vkAllocateDescriptorSets     vkAllocateDescriptorSets = nullptr;
			PFN_vkFreeDescriptorSets         vkFreeDescriptorSets = nullptr;
			PFN_vkUpdateDescriptorSets       vkUpdateDescriptorSets = nullptr;
			PFN_vkCreateShaderModule         vkCreateShaderModule = nullptr;
			PFN_vkDestroyShaderModule        vkDestroyShaderModule = nullptr;
			PFN_vkCreateGraphicsPipelines    vkCreateGraphicsPipelines = nullptr;
			PFN_vkCmdBindPipeline            vkCmdBindPipeline = nullptr;
			PFN_vkCmdBindDescriptorSets      vkCmdBindDescriptorSets = nullptr;
			PFN_vkCmdPushConstants           vkCmdPushConstants = nullptr;
			PFN_vkCmdSetViewport             vkCmdSetViewport = nullptr;
			PFN_vkCmdSetScissor              vkCmdSetScissor = nullptr;
			PFN_vkCmdDraw                    vkCmdDraw = nullptr;
			PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
			VkPhysicalDevice                 phys = VK_NULL_HANDLE;
			bool                             ok = false;
		};

		// originals of the hooked functions (one trampoline per driver entry point)
		PFN_vkCreateImage            o_createImage = nullptr;
		PFN_vkDestroyImage           o_destroyImage = nullptr;
		PFN_vkCreateImageView        o_createView = nullptr;
		PFN_vkDestroyImageView       o_destroyView = nullptr;
		PFN_vkCreateRenderPass       o_createRp = nullptr;
		PFN_vkCreateRenderPass2      o_createRp2 = nullptr;
		PFN_vkCreateRenderPass2      o_createRp2Khr = nullptr;
		PFN_vkDestroyRenderPass      o_destroyRp = nullptr;
		PFN_vkCreateFramebuffer      o_createFb = nullptr;
		PFN_vkDestroyFramebuffer     o_destroyFb = nullptr;
		PFN_vkCmdBeginRenderPass     o_beginRp = nullptr;
		PFN_vkCmdBeginRenderPass2    o_beginRp2 = nullptr;
		PFN_vkCmdBeginRenderPass2    o_beginRp2Khr = nullptr;
		PFN_vkCmdEndRenderPass       o_endRp = nullptr;
		PFN_vkCmdEndRenderPass2      o_endRp2 = nullptr;
		PFN_vkCmdEndRenderPass2      o_endRp2Khr = nullptr;
		PFN_vkCmdBeginRendering      o_beginDr = nullptr;
		PFN_vkCmdBeginRendering      o_beginDrKhr = nullptr;
		PFN_vkCmdEndRendering        o_endDr = nullptr;
		PFN_vkCmdEndRendering        o_endDrKhr = nullptr;

		std::recursive_mutex                             g_lock;  // everything below (recursive: driver/layer hooks may re-enter during Vulkan calls)
		std::unordered_map<VkImage, ImgInfo>             g_images;
		std::uint32_t                                    g_bbW = 0, g_bbH = 0;  // the window's back buffer at the last pick
		std::unordered_map<VkImageView, ViewInfo>        g_views;
		struct ColorImg
		{
			VkFormat          format = VK_FORMAT_UNDEFINED;
			std::uint32_t     w = 0, h = 0;
			VkImageUsageFlags usage = 0;
			std::uint32_t     mips = 1, layers = 1;
		};
		std::unordered_map<VkImage, ColorImg>            g_colorImgs;   // the game's colour targets (for the picture frame generation reads)
		std::unordered_map<VkImageView, ViewInfo>        g_colorViews;
		std::unordered_map<VkRenderPass, PassInfo>       g_passes;
		std::unordered_map<VkFramebuffer, FbInfo>        g_fbs;
		std::unordered_map<VkCommandBuffer, CmdState>    g_cmds;
		std::unordered_map<VkDevice, Fns>                g_fns;
		std::unordered_map<void*, void*>                 g_hooked;  // target -> original
		VkImage                                          g_cand = VK_NULL_HANDLE;
		std::uint64_t                                    g_frame = 0;
		int                                              g_missing = 0;

		// photomode's copy of the candidate (same format and sample count), written in the game's command buffers
		struct Copy
		{
			VkDevice              dev = VK_NULL_HANDLE;
			VkImage               image = VK_NULL_HANDLE;
			VkDeviceMemory        mem = VK_NULL_HANDLE;
			VkImageView           view = VK_NULL_HANDLE;  // depth aspect, for the resolve pass
			VkFormat              format = VK_FORMAT_UNDEFINED;
			std::uint32_t         w = 0, h = 0;
			VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
			bool                  written = false;  // a copy has been recorded (its layout is SHADER_READ_ONLY between copies)
			VkDescriptorSet       set = VK_NULL_HANDLE;
			std::uint64_t         generation = 0;
			VkImage               source = VK_NULL_HANDLE;
			std::uint64_t         recordedAt = 0;
		};
		Copy                                             g_copy;
		std::uint64_t                                    g_copyGen = 0;
		struct Dead
		{
			VkDevice        dev;
			VkImage         image;
			VkDeviceMemory  mem;
			VkImageView     view;
			VkFramebuffer   fb;
			VkDescriptorSet set;
			std::uint64_t   frame;
		};
		std::vector<Dead>                                g_dead;
		std::atomic<bool>                                g_copiedThisFrame{ false };
		bool                                             g_loggedCopy = false;

		// the resolve pass (present thread only)
		struct Resolve
		{
			VkDevice              dev = VK_NULL_HANDLE;
			VkRenderPass          rp = VK_NULL_HANDLE;
			VkSampler             sampler = VK_NULL_HANDLE;
			VkDescriptorSetLayout setLayout[2]{};  // single-sampled, multisampled
			VkPipelineLayout      pipeLayout[2]{};
			VkPipeline            pipe[2]{};
			VkDescriptorPool      pool = VK_NULL_HANDLE;
			bool                  ok = false, failed = false;
			// output: R32_SFLOAT
			VkImage               image = VK_NULL_HANDLE;
			VkDeviceMemory        mem = VK_NULL_HANDLE;
			VkImageView           view = VK_NULL_HANDLE;
			VkFramebuffer         fb = VK_NULL_HANDLE;
			// second output: RGBA32F "nearest depth" for the blur (see depth_resolve_vk.frag)
			VkImage               nearImage = VK_NULL_HANDLE;
			VkDeviceMemory        nearMem = VK_NULL_HANDLE;
			VkImageView           nearView = VK_NULL_HANDLE;
			int                   nearReversed = -1;  // the direction the last resolve picked "nearer" by
			std::uint32_t         w = 0, h = 0;
			bool                  ready = false;  // resolved at least once (Prepare succeeded this frame)
			// host buffers
			VkBuffer              rb = VK_NULL_HANDLE, probe = VK_NULL_HANDLE;
			VkDeviceMemory        rbMem = VK_NULL_HANDLE, probeMem = VK_NULL_HANDLE;
			std::size_t           rbSize = 0;
			bool                  rbCoherent = true;
			float*                probeMap = nullptr;
			bool                  probeOk = false;
			VkImage               resolveSource = VK_NULL_HANDLE, probeSource = VK_NULL_HANDLE;
			std::uint64_t         resolveSourceFrame = 0, probeSourceFrame = 0;
			bool                  rbPending = false;
			std::uint32_t         rbW = 0, rbH = 0;
		} g_r;

		Fns* FnsFor(VkDevice d)
		{
			auto it = g_fns.find(d);
			return it != g_fns.end() && it->second.ok ? &it->second : nullptr;
		}

		// Hooks a driver entry point once; the KHR aliases are often the same function as the core one.
		template <class T>
		void HookFn(void* target, T detour, T* original, const char* name)
		{
			if (!target) return;
			if (auto it = g_hooked.find(target); it != g_hooked.end()) {
				*original = reinterpret_cast<T>(it->second);
				return;
			}
			void* orig = nullptr;
			const auto s = static_cast<MH_STATUS>(hooks::HookShared(target, reinterpret_cast<void*>(detour), &orig));
			if (s != MH_OK) {
				log::Info("vulkan depth: hook {} failed: {}", name, MH_StatusToString(s));
				return;
			}
			*original = reinterpret_cast<T>(orig);
			g_hooked[target] = orig;
		}

		int FindMemory(const Fns& f, std::uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags* got = nullptr)
		{
			VkPhysicalDeviceMemoryProperties mp{};
			f.vkGetPhysicalDeviceMemoryProperties(f.phys, &mp);
			for (std::uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
				if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) {
					if (got) *got = mp.memoryTypes[i].propertyFlags;
					return static_cast<int>(i);
				}
			}
			return -1;
		}

		bool AllocImage(const Fns& f, VkDevice d, VkImage img, VkDeviceMemory* mem)
		{
			VkMemoryRequirements req{};
			f.vkGetImageMemoryRequirements(d, img, &req);
			const int type = FindMemory(f, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
			VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
			ai.allocationSize = req.size;
			ai.memoryTypeIndex = static_cast<std::uint32_t>(type);
			return type >= 0 && f.vkAllocateMemory(d, &ai, nullptr, mem) == VK_SUCCESS && f.vkBindImageMemory(d, img, *mem, 0) == VK_SUCCESS;
		}

		void Bury(VkDevice dev, VkImage image, VkDeviceMemory mem, VkImageView view, VkFramebuffer fb, VkDescriptorSet set)
		{
			g_dead.push_back({ dev, image, mem, view, fb, set, g_frame });
		}

		// Collects expired entries while caller holds g_lock; caller destroys them via DestroyDead() AFTER releasing g_lock
		// so driver/layer callbacks inside vkDestroyFramebuffer/vkDestroyImage/vkDestroyImageView never re-enter under lock.
		std::vector<Dead> TakeDead(bool all)
		{
			std::vector<Dead> out;
			for (auto it = g_dead.begin(); it != g_dead.end();) {
				if (!all && g_frame - it->frame < 8) {
					++it;
					continue;
				}
				out.push_back(*it);
				it = g_dead.erase(it);
			}
			return out;
		}

		void DestroyDead(const std::vector<Dead>& dead)
		{
			for (const auto& d : dead) {
				const Fns* f = nullptr;
				{
					// The set is freed under the lock: every other use of this pool (allocating sets, destroying the pool)
					// happens under it on other threads, and Vulkan wants one thread at a time on a descriptor pool. The
					// lock is recursive, so a layer calling back into our hooks from here is safe.
					std::scoped_lock l(g_lock);
					f = FnsFor(d.dev);
					if (f && d.set && g_r.pool && g_r.dev == d.dev) f->vkFreeDescriptorSets(d.dev, g_r.pool, 1, &d.set);
				}
				if (!f) continue;
				if (d.fb && o_destroyFb) o_destroyFb(d.dev, d.fb, nullptr);
				if (d.view && o_destroyView) o_destroyView(d.dev, d.view, nullptr);
				if (d.image && o_destroyImage) o_destroyImage(d.dev, d.image, nullptr);
				if (d.mem) f->vkFreeMemory(d.dev, d.mem, nullptr);
			}
		}

		// caller holds g_lock: makes photomode's copy image match the candidate
		bool EnsureCopy(const ImgInfo& src)
		{
			if (g_copy.image && g_copy.dev == src.dev && g_copy.format == src.format && g_copy.w == src.w && g_copy.h == src.h && g_copy.samples == src.samples)
				return true;
			if (g_copy.image) Bury(g_copy.dev, g_copy.image, g_copy.mem, g_copy.view, VK_NULL_HANDLE, g_copy.set);
			g_copy = {};
			const Fns* f = FnsFor(src.dev);
			if (!f || !o_createImage || !o_createView) return false;
			VkImageCreateInfo ic{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
			ic.imageType = VK_IMAGE_TYPE_2D;
			ic.format = src.format;
			ic.extent = { src.w, src.h, 1 };
			ic.mipLevels = 1;
			ic.arrayLayers = 1;
			ic.samples = src.samples;
			ic.tiling = VK_IMAGE_TILING_OPTIMAL;
			ic.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
			ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			Copy c;
			c.dev = src.dev;
			if (o_createImage(src.dev, &ic, nullptr, &c.image) != VK_SUCCESS) {
				log::Info("vulkan depth: couldn't create a {}x{} copy (format {}, {} samples)", src.w, src.h, static_cast<int>(src.format), static_cast<int>(src.samples));
				return false;
			}
			if (!AllocImage(*f, src.dev, c.image, &c.mem)) {
				o_destroyImage(src.dev, c.image, nullptr);
				if (c.mem) f->vkFreeMemory(src.dev, c.mem, nullptr);
				return false;
			}
			VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
			vi.image = c.image;
			vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
			vi.format = src.format;
			vi.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
			if (o_createView(src.dev, &vi, nullptr, &c.view) != VK_SUCCESS) {
				o_destroyImage(src.dev, c.image, nullptr);
				f->vkFreeMemory(src.dev, c.mem, nullptr);
				return false;
			}
			c.format = src.format;
			c.w = src.w;
			c.h = src.h;
			c.samples = src.samples;
			c.generation = ++g_copyGen;
			g_copy = c;
			log::Info("vulkan depth: copying {}x{} (format {}, {} samples)", src.w, src.h, static_cast<int>(src.format), static_cast<int>(src.samples));
			return true;
		}

		void ImgBarrier(const Fns& f, VkCommandBuffer c, VkImage img, VkImageAspectFlags aspects, std::uint32_t mip, std::uint32_t layer, VkImageLayout from,
			VkImageLayout to, VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds)
		{
			VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
			b.oldLayout = from;
			b.newLayout = to;
			b.srcAccessMask = sa;
			b.dstAccessMask = da;
			b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = img;
			b.subresourceRange = { aspects, mip, 1, layer, 1 };
			f.vkCmdPipelineBarrier(c, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
		}

		// A pass that used the candidate just ended on this command buffer: copy its depth (in the pass's final layout).
		void CopyAtEnd(VkCommandBuffer cmd, const CmdState& s)
		{
			if (!s.store || !depth::Enabled()) return;
			std::scoped_lock l(g_lock);
			if (s.image != g_cand) return;
			auto it = g_images.find(s.image);
			if (it == g_images.end() || !it->second.transferSrc || s.layout == VK_IMAGE_LAYOUT_UNDEFINED) return;
			// Only after the frame's LAST depth pass. Longshot draws its depth over ~20 passes and records the next frame while
			// this one is still to be shown, so a copy after an early pass of the next frame sometimes ran before the film pass
			// read it: depth with only some ground pieces drawn and the rest "far", which the fog and storm clouds then painted
			// over (the user 2026-11-28: "random parts of the ground are flashing", one frame in ~150 in his live game). After the
			// last pass the copy is always a whole frame (this one or the next). Until a run has been counted: every pass.
			++it->second.runPasses;
			if (it->second.lastRun > 0 && it->second.runPasses < it->second.lastRun) return;
			const ImgInfo& src = it->second;
			const Fns*     f = FnsFor(src.dev);
			if (!f || !EnsureCopy(src)) return;
			const VkImageAspectFlags asp = Aspects(src.format);
			// A depth+stencil image whose pass ends in a depth-only layout keeps its stencil in a separate layout this code does
			// not know: a barrier over both aspects would be wrong (NVIDIA forgives it, AMD may not). Not copied (2026-12-04,
			// AMD safety). Longshot's scene depth is D32_SFLOAT (no stencil) on every GPU, so this should never trigger there.
			if ((asp & VK_IMAGE_ASPECT_STENCIL_BIT) &&
				(s.layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL || s.layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL ||
					s.layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL || s.layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL)) {
				static bool told = false;
				if (!told) told = true, log::Info("vulkan depth: not copied: depth+stencil image in a depth-only layout ({})", static_cast<int>(s.layout));
				return;
			}
			constexpr VkPipelineStageFlags kDepthStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
			ImgBarrier(*f, cmd, s.image, asp, s.mip, s.layer, s.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
				VK_ACCESS_TRANSFER_READ_BIT, kDepthStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
			ImgBarrier(*f, cmd, g_copy.image, asp, 0, 0, g_copy.written ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			VkImageCopy rg{};
			rg.srcSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, s.mip, s.layer, 1 };
			rg.dstSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
			rg.extent = { g_copy.w, g_copy.h, 1 };
			f->vkCmdCopyImage(cmd, s.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_copy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
			ImgBarrier(*f, cmd, g_copy.image, asp, 0, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
				VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
			ImgBarrier(*f, cmd, s.image, asp, s.mip, s.layer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.layout, 0,
				VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
			g_copy.written = true;
			g_copy.source = s.image;
			g_copy.recordedAt = g_frame;
			g_copiedThisFrame = true;
			if (!g_loggedCopy) {
				g_loggedCopy = true;
				log::Info("vulkan depth: copied after the game's pass (final layout {})", static_cast<int>(s.layout));
			}
		}

		// caller holds g_lock
		void BeginWith(VkCommandBuffer cmd, VkImageView view, VkImageLayout layout, bool store, bool clear, float clearDepth, bool fresh)
		{
			auto v = g_views.find(view);
			if (v == g_views.end()) return;
			auto im = g_images.find(v->second.image);
			if (im == g_images.end()) return;
			++im->second.binds;
			if (fresh) {
				auto& m = im->second;
				if (m.runPasses > 0 && m.runPasses != m.lastRun) {
					static int told = 0;
					if (told++ < 6) log::Info("vulkan depth: {}x{} is drawn in {} passes a frame: copied after the last", m.w, m.h, m.runPasses);
				}
				if (m.runPasses > 0) m.lastRun = m.runPasses;
				m.runPasses = 0;
			}
			if (clear) im->second.reversed = clearDepth < 0.5F ? 1 : 0;
			g_cmds[cmd] = { v->second.image, layout, v->second.mip, v->second.layer, store };
		}

		void EndOn(VkCommandBuffer cmd)
		{
			CmdState s;
			{
				std::scoped_lock l(g_lock);
				auto it = g_cmds.find(cmd);
				if (it == g_cmds.end()) return;
				s = it->second;
				g_cmds.erase(it);
			}
			CopyAtEnd(cmd, s);
		}

		void BeginPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo* bi)
		{
			if (!bi || !depth::Enabled()) return;
			std::scoped_lock l(g_lock);
			g_cmds.erase(cmd);
			auto rp = g_passes.find(bi->renderPass);
			if (rp == g_passes.end() || rp->second.depthIndex < 0) return;
			const auto idx = static_cast<std::uint32_t>(rp->second.depthIndex);
			VkImageView view = VK_NULL_HANDLE;
			for (auto* p = static_cast<const VkBaseInStructure*>(bi->pNext); p; p = p->pNext) {  // imageless framebuffer
				if (p->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
					const auto* ab = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(p);
					if (idx < ab->attachmentCount) view = ab->pAttachments[idx];
				}
			}
			if (!view) {
				auto fb = g_fbs.find(bi->framebuffer);
				if (fb == g_fbs.end() || idx >= fb->second.views.size()) return;
				view = fb->second.views[idx];
			}
			const bool  clear = rp->second.clear && bi->pClearValues && idx < bi->clearValueCount;
			const float cd = clear ? bi->pClearValues[idx].depthStencil.depth : 1.0F;
			BeginWith(cmd, view, rp->second.finalLayout, rp->second.store, clear, cd, rp->second.clear);
		}

		// ---- pass list (diagnostic): one frame's render passes in the order they were recorded, with their draw counts
		struct PassRec
		{
			VkCommandBuffer cmd;
			std::uint32_t   w, h, draws;
			int             colors, depth, loadOp;  // -1 = not known (render pass objects)
			DWORD           thread;
			std::string     fmts;  // colour targets: format:image (dynamic rendering only; G-buffer search, lights round 17)
		};
		std::mutex                                  g_dumpLock;
		std::vector<PassRec>                        g_passLog;
		std::unordered_map<VkCommandBuffer, size_t> g_passOpen;
		std::atomic<int>                            g_dump{ 0 };  // 2 = start at the next present, 1 = recording this frame
		PFN_vkCmdDraw                o_draw = nullptr;
		PFN_vkCmdClearAttachments    o_clearAtt = nullptr;
		PFN_vkCmdDrawIndexed         o_drawIndexed = nullptr;
		PFN_vkCmdDrawIndirect        o_drawIndirect = nullptr;
		PFN_vkCmdDrawIndexedIndirect o_drawIndexedIndirect = nullptr;

		// ---- HUD filter -------------------------------------------------------------------------------------------
		// A game that renders its scene small and upscales it draws its HUD afterwards, into the full-size picture: a pass
		// with one colour target, no depth, the picture kept (load), bigger than the scene, and many draws (Hookshot: 69,
		// followed by two small passes of 1-2 draws that finish the frame). While the HUD is hidden those draws are
		// skipped. Whether a pass is the big one is only known at its end, so it is predicted from the repeating pattern
		// of the passes before it (per thread: a command buffer is recorded by one thread).
		std::atomic<float>         g_gridWin[4]{ 0.0F, 0.0F, 1.0F, 1.0F };  // where the probe's 8x8 grid sits (u0 v0 u1 v1)
		std::atomic<bool>          g_hudHide{ false };
		std::atomic<std::uint64_t> g_sceneArea{ 0 };  // pixels of the scene's depth image
		std::atomic<std::uint32_t> g_swapW{ 0 }, g_swapH{ 0 };  // swapchain extent (for native-res UI matching)
		std::atomic<std::uint64_t> g_hudSkipped{ 0 };
		std::atomic<int>           g_hudAny{ 0 };  // candidate passes open now
		std::atomic<DWORD>         g_presentThread{ 0 };
		struct HudThread
		{
			// candidate passes open on this thread (Hookshot records several command buffers in turn on one thread)
			struct Open
			{
				VkCommandBuffer cmd = VK_NULL_HANDLE;
				VkImageView     view = VK_NULL_HANDLE;  // its colour target
				bool            host = false;           // begun on the presenting thread: one of the host's own passes
				std::uint32_t   draws = 0;
				bool            skip = false;
			} open[8];
			Open* Find(VkCommandBuffer c)
			{
				for (auto& o : open)
					if (o.cmd == c) return &o;
				return nullptr;
			}
			std::uint8_t    hist[32]{};            // 1 = a pass with many draws
			int             n = 0;
		};
		// (not thread-local: Hookshot runs the game's threads as fibers that move between host threads, so a pass can begin on
		// one host thread and end on another)
		HudThread  t_hud;
		std::mutex g_hudLock;
		// Colour targets that had a pass with many draws: the UI layer(s). The game draws its HUD into a full-size layer of
		// its own (kept from frame to frame, never cleared) and lays it over the picture afterwards, so skipping the draws
		// alone leaves the last HUD standing: while hidden the layer is cleared to transparent and nothing is drawn into it.
		std::unordered_map<VkImageView, int> g_uiViews;
		PFN_vkCmdClearAttachments           g_clearAttachments = nullptr;
		// test: skip the draws of every pass without depth of exactly this size (vkhud <w> <h> [first draw to skip] [last])
		std::atomic<std::uint32_t> g_dbgW{ 0 }, g_dbgH{ 0 }, g_dbgFrom{ 1 }, g_dbgTo{ 100000 };

		bool HudPredictBig()
		{
			const auto& h = t_hud;
			// the shortest period that explains the recent passes (checked over up to 16 of them, not just one period:
			// "small, small, small" before the big pass must not read as "always small")
			for (int p = 1; p <= 8; ++p) {
				const int span = std::min(h.n - p, 16);
				if (span < 8) break;
				bool same = true;
				for (int i = 0; i < span && same; ++i) same = h.hist[h.n - 1 - i] == h.hist[h.n - 1 - i - p];
				if (same) return h.hist[h.n - p] != 0;
			}
			return false;
		}
		// (g_hudLock held) the candidate pass is over: its size goes into the pattern
		void HudClose(HudThread::Open* o)
		{
			auto& h = t_hud;
			if (h.n == 32) {
				std::memmove(h.hist, h.hist + 8, 24);
				h.n = 24;
			}
			h.hist[h.n++] = o->draws >= 8 ? 1 : 0;
			if (o->draws >= 8 && o->view) {
				if (g_uiViews.size() > 64) g_uiViews.clear();
				if (g_uiViews.emplace(o->view, 1).second) log::Info("vulkan hud filter: UI layer found ({} draws in one pass)", o->draws);
			}
			{  // (diagnostic, a few times: what the candidate passes look like)
				static int seen = 0, said = 0;
				if (++seen % 400 == 0 && said++ < 6) {
					std::string pat;
					for (int i = 0; i < h.n; ++i) pat += h.hist[i] ? 'B' : 's';
					log::Info("vulkan hud filter: candidate passes so far {}, last draws {}, pattern {} (hide {}, this one skipped {})", seen, o->draws, pat, g_hudHide.load() ? 1 : 0,
						o->skip ? 1 : 0);
				}
			}
			o->cmd = VK_NULL_HANDLE;
			--g_hudAny;
		}
		void HudBegin(VkCommandBuffer c, const VkRenderingInfo* ri)
		{
			std::scoped_lock hl(g_hudLock);
			if (auto* o = t_hud.Find(c)) HudClose(o);  // (its end was not seen: some drivers' vkCmdEndRendering2 variants)
			const std::uint64_t scene = g_sceneArea.load(std::memory_order_relaxed);
			if (!ri) return;
			if (ri->pDepthAttachment && ri->pDepthAttachment->imageView) return;
			// the thread that presents draws the host's own last steps (Hookshot: the copy to the screen, its menu and fps
			// counter): skipping those leaves old frames standing. The game's UI comes from its own threads.
			const bool host = GetCurrentThreadId() == g_presentThread.load(std::memory_order_relaxed);
			const bool dbg = g_dbgW.load() && ri->renderArea.extent.width == g_dbgW.load() && ri->renderArea.extent.height == g_dbgH.load();
			if (!dbg) {
				if (!scene || ri->colorAttachmentCount != 1 || !ri->pColorAttachments || ri->pColorAttachments[0].loadOp != VK_ATTACHMENT_LOAD_OP_LOAD) return;
				const std::uint64_t area = static_cast<std::uint64_t>(ri->renderArea.extent.width) * ri->renderArea.extent.height;
				if (area < scene) return;  // smaller than the scene: never the full-size UI layer
				// When the scene is upscaled (e.g. 1536x864 -> 2048x1152, or 3573x2010 -> 3840x2160), area > scene already
				// distinguishes the UI layer. At 100% native scale (area == scene, whether matching the swapchain or a lowered
				// output resolution), require a colour-buffer format (skipping 2-channel passes like R16G16_SFLOAT format 83).
				if (area == scene) {
					VkFormat fmt = VK_FORMAT_UNDEFINED;
					{
						std::scoped_lock sl(g_lock);
						if (auto v = g_colorViews.find(ri->pColorAttachments[0].imageView); v != g_colorViews.end())
							if (auto im = g_colorImgs.find(v->second.image); im != g_colorImgs.end()) fmt = im->second.format;
					}
					const bool uiFmt = fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB ||
						fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB ||
						fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || fmt == VK_FORMAT_R16G16B16A16_SFLOAT ||
						fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
					if (!uiFmt) return;
				}
			}
			auto* o = t_hud.Find(VK_NULL_HANDLE);
			if (!o) {  // (all in use by command buffers that were never seen again: take the first)
				o = &t_hud.open[0];
				HudClose(o);
			}
			o->cmd = c;
			++g_hudAny;
			o->draws = 0;
			o->host = host;
			o->view = ri->colorAttachmentCount && ri->pColorAttachments ? ri->pColorAttachments[0].imageView : VK_NULL_HANDLE;
			o->skip = g_hudHide.load(std::memory_order_relaxed);  // every draw of such a pass is UI (verified in Hookshot: the picture is already there)
			if (false) {  // the layer starts empty (transparent) and stays so
				VkClearAttachment at{};
				at.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
				at.colorAttachment = 0;
				VkClearRect rc{};
				rc.rect = ri->renderArea;
				rc.baseArrayLayer = 0;
				rc.layerCount = std::max<std::uint32_t>(1, ri->layerCount);
				g_clearAttachments(c, 1, &at, 1, &rc);
			}
		}
		void HudEnd(VkCommandBuffer c)
		{
			std::scoped_lock hl(g_hudLock);
			if (auto* o = c ? t_hud.Find(c) : nullptr) HudClose(o);
		}
		// true = this draw is a HUD element: don't draw it. The first draw stays when it is a plain 3 or 4 vertex draw
		// (a full-screen triangle or quad that puts the picture there).
		bool HudSkip(VkCommandBuffer c, bool plain, std::uint32_t vertices)
		{
			if (!g_hudAny.load(std::memory_order_relaxed)) return false;  // (no candidate pass open anywhere: the usual case)
			std::scoped_lock hl(g_hudLock);
			auto* o = c ? t_hud.Find(c) : nullptr;
			if (!o) return false;
			const std::uint32_t k = ++o->draws;
			if (g_dump.load(std::memory_order_relaxed) == 1) {  // (with the pass list: what the candidate passes draw)
				static int said = 0;
				if (said++ < 400) log::Info("  ui draw: cmd {:#x} thread {} draw {} {} count {}", reinterpret_cast<std::uintptr_t>(c), GetCurrentThreadId(), k, plain ? "plain" : "indexed/indirect", vertices);
			}
			if (!o->skip) return false;
			// A pass whose first draw is one full-screen quad or triangle puts the finished picture somewhere (Hookshot: the last
			// pass, a single 6-index quad): that draw stays. Everything else in these passes is UI (Hookshot: 30-index draws).
			// One rule for every thread. It used to depend on whether the pass was begun on the presenting thread (the host's own
			// passes) or not (the game's), but with Hookshot's frame generation off the game's passes are replayed on the thread
			// that presents too: the 6-index quad that puts the picture on its target was skipped and the picture stood still.
			// Kept: any plain 3 or 4 vertex draw (the host's copy of the picture), and a first draw of one indexed quad.
			if ((plain && vertices <= 4) || (k == 1 && !plain && vertices == 6)) return false;
			if (g_dbgW.load() && (k < g_dbgFrom.load() || k > g_dbgTo.load())) return false;
			(void)k;
			g_hudSkipped.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		void NotePass(VkCommandBuffer cmd, VkExtent2D e, int colors, int depth, int loadOp)
		{
			if (g_dump.load(std::memory_order_relaxed) != 1) return;
			std::scoped_lock l(g_dumpLock);
			if (g_passLog.size() >= 400) return;
			g_passOpen[cmd] = g_passLog.size();
			g_passLog.push_back({ cmd, e.width, e.height, 0, colors, depth, loadOp, GetCurrentThreadId() });
		}
		void NoteDraw(VkCommandBuffer cmd)
		{
			if (g_dump.load(std::memory_order_relaxed) != 1) return;
			std::scoped_lock l(g_dumpLock);
			if (auto it = g_passOpen.find(cmd); it != g_passOpen.end()) ++g_passLog[it->second].draws;
		}
		void NoteEnd(VkCommandBuffer cmd)
		{
			if (g_dump.load(std::memory_order_relaxed) != 1) return;
			std::scoped_lock l(g_dumpLock);
			g_passOpen.erase(cmd);
		}
		void NoteRp(VkCommandBuffer cmd, const VkRenderPassBeginInfo* bi)
		{
			if (g_dump.load(std::memory_order_relaxed) != 1 || !bi) return;
			int depth = -1;
			{
				std::scoped_lock l(g_lock);
				if (auto rp = g_passes.find(bi->renderPass); rp != g_passes.end()) depth = rp->second.depthIndex >= 0 ? 1 : 0;
			}
			NotePass(cmd, bi->renderArea.extent, -1, depth, -1);
		}
		VKAPI_ATTR void VKAPI_CALL HkDraw(VkCommandBuffer c, std::uint32_t a, std::uint32_t b, std::uint32_t d, std::uint32_t e)
		{
			NoteDraw(c);
			if (HudSkip(c, true, a)) return;
			o_draw(c, a, b, d, e);
		}
		VKAPI_ATTR void VKAPI_CALL HkDrawIndexed(VkCommandBuffer c, std::uint32_t a, std::uint32_t b, std::uint32_t d, std::int32_t e, std::uint32_t g)
		{
			NoteDraw(c);
			if (HudSkip(c, false, a)) return;
			o_drawIndexed(c, a, b, d, e, g);
		}
		VKAPI_ATTR void VKAPI_CALL HkDrawIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, std::uint32_t n, std::uint32_t st)
		{
			NoteDraw(c);
			if (HudSkip(c, false, 0)) return;
			o_drawIndirect(c, b, o, n, st);
		}
		VKAPI_ATTR void VKAPI_CALL HkDrawIndexedIndirect(VkCommandBuffer c, VkBuffer b, VkDeviceSize o, std::uint32_t n, std::uint32_t st)
		{
			NoteDraw(c);
			if (HudSkip(c, false, 0)) return;
			o_drawIndexedIndirect(c, b, o, n, st);
		}

		// The game clears its depth with vkCmdClearAttachments inside a pass that LOADs (Hookshot's vk_draw.cpp
		// clear_depth_stencil; Longshot the same), so the load op never says where a frame's depth starts. A clear of the
		// whole depth image of the pass open on this command buffer starts a new run (see BeginWith / CopyAtEnd).
		VKAPI_ATTR void VKAPI_CALL HkClearAtt(VkCommandBuffer c, std::uint32_t na, const VkClearAttachment* at, std::uint32_t nr, const VkClearRect* rc)
		{
			bool depth = false;
			for (std::uint32_t i = 0; i < na && at; ++i) depth = depth || (at[i].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
			if (depth && nr && rc) {
				std::scoped_lock l(g_lock);
				if (auto it = g_cmds.find(c); it != g_cmds.end()) {
					if (auto im = g_images.find(it->second.image); im != g_images.end()) {
						auto& m = im->second;
						bool whole = false;
						for (std::uint32_t i = 0; i < nr; ++i)
							whole = whole || (rc[i].rect.offset.x <= 0 && rc[i].rect.offset.y <= 0 && rc[i].rect.extent.width >= m.w && rc[i].rect.extent.height >= m.h);
						if (whole) {
							if (m.runPasses > 0 && m.runPasses != m.lastRun) {
								static int told = 0;
								if (told++ < 6) log::Info("vulkan depth: {}x{} is drawn in {} passes a frame (cleared in a pass): copied after the last", m.w, m.h, m.runPasses);
							}
							if (m.runPasses > 0) m.lastRun = m.runPasses;
							m.runPasses = 0;
						}
					}
				}
			}
			o_clearAtt(c, na, at, nr, rc);
		}

		// ---- hooks ---------------------------------------------------------------------------------------------

		VKAPI_ATTR VkResult VKAPI_CALL HkCreateImage(VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* out)
		{
			if (ci && !IsDepthFormat(ci->format) && ci->imageType == VK_IMAGE_TYPE_2D && (ci->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
				const VkResult r = o_createImage(d, ci, a, out);
				if (r == VK_SUCCESS && out) {
					std::scoped_lock l(g_lock);
					g_colorImgs[*out] = { ci->format, ci->extent.width, ci->extent.height, ci->usage, ci->mipLevels, ci->arrayLayers };
				}
				return r;
			}
			if (!ci || !IsDepthFormat(ci->format) || ci->imageType != VK_IMAGE_TYPE_2D || !(ci->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
				return o_createImage(d, ci, a, out);
			VkImageCreateInfo mine = *ci;
			mine.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;  // so photomode can copy it
			bool     added = !(ci->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
			VkResult r = o_createImage(d, &mine, a, out);
			if (r != VK_SUCCESS && added) {  // never make the game fail
				added = false;
				r = o_createImage(d, ci, a, out);
			}
			if (r == VK_SUCCESS && out) {
				ImgInfo im;
				im.dev = d;
				im.format = ci->format;
				im.w = ci->extent.width;
				im.h = ci->extent.height;
				im.layers = ci->arrayLayers;
				im.samples = ci->samples;
				im.transferSrc = added || (ci->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
				std::scoped_lock l(g_lock);
				im.lastUsed = g_frame;
				g_images[*out] = im;
			}
			return r;
		}

		VKAPI_ATTR void VKAPI_CALL HkDestroyImage(VkDevice d, VkImage img, const VkAllocationCallbacks* a)
		{
			if (img) {
				std::scoped_lock l(g_lock);
				g_colorImgs.erase(img);
				if (g_images.erase(img) && img == g_cand) g_cand = VK_NULL_HANDLE;
			}
			o_destroyImage(d, img, a);
		}

		VKAPI_ATTR VkResult VKAPI_CALL HkCreateView(VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* out)
		{
			const VkResult r = o_createView(d, ci, a, out);
			if (r == VK_SUCCESS && out && ci) {
				std::scoped_lock l(g_lock);
				if (g_images.count(ci->image)) g_views[*out] = { ci->image, ci->subresourceRange.baseMipLevel, ci->subresourceRange.baseArrayLayer };
				else g_views.erase(*out);
				if (g_colorImgs.count(ci->image)) g_colorViews[*out] = { ci->image, ci->subresourceRange.baseMipLevel, ci->subresourceRange.baseArrayLayer };
				else g_colorViews.erase(*out);
			}
			return r;
		}

		VKAPI_ATTR void VKAPI_CALL HkDestroyView(VkDevice d, VkImageView v, const VkAllocationCallbacks* a)
		{
			if (v) {
				std::scoped_lock l(g_lock);
				g_views.erase(v);
				g_colorViews.erase(v);
			}
			o_destroyView(d, v, a);
		}

		VKAPI_ATTR VkResult VKAPI_CALL HkCreateRp(VkDevice d, const VkRenderPassCreateInfo* ci, const VkAllocationCallbacks* a, VkRenderPass* out)
		{
			const VkResult r = o_createRp(d, ci, a, out);
			if (r == VK_SUCCESS && out && ci) {
				PassInfo p;
				for (std::uint32_t s = 0; s < ci->subpassCount && p.depthIndex < 0; ++s) {
					const auto* ds = ci->pSubpasses[s].pDepthStencilAttachment;
					if (ds && ds->attachment != VK_ATTACHMENT_UNUSED && ds->attachment < ci->attachmentCount) {
						const auto& at = ci->pAttachments[ds->attachment];
						if (!IsDepthFormat(at.format)) continue;
						p.depthIndex = static_cast<int>(ds->attachment);
						p.finalLayout = at.finalLayout;
						p.store = at.storeOp == VK_ATTACHMENT_STORE_OP_STORE;
						p.clear = at.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
					}
				}
				std::scoped_lock l(g_lock);
				g_passes[*out] = p;
			}
			return r;
		}

		template <PFN_vkCreateRenderPass2* Orig>
		VKAPI_ATTR VkResult VKAPI_CALL HkCreateRp2(VkDevice d, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* out)
		{
			const VkResult r = (*Orig)(d, ci, a, out);
			if (r == VK_SUCCESS && out && ci) {
				PassInfo p;
				for (std::uint32_t s = 0; s < ci->subpassCount && p.depthIndex < 0; ++s) {
					const auto* ds = ci->pSubpasses[s].pDepthStencilAttachment;
					if (ds && ds->attachment != VK_ATTACHMENT_UNUSED && ds->attachment < ci->attachmentCount) {
						const auto& at = ci->pAttachments[ds->attachment];
						if (!IsDepthFormat(at.format)) continue;
						p.depthIndex = static_cast<int>(ds->attachment);
						p.finalLayout = at.finalLayout;
						p.store = at.storeOp == VK_ATTACHMENT_STORE_OP_STORE;
						p.clear = at.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
					}
				}
				std::scoped_lock l(g_lock);
				g_passes[*out] = p;
			}
			return r;
		}

		VKAPI_ATTR void VKAPI_CALL HkDestroyRp(VkDevice d, VkRenderPass rp, const VkAllocationCallbacks* a)
		{
			if (rp) {
				std::scoped_lock l(g_lock);
				g_passes.erase(rp);
			}
			o_destroyRp(d, rp, a);
		}

		VKAPI_ATTR VkResult VKAPI_CALL HkCreateFb(VkDevice d, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks* a, VkFramebuffer* out)
		{
			const VkResult r = o_createFb(d, ci, a, out);
			if (r == VK_SUCCESS && out && ci) {
				FbInfo fb;
				if (!(ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) && ci->pAttachments) fb.views.assign(ci->pAttachments, ci->pAttachments + ci->attachmentCount);
				std::scoped_lock l(g_lock);
				g_fbs[*out] = std::move(fb);
			}
			return r;
		}

		VKAPI_ATTR void VKAPI_CALL HkDestroyFb(VkDevice d, VkFramebuffer fb, const VkAllocationCallbacks* a)
		{
			if (fb) {
				std::scoped_lock l(g_lock);
				g_fbs.erase(fb);
			}
			o_destroyFb(d, fb, a);
		}

		VKAPI_ATTR void VKAPI_CALL HkBeginRp(VkCommandBuffer c, const VkRenderPassBeginInfo* bi, VkSubpassContents sc)
		{
			o_beginRp(c, bi, sc);
			NoteRp(c, bi);
			BeginPass(c, bi);
		}
		template <PFN_vkCmdBeginRenderPass2* Orig>
		VKAPI_ATTR void VKAPI_CALL HkBeginRp2(VkCommandBuffer c, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* sb)
		{
			(*Orig)(c, bi, sb);
			NoteRp(c, bi);
			BeginPass(c, bi);
		}
		VKAPI_ATTR void VKAPI_CALL HkEndRp(VkCommandBuffer c)
		{
			o_endRp(c);
			NoteEnd(c);
			EndOn(c);
		}
		template <PFN_vkCmdEndRenderPass2* Orig>
		VKAPI_ATTR void VKAPI_CALL HkEndRp2(VkCommandBuffer c, const VkSubpassEndInfo* se)
		{
			(*Orig)(c, se);
			NoteEnd(c);
			EndOn(c);
		}

		void BeginDynamic(VkCommandBuffer c, const VkRenderingInfo* ri)
		{
			if (!ri || !depth::Enabled()) return;
			std::scoped_lock l(g_lock);
			g_cmds.erase(c);
			const auto* da = ri->pDepthAttachment;
			if (!da || !da->imageView) return;
			// a suspended pass is resumed later: nothing may be recorded in between, so only the resuming part copies
			const bool store = da->storeOp == VK_ATTACHMENT_STORE_OP_STORE && !(ri->flags & VK_RENDERING_SUSPENDING_BIT);
			const bool clear = da->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && !(ri->flags & VK_RENDERING_RESUMING_BIT);
			const bool fresh = da->loadOp != VK_ATTACHMENT_LOAD_OP_LOAD && !(ri->flags & VK_RENDERING_RESUMING_BIT);
			BeginWith(c, da->imageView, da->imageLayout, store, clear, da->clearValue.depthStencil.depth, fresh);
		}
		template <PFN_vkCmdBeginRendering* Orig>
		VKAPI_ATTR void VKAPI_CALL HkBeginDr(VkCommandBuffer c, const VkRenderingInfo* ri)
		{
			(*Orig)(c, ri);
			if (ri) NotePass(c, ri->renderArea.extent, static_cast<int>(ri->colorAttachmentCount), ri->pDepthAttachment && ri->pDepthAttachment->imageView ? 1 : 0,
				ri->colorAttachmentCount && ri->pColorAttachments ? static_cast<int>(ri->pColorAttachments[0].loadOp) : -1);
			if (ri && g_dump.load(std::memory_order_relaxed) == 1) {  // (lights round 17: which formats the scene passes write)
				std::string f;
				{
					std::scoped_lock l(g_lock);
					for (std::uint32_t k = 0; k < ri->colorAttachmentCount && ri->pColorAttachments; ++k) {
						const auto v = g_colorViews.find(ri->pColorAttachments[k].imageView);
						const auto im = v != g_colorViews.end() ? g_colorImgs.find(v->second.image) : g_colorImgs.end();
						f += std::format(" {}:{:#x}", im != g_colorImgs.end() ? static_cast<int>(im->second.format) : -1,
							v != g_colorViews.end() ? reinterpret_cast<std::uintptr_t>(v->second.image) & 0xffffff : 0);
					}
				}
				std::scoped_lock dl(g_dumpLock);
				if (auto it = g_passOpen.find(c); it != g_passOpen.end()) g_passLog[it->second].fmts = f;
			}
			HudBegin(c, ri);
			BeginDynamic(c, ri);
		}
		using PFN_EndRendering2 = void(VKAPI_PTR*)(VkCommandBuffer, const void*);  // vkCmdEndRendering2KHR / EXT
		PFN_EndRendering2 o_endDr2Khr = nullptr, o_endDr2Ext = nullptr;
		template <PFN_EndRendering2* Orig>
		VKAPI_ATTR void VKAPI_CALL HkEndDr2(VkCommandBuffer c, const void* info)
		{
			HudEnd(c);
			(*Orig)(c, info);
			NoteEnd(c);
			EndOn(c);
		}
		template <PFN_vkCmdEndRendering* Orig>
		VKAPI_ATTR void VKAPI_CALL HkEndDr(VkCommandBuffer c)
		{
			HudEnd(c);
			(*Orig)(c);
			NoteEnd(c);
			EndOn(c);
		}

		// ---- the resolve pass (present thread) -------------------------------------------------------------------

		VkShaderModule Module(const Fns& f, VkDevice d, const std::uint32_t* code, std::size_t bytes)
		{
			VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
			mi.codeSize = bytes;
			mi.pCode = code;
			VkShaderModule m = VK_NULL_HANDLE;
			f.vkCreateShaderModule(d, &mi, nullptr, &m);
			return m;
		}

		bool InitResolve(const Fns& f, VkDevice d)
		{
			if (g_r.ok && g_r.dev == d) return true;
			if (g_r.failed || !o_createImage || !o_createView || !o_createFb || !o_beginRp || !o_endRp) return false;
			g_r.failed = true;  // until everything below worked
			g_r.dev = d;
			VkAttachmentDescription att{};
			att.format = VK_FORMAT_R32_SFLOAT;
			att.samples = VK_SAMPLE_COUNT_1_BIT;
			att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			att.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			VkAttachmentDescription atts[2] = { att, att };
			atts[1].format = VK_FORMAT_R32G32B32A32_SFLOAT;
			VkAttachmentReference ref[2]{ { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, { 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL } };
			VkSubpassDescription  sub{};
			sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
			sub.colorAttachmentCount = 2;
			sub.pColorAttachments = ref;
			VkSubpassDependency dep[2]{};
			dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;  // last frame's readers (film pass, readbacks) and the game's copy
			dep[0].dstSubpass = 0;
			dep[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
			dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			dep[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
			dep[1].srcSubpass = 0;
			dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
			dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			dep[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
			dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
			dep[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
			VkRenderPassCreateInfo rp{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
			rp.attachmentCount = 2;
			rp.pAttachments = atts;
			rp.subpassCount = 1;
			rp.pSubpasses = &sub;
			rp.dependencyCount = 2;
			rp.pDependencies = dep;
			if (!o_createRp || o_createRp(d, &rp, nullptr, &g_r.rp) != VK_SUCCESS) return false;
			VkSamplerCreateInfo sc{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
			sc.magFilter = sc.minFilter = VK_FILTER_NEAREST;
			sc.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
			sc.addressModeU = sc.addressModeV = sc.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
			if (f.vkCreateSampler(d, &sc, nullptr, &g_r.sampler) != VK_SUCCESS) return false;
			VkDescriptorPoolSize       ps{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32 };
			VkDescriptorPoolCreateInfo dp{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
			dp.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
			dp.maxSets = 32;
			dp.poolSizeCount = 1;
			dp.pPoolSizes = &ps;
			if (f.vkCreateDescriptorPool(d, &dp, nullptr, &g_r.pool) != VK_SUCCESS) return false;
			VkShaderModule vs = Module(f, d, spv::kFilmVertSpv, sizeof(spv::kFilmVertSpv));
			VkShaderModule fs[2] = { Module(f, d, spv::kDepthResolveSpv, sizeof(spv::kDepthResolveSpv)),
				Module(f, d, spv::kDepthResolveMsSpv, sizeof(spv::kDepthResolveMsSpv)) };
			bool ok = vs && fs[0] && fs[1];
			for (int i = 0; i < 2 && ok; ++i) {
				VkDescriptorSetLayoutBinding b{};
				b.binding = 0;
				b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				b.descriptorCount = 1;
				b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
				b.pImmutableSamplers = &g_r.sampler;
				VkDescriptorSetLayoutCreateInfo dl{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
				dl.bindingCount = 1;
				dl.pBindings = &b;
				ok = f.vkCreateDescriptorSetLayout(d, &dl, nullptr, &g_r.setLayout[i]) == VK_SUCCESS;
				VkPushConstantRange        pr{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 };
				VkPipelineLayoutCreateInfo pl{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
				pl.setLayoutCount = 1;
				pl.pSetLayouts = &g_r.setLayout[i];
				pl.pushConstantRangeCount = 1;
				pl.pPushConstantRanges = &pr;
				ok = ok && f.vkCreatePipelineLayout(d, &pl, nullptr, &g_r.pipeLayout[i]) == VK_SUCCESS;
				if (!ok) break;
				VkPipelineShaderStageCreateInfo st[2]{ { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
				st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
				st[0].module = vs;
				st[0].pName = "main";
				st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
				st[1].module = fs[i];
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
				rs.lineWidth = 1.0F;
				VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
				ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
				VkPipelineColorBlendAttachmentState cba[2]{};
				cba[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
				cba[1].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
				VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
				cb.attachmentCount = 2;
				cb.pAttachments = cba;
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
				gp.layout = g_r.pipeLayout[i];
				gp.renderPass = g_r.rp;
				ok = f.vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, &gp, nullptr, &g_r.pipe[i]) == VK_SUCCESS;
			}
			if (vs) f.vkDestroyShaderModule(d, vs, nullptr);
			for (auto m : fs)
				if (m) f.vkDestroyShaderModule(d, m, nullptr);
			if (!ok) {
				log::Info("vulkan depth: the resolve pass couldn't be created");
				return false;
			}
			// the probe: 4 bytes of coherent host memory
			VkBufferCreateInfo bc{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
			bc.size = 4 * 65;  // the focus point + an 8x8 grid
			bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
			if (f.vkCreateBuffer(d, &bc, nullptr, &g_r.probe) == VK_SUCCESS) {
				VkMemoryRequirements req{};
				f.vkGetBufferMemoryRequirements(d, g_r.probe, &req);
				const int            type = FindMemory(f, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
				VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
				ai.allocationSize = req.size;
				ai.memoryTypeIndex = static_cast<std::uint32_t>(type);
				void* m = nullptr;
				if (type >= 0 && f.vkAllocateMemory(d, &ai, nullptr, &g_r.probeMem) == VK_SUCCESS && f.vkBindBufferMemory(d, g_r.probe, g_r.probeMem, 0) == VK_SUCCESS &&
					f.vkMapMemory(d, g_r.probeMem, 0, VK_WHOLE_SIZE, 0, &m) == VK_SUCCESS) {
					g_r.probeMap = static_cast<float*>(m);
					for (int i = 0; i < 65; ++i) g_r.probeMap[i] = -1.0F;
				}
			}
			g_r.ok = true;
			g_r.failed = false;
			log::Info("vulkan depth: resolve pass ready");
			return true;
		}

		bool EnsureOutput(const Fns& f, VkDevice d, std::uint32_t w, std::uint32_t h)
		{
			if (g_r.image && g_r.w == w && g_r.h == h) return true;
			if (g_r.image) {
				std::scoped_lock l(g_lock);
				Bury(d, g_r.image, g_r.mem, g_r.view, g_r.fb, VK_NULL_HANDLE);
				if (g_r.nearImage) Bury(d, g_r.nearImage, g_r.nearMem, g_r.nearView, VK_NULL_HANDLE, VK_NULL_HANDLE);
			}
			g_r.nearImage = VK_NULL_HANDLE;
			g_r.nearMem = VK_NULL_HANDLE;
			g_r.nearView = VK_NULL_HANDLE;
			g_r.nearReversed = -1;
			g_r.image = VK_NULL_HANDLE;
			g_r.mem = VK_NULL_HANDLE;
			g_r.view = VK_NULL_HANDLE;
			g_r.fb = VK_NULL_HANDLE;
			g_r.w = g_r.h = 0;
			VkImageCreateInfo ic{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
			ic.imageType = VK_IMAGE_TYPE_2D;
			ic.format = VK_FORMAT_R32_SFLOAT;
			ic.extent = { w, h, 1 };
			ic.mipLevels = 1;
			ic.arrayLayers = 1;
			ic.samples = VK_SAMPLE_COUNT_1_BIT;
			ic.tiling = VK_IMAGE_TILING_OPTIMAL;
			ic.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
			ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			if (o_createImage(d, &ic, nullptr, &g_r.image) != VK_SUCCESS) return false;
			if (!AllocImage(f, d, g_r.image, &g_r.mem)) return false;
			VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
			vi.image = g_r.image;
			vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
			vi.format = VK_FORMAT_R32_SFLOAT;
			vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			if (o_createView(d, &vi, nullptr, &g_r.view) != VK_SUCCESS) return false;
			ic.format = vi.format = VK_FORMAT_R32G32B32A32_SFLOAT;
			ic.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
			if (o_createImage(d, &ic, nullptr, &g_r.nearImage) != VK_SUCCESS) return false;
			if (!AllocImage(f, d, g_r.nearImage, &g_r.nearMem)) return false;
			vi.image = g_r.nearImage;
			if (o_createView(d, &vi, nullptr, &g_r.nearView) != VK_SUCCESS) return false;
			const VkImageView views[2] = { g_r.view, g_r.nearView };
			VkFramebufferCreateInfo fb{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
			fb.renderPass = g_r.rp;
			fb.attachmentCount = 2;
			fb.pAttachments = views;
			fb.width = w;
			fb.height = h;
			fb.layers = 1;
			if (o_createFb(d, &fb, nullptr, &g_r.fb) != VK_SUCCESS) return false;
			g_r.w = w;
			g_r.h = h;
			return true;
		}

		depth::Status StatusNow()
		{
			std::scoped_lock l(g_lock);
			depth::Status s;
			auto it = g_images.find(g_cand);
			if (!g_cand || it == g_images.end()) return s;
			s.found = true;
			s.width = it->second.w;
			s.height = it->second.h;
			s.format = DXGI_FORMAT_R32_FLOAT;  // what readbacks deliver (the resolved copy)
			s.reversed = it->second.reversed;
			if (s.reversed < 0) {  // (a pool of same-sized depth images: this one's clear hasn't been seen, a twin's has)
				for (const auto& [img, e] : g_images)
					if (e.w == it->second.w && e.h == it->second.h && e.reversed >= 0) {
						s.reversed = e.reversed;
						break;
					}
			}
			{
				static int told = -2;
				if (s.reversed != told) {
					told = s.reversed;
					log::Info("vulkan depth: direction {} (1 = near is 1.0 / reversed, 0 = standard, -1 = not seen yet)", s.reversed);
				}
			}
			s.binds = it->second.lastBinds;
			s.copied = g_copy.written;
			const float a = s.height ? static_cast<float>(s.width) / static_cast<float>(s.height) : 0.0F;
			if (g_bbW && g_bbH && a > 0 && std::abs(a - static_cast<float>(g_bbW) / g_bbH) > a * 0.03F) {  // another shape than the window: fitted and centred (see OnPresent)
				const float bw = static_cast<float>(g_bbW), bh = static_cast<float>(g_bbH);
				s.dispW = std::min(bw, bh * a);
				s.dispH = std::min(bh, bw / a);
				s.dispX = (bw - s.dispW) * 0.5F;
				s.dispY = (bh - s.dispH) * 0.5F;
			}
			return s;
		}

		void LogNow()
		{
			std::scoped_lock l(g_lock);
			std::vector<std::pair<VkImage, const ImgInfo*>> all;
			for (auto& [k, v] : g_images) all.emplace_back(k, &v);
			std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second->lastBinds > b.second->lastBinds; });
			log::Info("vulkan depth candidates ({} depth images, {} views, {} render passes):", all.size(), g_views.size(), g_passes.size());
			for (std::size_t i = 0; i < all.size() && i < 10; ++i) {
				const auto& e = *all[i].second;
				log::Info("  {}{}x{} fmt {} samples {} layers {} binds {} reversed {} copyable {} last used {} frames ago", all[i].first == g_cand ? "* " : "  ", e.w, e.h,
					static_cast<int>(e.format), static_cast<int>(e.samples), e.layers, e.lastBinds, e.reversed, e.transferSrc ? 1 : 0, g_frame - e.lastUsed);
			}
		}
	}

	void OnDevice(VkDevice dev, VkPhysicalDevice phys, PFN_vkGetDeviceProcAddr gdpa)
	{
		if (!dev || !gdpa) return;
		auto fn = [&](const char* n) { return reinterpret_cast<void*>(gdpa(dev, n)); };
		g_clearAttachments = reinterpret_cast<PFN_vkCmdClearAttachments>(fn("vkCmdClearAttachments"));
		Fns  f;
		f.phys = phys;
		bool ok = true;
#define PM_VKD(n) f.n = reinterpret_cast<PFN_##n>(fn(#n)); ok = ok && f.n != nullptr;
		PM_VKD(vkGetImageMemoryRequirements) PM_VKD(vkAllocateMemory) PM_VKD(vkFreeMemory) PM_VKD(vkBindImageMemory) PM_VKD(vkCmdPipelineBarrier)
		PM_VKD(vkCmdCopyImage) PM_VKD(vkCmdCopyImageToBuffer) PM_VKD(vkCreateBuffer) PM_VKD(vkDestroyBuffer) PM_VKD(vkGetBufferMemoryRequirements)
		PM_VKD(vkBindBufferMemory) PM_VKD(vkMapMemory) PM_VKD(vkUnmapMemory) PM_VKD(vkInvalidateMappedMemoryRanges) PM_VKD(vkCreateSampler)
		PM_VKD(vkCreateDescriptorSetLayout) PM_VKD(vkCreatePipelineLayout) PM_VKD(vkCreateDescriptorPool) PM_VKD(vkAllocateDescriptorSets)
		PM_VKD(vkFreeDescriptorSets) PM_VKD(vkUpdateDescriptorSets) PM_VKD(vkCreateShaderModule) PM_VKD(vkDestroyShaderModule)
		PM_VKD(vkCreateGraphicsPipelines) PM_VKD(vkCmdBindPipeline) PM_VKD(vkCmdBindDescriptorSets) PM_VKD(vkCmdPushConstants) PM_VKD(vkCmdSetViewport) PM_VKD(vkCmdSetScissor)
		PM_VKD(vkCmdDraw)
#undef PM_VKD
		HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
		f.vkGetPhysicalDeviceMemoryProperties =
			loader ? reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(reinterpret_cast<void*>(GetProcAddress(loader, "vkGetPhysicalDeviceMemoryProperties"))) : nullptr;
		f.ok = ok && f.vkGetPhysicalDeviceMemoryProperties;
		std::scoped_lock l(g_lock);
		g_fns[dev] = f;
		if (!f.ok) {
			log::Info("vulkan depth: device functions missing; no depth on this device");
			return;
		}
		HookFn(fn("vkCreateImage"), &HkCreateImage, &o_createImage, "vkCreateImage");
		HookFn(fn("vkDestroyImage"), &HkDestroyImage, &o_destroyImage, "vkDestroyImage");
		HookFn(fn("vkCreateImageView"), &HkCreateView, &o_createView, "vkCreateImageView");
		HookFn(fn("vkDestroyImageView"), &HkDestroyView, &o_destroyView, "vkDestroyImageView");
		HookFn(fn("vkCreateRenderPass"), &HkCreateRp, &o_createRp, "vkCreateRenderPass");
		HookFn(fn("vkCreateRenderPass2"), &HkCreateRp2<&o_createRp2>, &o_createRp2, "vkCreateRenderPass2");
		HookFn(fn("vkCreateRenderPass2KHR"), &HkCreateRp2<&o_createRp2Khr>, &o_createRp2Khr, "vkCreateRenderPass2KHR");
		HookFn(fn("vkDestroyRenderPass"), &HkDestroyRp, &o_destroyRp, "vkDestroyRenderPass");
		HookFn(fn("vkCreateFramebuffer"), &HkCreateFb, &o_createFb, "vkCreateFramebuffer");
		HookFn(fn("vkDestroyFramebuffer"), &HkDestroyFb, &o_destroyFb, "vkDestroyFramebuffer");
		HookFn(fn("vkCmdDraw"), &HkDraw, &o_draw, "vkCmdDraw");
		HookFn(fn("vkCmdDrawIndexed"), &HkDrawIndexed, &o_drawIndexed, "vkCmdDrawIndexed");
		HookFn(fn("vkCmdDrawIndirect"), &HkDrawIndirect, &o_drawIndirect, "vkCmdDrawIndirect");
		HookFn(fn("vkCmdDrawIndexedIndirect"), &HkDrawIndexedIndirect, &o_drawIndexedIndirect, "vkCmdDrawIndexedIndirect");
		HookFn(fn("vkCmdClearAttachments"), &HkClearAtt, &o_clearAtt, "vkCmdClearAttachments");
		if (o_clearAtt) g_clearAttachments = o_clearAtt;  // photomode's own clears skip the hook
		HookFn(fn("vkCmdBeginRenderPass"), &HkBeginRp, &o_beginRp, "vkCmdBeginRenderPass");
		HookFn(fn("vkCmdBeginRenderPass2"), &HkBeginRp2<&o_beginRp2>, &o_beginRp2, "vkCmdBeginRenderPass2");
		HookFn(fn("vkCmdBeginRenderPass2KHR"), &HkBeginRp2<&o_beginRp2Khr>, &o_beginRp2Khr, "vkCmdBeginRenderPass2KHR");
		HookFn(fn("vkCmdEndRenderPass"), &HkEndRp, &o_endRp, "vkCmdEndRenderPass");
		HookFn(fn("vkCmdEndRenderPass2"), &HkEndRp2<&o_endRp2>, &o_endRp2, "vkCmdEndRenderPass2");
		HookFn(fn("vkCmdEndRenderPass2KHR"), &HkEndRp2<&o_endRp2Khr>, &o_endRp2Khr, "vkCmdEndRenderPass2KHR");
		HookFn(fn("vkCmdBeginRendering"), &HkBeginDr<&o_beginDr>, &o_beginDr, "vkCmdBeginRendering");
		HookFn(fn("vkCmdBeginRenderingKHR"), &HkBeginDr<&o_beginDrKhr>, &o_beginDrKhr, "vkCmdBeginRenderingKHR");
		HookFn(fn("vkCmdEndRendering"), &HkEndDr<&o_endDr>, &o_endDr, "vkCmdEndRendering");
		HookFn(fn("vkCmdEndRenderingKHR"), &HkEndDr<&o_endDrKhr>, &o_endDrKhr, "vkCmdEndRenderingKHR");
		HookFn(fn("vkCmdEndRendering2KHR"), &HkEndDr2<&o_endDr2Khr>, &o_endDr2Khr, "vkCmdEndRendering2KHR");
		HookFn(fn("vkCmdEndRendering2EXT"), &HkEndDr2<&o_endDr2Ext>, &o_endDr2Ext, "vkCmdEndRendering2EXT");
		depth::SetExternalSource(&StatusNow, &LogNow);
		log::Info("vulkan depth: hooks installed ({} entry points)", g_hooked.size());
	}

	bool HasScene()
	{
		std::scoped_lock l(g_lock);
		return g_cand != VK_NULL_HANDLE;
	}

	void OnPresent(std::uint32_t bbW, std::uint32_t bbH)
	{
		g_presentThread = GetCurrentThreadId();
		g_swapW.store(bbW, std::memory_order_relaxed);
		g_swapH.store(bbH, std::memory_order_relaxed);
		{  // the scene's size, for the HUD filter
			std::scoped_lock sl(g_lock);
			auto it = g_images.find(g_cand);
			g_sceneArea = g_cand && it != g_images.end() ? static_cast<std::uint64_t>(it->second.w) * it->second.h : 0;
		}
		static int dumpLeft = 0;
		if (const int dump = g_dump.load(); dump == 2) g_dump = 1, dumpLeft = 4;  // (four presents: at least one whole game frame)
		else if (dump == 1 && --dumpLeft > 0) {
		} else if (dump == 1) {
			g_dump = 0;
			std::scoped_lock dl(g_dumpLock);
			log::Info("vulkan passes: {} in one frame (back buffer {}x{}); order as recorded: thread, size, colour targets, depth, load op (0 load, 1 clear, 2 don't care), draws",
				g_passLog.size(), bbW, bbH);
			for (std::size_t i = 0; i < g_passLog.size(); ++i) {
				const auto& p = g_passLog[i];
				log::Info("  pass {:3}: thread {:5} cmd {:#x} {}x{} colours {} depth {} load {} draws {} formats{}", i, p.thread, reinterpret_cast<std::uintptr_t>(p.cmd), p.w, p.h, p.colors,
					p.depth, p.loadOp, p.draws, p.fmts);
			}
			g_passLog.clear();
			g_passOpen.clear();
		}
		std::vector<Dead> dead;
		{
			std::scoped_lock l(g_lock);
			++g_frame;
			VkImage       best = VK_NULL_HANDLE;
			std::uint32_t bestBinds = 0, bestW = 0;
			const double  bbAspect = bbH ? static_cast<double>(bbW) / bbH : 0.0;
		// The widest depth image in recent use is the scene's; much smaller ones (640x360 beside 1280x720 in Hookshot) are
		// side passes and are never picked, also not for the moment after a resize when the scene's image is new.
		// Normally the scene's depth has the window's shape. A game that keeps its own shape inside a differently shaped
		// window (Longshot maximized: a 16:9 scene with black bars in a 1920x1009 window) has none that does; then the
		// busiest picture-shaped one is used and placed fitted and centred (see StatusNow).
		const auto matches = [&](const ImgInfo& e) { return !bbW || std::abs(static_cast<double>(e.w) / e.h - bbAspect) <= bbAspect * 0.03; };
		const auto pictureLike = [&](const ImgInfo& e) {
			const double a = static_cast<double>(e.w) / e.h;
			return a >= 1.2 && a <= 2.6 && (!bbW || (e.w >= bbW * 0.12 && e.w <= bbW * 4));
		};
		bool strict = false, anyBinds = false;
		for (auto& [img, e] : g_images) {
			if (e.binds) anyBinds = true;
			if (e.binds && e.h && e.transferSrc && matches(e) && (!bbW || e.w >= bbW * 0.12)) strict = true;  // (0.12: a hotsampled window is far wider than the scene)
		}
		static bool wasStrict = true;
		{
			// A present with no game frame in it (Longshot's frame pacing) has no depth passes at all, and flipped this for one
			// present at a time (the user's log 2026-11-26: "no depth image has the window's shape" and back 40 ms later, while he
			// saw the background blur flash). It changes only after 30 presents in a row that say otherwise.
			static int against = 0;
			if (!anyBinds) strict = wasStrict;
			if (strict != wasStrict && ++against < 30) strict = wasStrict;
			else if (strict == wasStrict) against = 0;
			if (strict != wasStrict) against = 0;
		}
		const auto accept = [&](const ImgInfo& e) { return strict ? matches(e) : pictureLike(e); };
		static std::uint32_t sceneW = 0;
		static std::uint64_t sceneAt = 0;
		static int           shrinkRun = 0;
		{
			std::uint32_t w = 0;
			for (auto& [img, e] : g_images)
				if (e.binds && e.h && e.transferSrc && accept(e)) w = std::max(w, e.w);
			const bool resized = bbW != g_bbW || bbH != g_bbH;
			if (w && (w >= sceneW || resized || strict != wasStrict || g_frame - sceneAt > 600)) {
				sceneW = w, sceneAt = g_frame, shrinkRun = 0;
			} else if (w && w < sceneW) {
				if (++shrinkRun >= 30) sceneW = w, sceneAt = g_frame, shrinkRun = 0;  // adapt within ~0.5 s if game lowers internal resolution
			}
			// (w == 0 = a present with no game frame, as every other one with frame generation: neither counted nor a reset,
			// or the run never reached 30)
		}
		if (strict != wasStrict) log::Info("vulkan depth: {}", strict ? "a depth image has the window's shape again" : "no depth image has the window's shape: using the busiest picture-shaped one, centred in the window");
		wasStrict = strict;
		for (auto& [img, e] : g_images) {
			const std::uint32_t b = e.binds;
			e.binds = 0;
			e.lastBinds = b;
			if (b) e.lastUsed = g_frame;
			if (!b || e.h == 0 || !e.transferSrc) continue;
			if (e.w * 10 < sceneW * 6) continue;  // a small side image (see sceneW)
			if (bbW && e.w < bbW * 0.12) continue;
			if (!accept(e)) continue;
			if (b > bestBinds || (b == bestBinds && e.w > bestW)) {
				best = img;
				bestBinds = b;
				bestW = e.w;
			}
		}
		g_bbW = bbW, g_bbH = bbH;
		// keep the pick while it is still in real use: two same-sized depth images (this frame's / last frame's) must not
		// swap places every frame (the picture and the lights flickered, and the log grew by megabytes)
		if (best && g_cand && best != g_cand) {
			if (auto it = g_images.find(g_cand); it != g_images.end() && it->second.lastBinds * 2 >= bestBinds && it->second.lastBinds > 0) best = g_cand;
		}
		// ... and a present without a game frame in it (frame generation, a slow or frozen game: the scene's depth image
		// has no passes that frame) must not hand the pick to a small side image for one frame: every switch rebuilds the
		// depth copy, and doing that every few seconds took Hookshot down. Another image has to win 30 presents in a row
		// while the current one was still used within the last 30.
		{
			static VkImage challenger = VK_NULL_HANDLE;
			static int     streak = 0;
			if (best && g_cand && best != g_cand) {
				streak = best == challenger ? streak + 1 : 1;
				challenger = best;
				if (auto it = g_images.find(g_cand); it != g_images.end() && g_frame - it->second.lastUsed < 30 && streak < 30) best = g_cand;
			} else streak = 0;
		}
		if (best) {
			g_missing = 0;
			if (best != g_cand) {
				const auto& e = g_images[best];
				static std::uint32_t lw = 0, lh = 0;
				if (e.w != lw || e.h != lh)  // (a pool of same-sized images: once per size)
					log::Info("vulkan depth: using {}x{} format {} ({} samples, {} passes/frame)", e.w, e.h, static_cast<int>(e.format), static_cast<int>(e.samples), bestBinds);
				lw = e.w, lh = e.h;
				g_cand = best;
			}
		} else if (g_cand && ++g_missing > 60) {
			log::Info("vulkan depth: no depth image in use for a second; waiting for one");
			g_cand = VK_NULL_HANDLE;
		}
		g_copiedThisFrame = false;
		dead = TakeDead(false);
		}
		DestroyDead(dead);
	}

	VkImageView NearView(VkImageView depthView, bool reversed)
	{
		return depthView && depthView == g_r.view && g_r.nearView && g_r.nearReversed == (reversed ? 1 : 0) ? g_r.nearView : VK_NULL_HANDLE;
	}

	VkImage ResolvedImage(VkImageView depthView)
	{
		return depthView && g_r.ready && depthView == g_r.view ? g_r.image : VK_NULL_HANDLE;
	}

	bool Prepare(VkDevice dev, VkCommandBuffer cmd, VkImageView* view, std::uint32_t* w, std::uint32_t* h, bool reversed)
	{
		g_r.ready = false;
		// No fresh copy this present (the pick moved to the other of two alternating depth images, or a present with no game
		// frame in it): the last resolved depth is used for up to 20 presents instead of none. Without it the film pass ran
		// with no depth for that present and the background blur switched off and on (the user 2026-11-26: "background blur
		// flashing on and off" while zooming). Probe and readback still need a fresh resolve (ready stays false).
		static std::uint64_t goodFrame = 0;
		static std::uint32_t goodW = 0, goodH = 0;
		static VkDevice      goodDev = VK_NULL_HANDLE;
		const auto reuse = [&]() -> bool {
			if (!goodW || !g_r.view || goodDev != dev || g_frame - goodFrame > 20) return false;
			if (view) *view = g_r.view;
			if (w) *w = goodW;
			if (h) *h = goodH;
			return true;
		};
		Copy c;
		{
			std::scoped_lock l(g_lock);
			if (!g_cand || !g_copy.image || !g_copy.written || g_copy.source != g_cand || g_copy.dev != dev) return reuse();
			c = g_copy;
			// a descriptor set per copy image, written once (never updated while a frame in flight may use it)
		}
		const Fns* f = nullptr;
		{
			std::scoped_lock l(g_lock);
			f = FnsFor(dev);
		}
		if (!f || !InitResolve(*f, dev) || !EnsureOutput(*f, dev, c.w, c.h)) return false;
		const int variant = c.samples != VK_SAMPLE_COUNT_1_BIT ? 1 : 0;
		VkDescriptorSet set = VK_NULL_HANDLE;
		{
			std::scoped_lock l(g_lock);
			if (g_copy.generation == c.generation && !g_copy.set) {
				VkDescriptorSetAllocateInfo da{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
				da.descriptorPool = g_r.pool;
				da.descriptorSetCount = 1;
				da.pSetLayouts = &g_r.setLayout[variant];
				if (f->vkAllocateDescriptorSets(dev, &da, &g_copy.set) == VK_SUCCESS) {
					VkDescriptorImageInfo ii{ g_r.sampler, g_copy.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
					VkWriteDescriptorSet  wr{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
					wr.dstSet = g_copy.set;
					wr.dstBinding = 0;
					wr.descriptorCount = 1;
					wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
					wr.pImageInfo = &ii;
					f->vkUpdateDescriptorSets(dev, 1, &wr, 0, nullptr);
				} else {
					g_copy.set = VK_NULL_HANDLE;
				}
			}
			set = g_copy.generation == c.generation ? g_copy.set : VK_NULL_HANDLE;
		}
		if (!set) return reuse();
		VkRenderPassBeginInfo rb{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
		rb.renderPass = g_r.rp;
		rb.framebuffer = g_r.fb;
		rb.renderArea.extent = { c.w, c.h };
		o_beginRp(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
		f->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_r.pipe[variant]);
		VkViewport vp{ 0, 0, static_cast<float>(c.w), static_cast<float>(c.h), 0, 1 };
		VkRect2D   sc{ { 0, 0 }, { c.w, c.h } };
		f->vkCmdSetViewport(cmd, 0, 1, &vp);
		f->vkCmdSetScissor(cmd, 0, 1, &sc);
		f->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_r.pipeLayout[variant], 0, 1, &set, 0, nullptr);
		const int rev = reversed ? 1 : 0;
		f->vkCmdPushConstants(cmd, g_r.pipeLayout[variant], VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &rev);
		f->vkCmdDraw(cmd, 3, 1, 0, 0);
		o_endRp(cmd);
		g_r.nearReversed = rev;
		g_r.ready = true;
		goodFrame = g_frame, goodW = c.w, goodH = c.h, goodDev = dev;
		g_r.resolveSource = c.source;
		g_r.resolveSourceFrame = c.recordedAt;
		if (view) *view = g_r.view;
		if (w) *w = c.w;
		if (h) *h = c.h;
		return true;
	}

	void SetGridWindow(float u0, float v0, float u1, float v1)
	{
		g_gridWin[0] = u0, g_gridWin[1] = v0, g_gridWin[2] = u1, g_gridWin[3] = v1;
	}

	void RecordProbe(VkCommandBuffer cmd, float u, float v)
	{
		if (!g_r.ready || !g_r.probeMap) return;
		const Fns* f = nullptr;
		{
			std::scoped_lock l(g_lock);
			f = FnsFor(g_r.dev);
		}
		if (!f) return;
		const auto x = static_cast<std::int32_t>(std::clamp(u, 0.0F, 0.9999F) * g_r.w), y = static_cast<std::int32_t>(std::clamp(v, 0.0F, 0.9999F) * g_r.h);
		ImgBarrier(*f, cmd, g_r.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT);
		VkBufferImageCopy rg[65]{};
		for (int i = 0; i < 65; ++i) {
			rg[i].bufferOffset = static_cast<VkDeviceSize>(i) * 4;
			rg[i].imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			rg[i].imageExtent = { 1, 1, 1 };
			if (i == 0) rg[i].imageOffset = { x, y, 0 };
			else {  // the grid: the middle of each of 8x8 cells of the grid window (the whole picture unless SetGridWindow)
				const float u0 = g_gridWin[0].load(std::memory_order_relaxed), v0 = g_gridWin[1].load(std::memory_order_relaxed);
				const float u1 = g_gridWin[2].load(std::memory_order_relaxed), v1 = g_gridWin[3].load(std::memory_order_relaxed);
				const float gu = std::clamp(u0 + (u1 - u0) * ((((i - 1) % 8) + 0.5F) / 8.0F), 0.0F, 0.9999F);
				const float gv = std::clamp(v0 + (v1 - v0) * ((((i - 1) / 8) + 0.5F) / 8.0F), 0.0F, 0.9999F);
				rg[i].imageOffset = { static_cast<std::int32_t>(gu * g_r.w), static_cast<std::int32_t>(gv * g_r.h), 0 };
			}
		}
		f->vkCmdCopyImageToBuffer(cmd, g_r.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_r.probe, 65, rg);
		ImgBarrier(*f, cmd, g_r.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
			VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		g_r.probeOk = true;
		g_r.probeSource = g_r.resolveSource;
		g_r.probeSourceFrame = g_r.resolveSourceFrame;
	}

	bool ColorView(VkImageView view, ColorViewInfo& out)
	{
		std::scoped_lock lock(g_lock);
		const auto v = g_colorViews.find(view);
		if (v == g_colorViews.end()) return false;
		const auto i = g_colorImgs.find(v->second.image);
		if (i == g_colorImgs.end()) return false;
		out = { v->second.image, i->second.format, i->second.w, i->second.h, v->second.mip, v->second.layer, i->second.mips, i->second.layers, i->second.usage };
		return true;
	}

	bool ProbeValue(float& raw)
	{
		std::scoped_lock lock(g_lock);
		if (!g_r.probeOk || !g_r.probeMap || !g_cand || g_r.probeSource != g_cand ||
			g_frame - g_r.probeSourceFrame > 5) return false;
		const float d = g_r.probeMap[0];  // (coherent memory: the latest finished probe)
		if (!std::isfinite(d) || d < 0.0F || d > 1.0F) return false;
		raw = d;
		return true;
	}

	void DumpPasses() { g_dump = 2; }
	void HudDebug(std::uint32_t w, std::uint32_t h, std::uint32_t from, std::uint32_t to)
	{
		g_dbgW = w, g_dbgH = h, g_dbgFrom = from ? from : 1, g_dbgTo = to ? to : 100000;
		log::Info("vulkan hud filter: test: skipping draws {}..{} of {}x{} passes without depth", g_dbgFrom.load(), g_dbgTo.load(), w, h);
	}

	void SetHudHidden(bool hidden)
	{
		if (g_hudHide.exchange(hidden) == hidden) return;
		if (hidden) log::Info("vulkan hud filter: hiding the HUD (the draws of the full-size UI pass are skipped)");
		else log::Info("vulkan hud filter: HUD shown again ({} draws skipped so far)", g_hudSkipped.load());
	}

	int ProbeGrid(float* out, int max)
	{
		if (!g_r.probeOk || !g_r.probeMap || !out) return 0;
		const int n = std::min(max, 64);
		for (int i = 0; i < n; ++i) out[i] = g_r.probeMap[1 + i];
		return n;
	}

	bool RecordReadback(VkCommandBuffer cmd)
	{
		g_r.rbPending = false;
		if (!g_r.ready) return false;
		const Fns* f = nullptr;
		{
			std::scoped_lock l(g_lock);
			f = FnsFor(g_r.dev);
		}
		if (!f) return false;
		const std::size_t bytes = static_cast<std::size_t>(g_r.w) * g_r.h * 4;
		if (!g_r.rb || g_r.rbSize < bytes) {
			if (g_r.rb) f->vkDestroyBuffer(g_r.dev, g_r.rb, nullptr);
			if (g_r.rbMem) f->vkFreeMemory(g_r.dev, g_r.rbMem, nullptr);
			g_r.rb = VK_NULL_HANDLE;
			g_r.rbMem = VK_NULL_HANDLE;
			g_r.rbSize = 0;
			VkBufferCreateInfo bc{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
			bc.size = bytes;
			bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
			if (f->vkCreateBuffer(g_r.dev, &bc, nullptr, &g_r.rb) != VK_SUCCESS) return false;
			VkMemoryRequirements req{};
			f->vkGetBufferMemoryRequirements(g_r.dev, g_r.rb, &req);
			VkMemoryPropertyFlags got = 0;
			int type = FindMemory(*f, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &got);
			if (type < 0) type = FindMemory(*f, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &got);
			VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
			ai.allocationSize = req.size;
			ai.memoryTypeIndex = static_cast<std::uint32_t>(type);
			if (type < 0 || f->vkAllocateMemory(g_r.dev, &ai, nullptr, &g_r.rbMem) != VK_SUCCESS || f->vkBindBufferMemory(g_r.dev, g_r.rb, g_r.rbMem, 0) != VK_SUCCESS) {
				f->vkDestroyBuffer(g_r.dev, g_r.rb, nullptr);
				g_r.rb = VK_NULL_HANDLE;
				return false;
			}
			g_r.rbCoherent = (got & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
			g_r.rbSize = bytes;
		}
		ImgBarrier(*f, cmd, g_r.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT);
		VkBufferImageCopy rg{};
		rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		rg.imageExtent = { g_r.w, g_r.h, 1 };
		f->vkCmdCopyImageToBuffer(cmd, g_r.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_r.rb, 1, &rg);
		ImgBarrier(*f, cmd, g_r.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
			VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		VkBufferMemoryBarrier hb{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
		hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
		hb.srcQueueFamilyIndex = hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		hb.buffer = g_r.rb;
		hb.size = VK_WHOLE_SIZE;
		f->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb, 0, nullptr);
		g_r.rbPending = true;
		g_r.rbW = g_r.w;
		g_r.rbH = g_r.h;
		return true;
	}

	void FinishReadback(const DepthCaptureFn& fn)
	{
		if (!g_r.rbPending) return;
		g_r.rbPending = false;
		const Fns* f = nullptr;
		{
			std::scoped_lock l(g_lock);
			f = FnsFor(g_r.dev);
		}
		void* m = nullptr;
		if (!f || f->vkMapMemory(g_r.dev, g_r.rbMem, 0, VK_WHOLE_SIZE, 0, &m) != VK_SUCCESS) return;
		if (!g_r.rbCoherent) {
			VkMappedMemoryRange r{ VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
			r.memory = g_r.rbMem;
			r.size = VK_WHOLE_SIZE;
			f->vkInvalidateMappedMemoryRanges(g_r.dev, 1, &r);
		}
		fn(static_cast<const std::uint8_t*>(m), g_r.rbW * 4, g_r.rbW, g_r.rbH, DXGI_FORMAT_R32_FLOAT);
		f->vkUnmapMemory(g_r.dev, g_r.rbMem);
	}
}
