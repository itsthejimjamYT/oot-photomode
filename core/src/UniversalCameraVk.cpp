#include "Hooks.h"
// Universal camera for Vulkan: see UniversalCameraVk.h.
#include "UniversalCameraVk.h"

#include "Log.h"
#include "SpirvPatch.h"
#include "UniversalCamera.h"

#include <vulkan/vulkan.h>

#include <MinHook.h>
#include <Windows.h>
#include <Psapi.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace pm::ucamvk
{
	namespace
	{
		struct PushInfo
		{
			std::uint32_t      offset = 0;
			VkShaderStageFlags stages = 0;
			VkPipelineLayout   pushLayout = VK_NULL_HANDLE;  // ours: same push ranges, no sets (outlives the game's layout)
		};
		struct ImageInfo
		{
			std::uint32_t w = 0, h = 0, layers = 1;
		};
		struct PassInfo
		{
			std::uint32_t depthAtt = VK_ATTACHMENT_UNUSED;
			bool          clears = false;
		};
		struct Cb
		{
			bool     scene = false, hasBound = false, vpNegative = false, vpSeen = false;
			VkImage  depth = VK_NULL_HANDLE;
			PushInfo bound;
		};

		// device
		VkDevice                  g_device = VK_NULL_HANDLE;
		VkPhysicalDevice          g_phys = VK_NULL_HANDLE;
		PFN_vkGetDeviceProcAddr   g_gdpa = nullptr;
		std::uint32_t             g_maxPush = 128;
		std::atomic<bool>         g_hooked{ false }, g_failed{ false };
		std::mutex                g_installLock;
		std::uintptr_t            g_selfLo = 0, g_selfHi = 0;
		std::filesystem::path     g_dir;
		bool                      g_dump = false;

		// originals
		PFN_vkCreateShaderModule      oCreateShaderModule = nullptr;
		PFN_vkDestroyShaderModule     oDestroyShaderModule = nullptr;
		PFN_vkCreatePipelineLayout    oCreatePipelineLayout = nullptr;
		PFN_vkCreateGraphicsPipelines oCreateGraphicsPipelines = nullptr;
		PFN_vkDestroyPipeline         oDestroyPipeline = nullptr;
		PFN_vkCmdBindPipeline         oCmdBindPipeline = nullptr;
		PFN_vkBeginCommandBuffer      oBeginCommandBuffer = nullptr;
		PFN_vkCmdBeginRenderPass      oCmdBeginRenderPass = nullptr;
		PFN_vkCmdBeginRenderPass2     oCmdBeginRenderPass2 = nullptr, oCmdBeginRenderPass2KHR = nullptr;
		PFN_vkCmdEndRenderPass        oCmdEndRenderPass = nullptr;
		PFN_vkCmdEndRenderPass2       oCmdEndRenderPass2 = nullptr, oCmdEndRenderPass2KHR = nullptr;
		PFN_vkCmdBeginRendering       oCmdBeginRendering = nullptr, oCmdBeginRenderingKHR = nullptr;
		PFN_vkCmdEndRendering         oCmdEndRendering = nullptr, oCmdEndRenderingKHR = nullptr;
		PFN_vkCmdSetViewport          oCmdSetViewport = nullptr;
		PFN_vkCreateImage             oCreateImage = nullptr;
		PFN_vkCreateImageView         oCreateImageView = nullptr;
		PFN_vkCreateFramebuffer       oCreateFramebuffer = nullptr;
		PFN_vkCreateRenderPass        oCreateRenderPass = nullptr;
		PFN_vkCreateRenderPass2       oCreateRenderPass2 = nullptr, oCreateRenderPass2KHR = nullptr;
		PFN_vkCmdPushConstants        pCmdPushConstants = nullptr;  // called, not hooked
		std::map<void*, void*>        g_targets;  // hooked function -> its original (aliases share one hook)

		// state (g_lock)
		std::mutex                                                   g_lock;
		std::unordered_map<VkShaderModule, std::vector<std::uint32_t>> g_modules;  // vertex modules only
		std::unordered_map<VkPipelineLayout, PushInfo>               g_layouts;
		std::unordered_map<VkPipeline, PushInfo>                     g_pipelines;
		std::map<std::vector<std::uint32_t>, VkPipelineLayout>       g_pushLayouts;  // ranges -> our clone
		std::unordered_map<VkImage, ImageInfo>                       g_images;       // depth images only
		std::unordered_map<VkImageView, VkImage>                     g_views;        // views of those
		std::unordered_map<VkFramebuffer, std::vector<VkImageView>>  g_framebuffers;
		std::unordered_map<VkRenderPass, PassInfo>                   g_passes;
		std::unordered_map<VkCommandBuffer, Cb>                      g_cbs;
		std::unordered_map<VkImage, int>                             g_bindsPer;  // this frame, aspect-matching depth only
		std::map<std::string, int>                                   g_reasons;

		// per frame
		std::mutex        g_rowLock;
		float             g_rows[spirv::kRows][4]{};
		bool              g_rowsLive = false;
		std::atomic<VkImage> g_scene{ VK_NULL_HANDLE };
		ImageInfo         g_sceneInfo;
		std::atomic<int>  g_reversed{ -1 }, g_yMode{ -1 };  // yMode -1 auto, 0 y up, 1 y down
		std::atomic<int>  g_negViewport{ -1 };              // scene passes' viewport: 1 negative height (y flipped to up), 0 positive
		std::atomic<std::uint32_t> g_swW{ 0 }, g_swH{ 0 };

		// stats
		std::atomic<int> g_patched{ 0 }, g_refused{ 0 }, g_layoutsAdded{ 0 }, g_layoutsNoRoom{ 0 }, g_pipesPatched{ 0 }, g_retries{ 0 }, g_inlineSkipped{ 0 };
		std::atomic<int> g_pushes{ 0 }, g_movePushes{ 0 }, g_lastPushes{ 0 }, g_lastMovePushes{ 0 }, g_dumped{ 0 };

		bool InSelf(const void* ra)
		{
			const auto a = reinterpret_cast<std::uintptr_t>(ra);
			return a >= g_selfLo && a < g_selfHi;
		}

		void Reason(const std::string& why)
		{
			g_refused.fetch_add(1, std::memory_order_relaxed);
			std::scoped_lock l(g_lock);
			if (g_reasons[why]++ == 0 && g_reasons.size() < 30) log::Info("ucam vulkan: vertex stage not patched: {}", why);
		}

		bool YDown()
		{
			const int m = g_yMode.load();
			if (m >= 0) return m == 1;
			return g_negViewport.load() != 1;  // native Vulkan is y down; a negative viewport (wgpu) means the shader writes y up
		}

		bool AspectOk(const ImageInfo& i)
		{
			const std::uint32_t w = g_swW, h = g_swH;
			if (!w || !h || !i.h || i.layers != 1) return false;
			const double a = static_cast<double>(w) / h;
			return i.w >= w * 0.3 && std::abs(static_cast<double>(i.w) / i.h - a) < a * 0.03;
		}

		// the scene decision for a pass drawing into depth image d (g_lock held)
		bool IsScene(VkImage d)
		{
			if (!d) return false;
			auto it = g_images.find(d);
			if (it == g_images.end() || !AspectOk(it->second)) return false;
			const VkImage s = g_scene.load();
			if (!s || s == d) return true;
			// a twin of the pick (same size: games ping-pong two scene depth images, this frame's and last frame's) is the scene too
			const auto st = g_images.find(s);
			return st != g_images.end() && st->second.w == it->second.w && st->second.h == it->second.h;
		}

		void Push(VkCommandBuffer cb, const PushInfo& pi, bool move)
		{
			float rows[spirv::kRows][4]{};
			if (move) {
				std::scoped_lock l(g_rowLock);
				if (g_rowsLive) std::memcpy(rows, g_rows, sizeof(rows));
				else move = false;
			}
			pCmdPushConstants(cb, pi.pushLayout, pi.stages, pi.offset, spirv::kPushBytes, rows);
			g_pushes.fetch_add(1, std::memory_order_relaxed);
			if (move) g_movePushes.fetch_add(1, std::memory_order_relaxed);
		}

		// a pass begins drawing into depth image d (VK_NULL_HANDLE = none): decide, count, re-push for a bound pipeline
		void BeginPass(VkCommandBuffer cb, VkImage d, bool clears, float clearDepth)
		{
			PushInfo pi;
			bool     push = false, scene = false;
			{
				std::scoped_lock l(g_lock);
				Cb& s = g_cbs[cb];
				s.depth = d;
				s.scene = scene = IsScene(d);
				if (scene) {
					if (clears) g_reversed = clearDepth == 0.0F ? 1 : clearDepth == 1.0F ? 0 : g_reversed.load();
					if (s.vpSeen) g_negViewport = s.vpNegative ? 1 : 0;
				}
				if (s.hasBound) {
					pi = s.bound;
					push = true;
				}
			}
			if (push) Push(cb, pi, scene && ucam::MovingNow());
		}
		void EndPass(VkCommandBuffer cb)
		{
			std::scoped_lock l(g_lock);
			auto it = g_cbs.find(cb);
			if (it != g_cbs.end()) {
				it->second.scene = false;
				it->second.depth = VK_NULL_HANDLE;
			}
		}

		const void* FindNext(const void* chain, VkStructureType t)
		{
			for (auto* p = static_cast<const VkBaseInStructure*>(chain); p; p = p->pNext)
				if (p->sType == t) return p;
			return nullptr;
		}

		// ---- hooks ---------------------------------------------------------------------------------------------------
		VKAPI_ATTR VkResult VKAPI_CALL HkCreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks* a, VkShaderModule* out)
		{
			const VkResult r = oCreateShaderModule(d, ci, a, out);
			if (r == VK_SUCCESS && out && ci && ci->pCode && ci->codeSize >= 20 && !InSelf(_ReturnAddress())) {
				if (spirv::HasVertexEntry(ci->pCode, ci->codeSize / 4)) {
					std::vector<std::uint32_t> code(ci->pCode, ci->pCode + ci->codeSize / 4);
					std::scoped_lock l(g_lock);
					g_modules[*out] = std::move(code);
				} else {
					std::scoped_lock l(g_lock);
					g_modules.erase(*out);
				}
			}
			return r;
		}
		VKAPI_ATTR void VKAPI_CALL HkDestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks* a)
		{
			if (m) {
				std::scoped_lock l(g_lock);
				g_modules.erase(m);
			}
			oDestroyShaderModule(d, m, a);
		}

		VKAPI_ATTR VkResult VKAPI_CALL HkCreatePipelineLayout(VkDevice d, const VkPipelineLayoutCreateInfo* ci, const VkAllocationCallbacks* a, VkPipelineLayout* out)
		{
			if (!ci || InSelf(_ReturnAddress())) return oCreatePipelineLayout(d, ci, a, out);
			std::vector<VkPushConstantRange> ranges(ci->pPushConstantRanges, ci->pPushConstantRanges + ci->pushConstantRangeCount);
			std::uint32_t end = 0;
			for (const auto& r : ranges) end = std::max(end, r.offset + r.size);
			const std::uint32_t off = (end + 15) & ~15u;
			if (off + spirv::kPushBytes > g_maxPush) {
				if (g_layoutsNoRoom++ == 0) log::Info("ucam vulkan: a pipeline layout has no room for 96 push constant bytes ({} used of {})", end, g_maxPush);
				{
					std::scoped_lock l(g_lock);
					if (out) g_layouts.erase(*out);
				}
				return oCreatePipelineLayout(d, ci, a, out);
			}
			PushInfo pi;
			pi.offset = off;
			bool extended = false;
			for (auto& r : ranges)
				if (r.stageFlags & VK_SHADER_STAGE_VERTEX_BIT) {  // one range per stage: grow the game's vertex range over our rows
					r.size = off + spirv::kPushBytes - r.offset;
					pi.stages = r.stageFlags;
					extended = true;
				}
			if (!extended) {
				ranges.push_back({ VK_SHADER_STAGE_VERTEX_BIT, off, spirv::kPushBytes });
				pi.stages = VK_SHADER_STAGE_VERTEX_BIT;
			}
			VkPipelineLayoutCreateInfo mine = *ci;
			mine.pushConstantRangeCount = static_cast<std::uint32_t>(ranges.size());
			mine.pPushConstantRanges = ranges.data();
			VkResult r = oCreatePipelineLayout(d, &mine, a, out);
			if (r != VK_SUCCESS) return oCreatePipelineLayout(d, ci, a, out);
			// our clone with the same push ranges, for vkCmdPushConstants (the game may destroy its layout early)
			std::vector<std::uint32_t> key;
			for (const auto& rr : ranges) key.insert(key.end(), { rr.stageFlags, rr.offset, rr.size });
			std::scoped_lock l(g_lock);
			auto it = g_pushLayouts.find(key);
			if (it == g_pushLayouts.end()) {
				VkPipelineLayoutCreateInfo c{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
				c.pushConstantRangeCount = mine.pushConstantRangeCount;
				c.pPushConstantRanges = ranges.data();
				VkPipelineLayout pl = VK_NULL_HANDLE;
				if (oCreatePipelineLayout(d, &c, nullptr, &pl) != VK_SUCCESS) pl = VK_NULL_HANDLE;
				it = g_pushLayouts.emplace(key, pl).first;
			}
			pi.pushLayout = it->second;
			if (pi.pushLayout) {
				g_layouts[*out] = pi;
				g_layoutsAdded.fetch_add(1, std::memory_order_relaxed);
			} else
				g_layouts.erase(*out);
			return r;
		}

		void DumpSpv(const std::vector<std::uint32_t>& code)
		{
			const int n = g_dumped.fetch_add(1);
			if (n >= 400) return;
			std::error_code ec;
			std::filesystem::create_directories(g_dir / L"ucam_spv", ec);
			std::ofstream f(g_dir / L"ucam_spv" / std::format(L"vs{:04}.spv", n), std::ios::binary);
			f.write(reinterpret_cast<const char*>(code.data()), static_cast<std::streamsize>(code.size() * 4));
		}

		VKAPI_ATTR VkResult VKAPI_CALL HkCreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, std::uint32_t n, const VkGraphicsPipelineCreateInfo* ci,
			const VkAllocationCallbacks* a, VkPipeline* out)
		{
			if (!ci || !n || !out || InSelf(_ReturnAddress())) return oCreateGraphicsPipelines(d, cache, n, ci, a, out);
			std::vector<VkGraphicsPipelineCreateInfo>               infos(ci, ci + n);
			std::vector<std::vector<VkPipelineShaderStageCreateInfo>> stages(n);
			std::vector<VkShaderModuleCreateInfo>                   inl(n);
			std::vector<VkShaderModule>                             made;
			std::vector<PushInfo>                                   result(n);
			std::vector<bool>                                       patched(n, false);
			bool                                                    changed = false;  // any create info rewritten
			std::vector<std::vector<std::uint32_t>>                 keep;  // inline patched code, alive until the call returns
			keep.reserve(n);
			for (std::uint32_t i = 0; i < n; ++i) {
				PushInfo pi;
				bool     haveLayout = false;
				{
					std::scoped_lock l(g_lock);
					if (auto it = g_layouts.find(ci[i].layout); it != g_layouts.end()) {
						pi = it->second;
						haveLayout = true;
					}
					// a linked pipeline from libraries: moved if a pre-rasterization library was patched
					if (auto* lib = static_cast<const VkPipelineLibraryCreateInfoKHR*>(FindNext(ci[i].pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR))) {
						for (std::uint32_t k = 0; k < lib->libraryCount; ++k)
							if (auto pl = g_pipelines.find(lib->pLibraries[k]); pl != g_pipelines.end()) {
								result[i] = pl->second;
								patched[i] = true;
							}
					}
				}
				if (!haveLayout) continue;
				for (std::uint32_t s = 0; s < ci[i].stageCount; ++s) {
					const VkPipelineShaderStageCreateInfo& st = ci[i].pStages[s];
					if (st.stage != VK_SHADER_STAGE_VERTEX_BIT) continue;
					std::vector<std::uint32_t> code;
					const VkShaderModuleCreateInfo* chained = nullptr;
					if (st.module) {
						std::scoped_lock l(g_lock);
						auto it = g_modules.find(st.module);
						if (it == g_modules.end()) break;  // not seen (created before injection) or not a vertex module
						code = it->second;
					} else if ((chained = static_cast<const VkShaderModuleCreateInfo*>(FindNext(st.pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO)))) {
						if (st.pNext != chained || !chained->pCode) {  // only when it's first in the chain (we splice our copy in)
							g_inlineSkipped.fetch_add(1);
							break;
						}
						code.assign(chained->pCode, chained->pCode + chained->codeSize / 4);
					} else
						break;
					if (g_dump) DumpSpv(code);
					std::vector<std::uint32_t> p;
					spirv::PatchInfo           info;
					std::string                why;
					if (!spirv::PatchPositionOutput(code.data(), code.size(), st.pName, pi.offset, p, info, why)) {
						Reason(why);
						break;
					}
					VkShaderModuleCreateInfo mci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
					mci.codeSize = p.size() * 4;
					mci.pCode = p.data();
					stages[i].assign(ci[i].pStages, ci[i].pStages + ci[i].stageCount);
					if (st.module) {
						VkShaderModule m = VK_NULL_HANDLE;
						if (oCreateShaderModule(d, &mci, nullptr, &m) != VK_SUCCESS) {
							Reason("vkCreateShaderModule refused the patched code");
							stages[i].clear();
							break;
						}
						made.push_back(m);
						stages[i][s].module = m;
					} else {
						// the patched code stays alive until the call returns
						keep.push_back(std::move(p));
						inl[i] = *chained;
						inl[i].codeSize = keep.back().size() * 4;
						inl[i].pCode = keep.back().data();
						stages[i][s].pNext = &inl[i];
					}
					infos[i].pStages = stages[i].data();
					changed = true;
					result[i] = pi;
					patched[i] = true;
					g_patched.fetch_add(1, std::memory_order_relaxed);
					break;
				}
			}
			VkResult r = oCreateGraphicsPipelines(d, cache, n, infos.data(), a, out);
			if (r < 0 && changed) {  // never make the game fail: the original request
				for (std::uint32_t i = 0; i < n; ++i)
					if (out[i]) oDestroyPipeline(d, out[i], a);
				if (g_retries++ < 5) log::Info("ucam vulkan: pipeline creation with patched shaders failed ({}); using the originals", static_cast<int>(r));
				r = oCreateGraphicsPipelines(d, cache, n, ci, a, out);
				std::fill(patched.begin(), patched.end(), false);
			}
			for (VkShaderModule m : made) oDestroyShaderModule(d, m, nullptr);
			std::scoped_lock l(g_lock);
			for (std::uint32_t i = 0; i < n; ++i) {
				if (!out[i]) continue;
				if (patched[i]) {
					g_pipelines[out[i]] = result[i];
					g_pipesPatched.fetch_add(1, std::memory_order_relaxed);
				} else
					g_pipelines.erase(out[i]);
			}
			return r;
		}

		VKAPI_ATTR void VKAPI_CALL HkDestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks* a)
		{
			if (p) {
				std::scoped_lock l(g_lock);
				g_pipelines.erase(p);
			}
			oDestroyPipeline(d, p, a);
		}

		VKAPI_ATTR void VKAPI_CALL HkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
		{
			oCmdBindPipeline(cb, bp, p);
			if (bp != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
			PushInfo pi;
			bool     patched = false, scene = false;
			{
				std::scoped_lock l(g_lock);
				Cb& s = g_cbs[cb];
				if (s.depth) {
					if (auto it = g_images.find(s.depth); it != g_images.end() && AspectOk(it->second)) ++g_bindsPer[s.depth];
				}
				auto it = g_pipelines.find(p);
				patched = it != g_pipelines.end();
				s.hasBound = patched;
				if (patched) s.bound = pi = it->second;
				scene = s.scene;
			}
			if (patched) Push(cb, pi, scene && ucam::MovingNow());
		}

		VKAPI_ATTR VkResult VKAPI_CALL HkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi)
		{
			const VkResult r = oBeginCommandBuffer(cb, bi);
			bool           cont = false;
			VkImage        depth = VK_NULL_HANDLE;
			{
				std::scoped_lock l(g_lock);
				Cb& s = g_cbs[cb];
				s = {};
				// a secondary buffer continuing a render pass: its framebuffer's depth, when given
				if (bi && (bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) && bi->pInheritanceInfo && bi->pInheritanceInfo->framebuffer) {
					auto fb = g_framebuffers.find(bi->pInheritanceInfo->framebuffer);
					auto rp = g_passes.find(bi->pInheritanceInfo->renderPass);
					if (fb != g_framebuffers.end() && rp != g_passes.end() && rp->second.depthAtt < fb->second.size())
						if (auto v = g_views.find(fb->second[rp->second.depthAtt]); v != g_views.end()) depth = v->second;
					cont = true;
				}
			}
			if (cont) BeginPass(cb, depth, false, 0);
			return r;
		}

		VkImage DepthOf(const VkRenderPassBeginInfo* bi, bool& clears, float& clearDepth)
		{
			clears = false;
			clearDepth = 0;
			if (!bi) return VK_NULL_HANDLE;
			std::scoped_lock l(g_lock);
			auto rp = g_passes.find(bi->renderPass);
			if (rp == g_passes.end() || rp->second.depthAtt == VK_ATTACHMENT_UNUSED) return VK_NULL_HANDLE;
			const std::uint32_t k = rp->second.depthAtt;
			VkImageView view = VK_NULL_HANDLE;
			if (auto* att = static_cast<const VkRenderPassAttachmentBeginInfo*>(FindNext(bi->pNext, VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO))) {
				if (k < att->attachmentCount) view = att->pAttachments[k];  // imageless framebuffer
			} else if (auto fb = g_framebuffers.find(bi->framebuffer); fb != g_framebuffers.end() && k < fb->second.size())
				view = fb->second[k];
			auto v = g_views.find(view);
			if (v == g_views.end()) return VK_NULL_HANDLE;
			if (rp->second.clears && bi->pClearValues && k < bi->clearValueCount) {
				clears = true;
				clearDepth = bi->pClearValues[k].depthStencil.depth;
			}
			return v->second;
		}

		VKAPI_ATTR void VKAPI_CALL HkCmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents c)
		{
			oCmdBeginRenderPass(cb, bi, c);
			bool  clears;
			float cd;
			const VkImage d = DepthOf(bi, clears, cd);
			BeginPass(cb, d, clears, cd);
		}
		VKAPI_ATTR void VKAPI_CALL HkCmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* si)
		{
			oCmdBeginRenderPass2(cb, bi, si);
			bool  clears;
			float cd;
			const VkImage d = DepthOf(bi, clears, cd);
			BeginPass(cb, d, clears, cd);
		}
		VKAPI_ATTR void VKAPI_CALL HkCmdBeginRenderPass2KHR(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* si)
		{
			oCmdBeginRenderPass2KHR(cb, bi, si);
			bool  clears;
			float cd;
			const VkImage d = DepthOf(bi, clears, cd);
			BeginPass(cb, d, clears, cd);
		}
		VKAPI_ATTR void VKAPI_CALL HkCmdEndRenderPass(VkCommandBuffer cb)
		{
			oCmdEndRenderPass(cb);
			EndPass(cb);
		}
		VKAPI_ATTR void VKAPI_CALL HkCmdEndRenderPass2(VkCommandBuffer cb, const VkSubpassEndInfo* ei)
		{
			oCmdEndRenderPass2(cb, ei);
			EndPass(cb);
		}
		VKAPI_ATTR void VKAPI_CALL HkCmdEndRenderPass2KHR(VkCommandBuffer cb, const VkSubpassEndInfo* ei)
		{
			oCmdEndRenderPass2KHR(cb, ei);
			EndPass(cb);
		}

		void BeginRenderingCommon(VkCommandBuffer cb, const VkRenderingInfo* ri)
		{
			VkImage d = VK_NULL_HANDLE;
			bool    clears = false;
			float   cd = 0;
			if (ri && ri->pDepthAttachment && ri->pDepthAttachment->imageView && !(ri->flags & VK_RENDERING_RESUMING_BIT)) {
				std::scoped_lock l(g_lock);
				if (auto v = g_views.find(ri->pDepthAttachment->imageView); v != g_views.end()) d = v->second;
				clears = ri->pDepthAttachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
				cd = ri->pDepthAttachment->clearValue.depthStencil.depth;
			} else if (ri && ri->pDepthAttachment && ri->pDepthAttachment->imageView) {
				std::scoped_lock l(g_lock);
				if (auto v = g_views.find(ri->pDepthAttachment->imageView); v != g_views.end()) d = v->second;
			}
			BeginPass(cb, d, clears, cd);
		}
		VKAPI_ATTR void VKAPI_CALL HkCmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo* ri)
		{
			oCmdBeginRendering(cb, ri);
			BeginRenderingCommon(cb, ri);
		}
		VKAPI_ATTR void VKAPI_CALL HkCmdBeginRenderingKHR(VkCommandBuffer cb, const VkRenderingInfo* ri)
		{
			oCmdBeginRenderingKHR(cb, ri);
			BeginRenderingCommon(cb, ri);
		}
		VKAPI_ATTR void VKAPI_CALL HkCmdEndRendering(VkCommandBuffer cb)
		{
			oCmdEndRendering(cb);
			EndPass(cb);
		}
		VKAPI_ATTR void VKAPI_CALL HkCmdEndRenderingKHR(VkCommandBuffer cb)
		{
			oCmdEndRenderingKHR(cb);
			EndPass(cb);
		}

		VKAPI_ATTR void VKAPI_CALL HkCmdSetViewport(VkCommandBuffer cb, std::uint32_t first, std::uint32_t count, const VkViewport* v)
		{
			oCmdSetViewport(cb, first, count, v);
			if (!v || !count || first) return;
			std::scoped_lock l(g_lock);
			Cb& s = g_cbs[cb];
			s.vpSeen = true;
			s.vpNegative = v[0].height < 0;
			if (s.scene) g_negViewport = s.vpNegative ? 1 : 0;
		}

		VKAPI_ATTR VkResult VKAPI_CALL HkCreateImage(VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* out)
		{
			const VkResult r = oCreateImage(d, ci, a, out);
			if (r == VK_SUCCESS && out && ci) {
				std::scoped_lock l(g_lock);
				if (ci->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) g_images[*out] = { ci->extent.width, ci->extent.height, ci->arrayLayers };
				else g_images.erase(*out);
			}
			return r;
		}
		VKAPI_ATTR VkResult VKAPI_CALL HkCreateImageView(VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* out)
		{
			const VkResult r = oCreateImageView(d, ci, a, out);
			if (r == VK_SUCCESS && out && ci) {
				std::scoped_lock l(g_lock);
				if (g_images.contains(ci->image)) g_views[*out] = ci->image;
				else g_views.erase(*out);
			}
			return r;
		}
		VKAPI_ATTR VkResult VKAPI_CALL HkCreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks* a, VkFramebuffer* out)
		{
			const VkResult r = oCreateFramebuffer(d, ci, a, out);
			if (r == VK_SUCCESS && out && ci) {
				std::scoped_lock l(g_lock);
				if (ci->pAttachments && !(ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT))
					g_framebuffers[*out].assign(ci->pAttachments, ci->pAttachments + ci->attachmentCount);
				else
					g_framebuffers.erase(*out);
			}
			return r;
		}
		VKAPI_ATTR VkResult VKAPI_CALL HkCreateRenderPass(VkDevice d, const VkRenderPassCreateInfo* ci, const VkAllocationCallbacks* a, VkRenderPass* out)
		{
			const VkResult r = oCreateRenderPass(d, ci, a, out);
			if (r == VK_SUCCESS && out && ci) {
				PassInfo p;
				for (std::uint32_t s = 0; s < ci->subpassCount; ++s)
					if (const auto* ds = ci->pSubpasses[s].pDepthStencilAttachment; ds && ds->attachment != VK_ATTACHMENT_UNUSED) {
						p.depthAtt = ds->attachment;
						break;
					}
				if (p.depthAtt < ci->attachmentCount) p.clears = ci->pAttachments[p.depthAtt].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
				std::scoped_lock l(g_lock);
				g_passes[*out] = p;
			}
			return r;
		}
		VkResult CreateRenderPass2Common(PFN_vkCreateRenderPass2 o, VkDevice d, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* out)
		{
			const VkResult r = o(d, ci, a, out);
			if (r == VK_SUCCESS && out && ci) {
				PassInfo p;
				for (std::uint32_t s = 0; s < ci->subpassCount; ++s)
					if (const auto* ds = ci->pSubpasses[s].pDepthStencilAttachment; ds && ds->attachment != VK_ATTACHMENT_UNUSED) {
						p.depthAtt = ds->attachment;
						break;
					}
				if (p.depthAtt < ci->attachmentCount) p.clears = ci->pAttachments[p.depthAtt].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
				std::scoped_lock l(g_lock);
				g_passes[*out] = p;
			}
			return r;
		}
		VKAPI_ATTR VkResult VKAPI_CALL HkCreateRenderPass2(VkDevice d, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* out)
		{
			return CreateRenderPass2Common(oCreateRenderPass2, d, ci, a, out);
		}
		VKAPI_ATTR VkResult VKAPI_CALL HkCreateRenderPass2KHR(VkDevice d, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* out)
		{
			return CreateRenderPass2Common(oCreateRenderPass2KHR, d, ci, a, out);
		}

		// ---- install -------------------------------------------------------------------------------------------------
		template <class F>
		bool Hook(const char* name, F detour, F& original, bool required)
		{
			void* t = reinterpret_cast<void*>(g_gdpa(g_device, name));
			if (!t) {
				if (required) log::Info("ucam vulkan: {} not available", name);
				return !required;
			}
			if (auto it = g_targets.find(t); it != g_targets.end()) {  // an alias of a function hooked already
				original = reinterpret_cast<F>(it->second);
				return true;
			}
			void* orig = nullptr;
			if (hooks::HookShared(t, reinterpret_cast<void*>(detour), &orig) != MH_OK) {
				log::Info("ucam vulkan: hook {} failed", name);
				return false;
			}
			original = reinterpret_cast<F>(orig);
			g_targets[t] = orig;
			return true;
		}

		void InstallHooks()
		{
			std::scoped_lock l(g_installLock);
			if (g_hooked || g_failed || !g_device || !g_gdpa) return;
			pCmdPushConstants = reinterpret_cast<PFN_vkCmdPushConstants>(g_gdpa(g_device, "vkCmdPushConstants"));
			bool ok = pCmdPushConstants != nullptr;
			// state trackers first, the patching last (so a pipeline is never patched without its pushes)
			ok = ok && Hook("vkCreateImage", &HkCreateImage, oCreateImage, true);
			ok = ok && Hook("vkCreateImageView", &HkCreateImageView, oCreateImageView, true);
			ok = ok && Hook("vkCreateFramebuffer", &HkCreateFramebuffer, oCreateFramebuffer, true);
			ok = ok && Hook("vkCreateRenderPass", &HkCreateRenderPass, oCreateRenderPass, true);
			ok = ok && Hook("vkCreateRenderPass2", &HkCreateRenderPass2, oCreateRenderPass2, false);
			ok = ok && Hook("vkCreateRenderPass2KHR", &HkCreateRenderPass2KHR, oCreateRenderPass2KHR, false);
			ok = ok && Hook("vkBeginCommandBuffer", &HkBeginCommandBuffer, oBeginCommandBuffer, true);
			ok = ok && Hook("vkCmdBeginRenderPass", &HkCmdBeginRenderPass, oCmdBeginRenderPass, true);
			ok = ok && Hook("vkCmdBeginRenderPass2", &HkCmdBeginRenderPass2, oCmdBeginRenderPass2, false);
			ok = ok && Hook("vkCmdBeginRenderPass2KHR", &HkCmdBeginRenderPass2KHR, oCmdBeginRenderPass2KHR, false);
			ok = ok && Hook("vkCmdEndRenderPass", &HkCmdEndRenderPass, oCmdEndRenderPass, true);
			ok = ok && Hook("vkCmdEndRenderPass2", &HkCmdEndRenderPass2, oCmdEndRenderPass2, false);
			ok = ok && Hook("vkCmdEndRenderPass2KHR", &HkCmdEndRenderPass2KHR, oCmdEndRenderPass2KHR, false);
			ok = ok && Hook("vkCmdBeginRendering", &HkCmdBeginRendering, oCmdBeginRendering, false);
			ok = ok && Hook("vkCmdBeginRenderingKHR", &HkCmdBeginRenderingKHR, oCmdBeginRenderingKHR, false);
			ok = ok && Hook("vkCmdEndRendering", &HkCmdEndRendering, oCmdEndRendering, false);
			ok = ok && Hook("vkCmdEndRenderingKHR", &HkCmdEndRenderingKHR, oCmdEndRenderingKHR, false);
			ok = ok && Hook("vkCmdSetViewport", &HkCmdSetViewport, oCmdSetViewport, true);
			ok = ok && Hook("vkDestroyPipeline", &HkDestroyPipeline, oDestroyPipeline, true);
			ok = ok && Hook("vkCmdBindPipeline", &HkCmdBindPipeline, oCmdBindPipeline, true);
			ok = ok && Hook("vkDestroyShaderModule", &HkDestroyShaderModule, oDestroyShaderModule, true);
			ok = ok && Hook("vkCreateShaderModule", &HkCreateShaderModule, oCreateShaderModule, true);
			ok = ok && Hook("vkCreatePipelineLayout", &HkCreatePipelineLayout, oCreatePipelineLayout, true);
			ok = ok && Hook("vkCreateGraphicsPipelines", &HkCreateGraphicsPipelines, oCreateGraphicsPipelines, true);
			if (!ok) {
				g_failed = true;
				log::Info("ucam vulkan: could not hook the device; the universal camera is off on Vulkan");
				return;
			}
			if (g_gdpa(g_device, "vkCreateShadersEXT")) log::Info("ucam vulkan: note: the device offers VK_EXT_shader_object (shader objects are not patched)");
			g_hooked = true;
			log::Info("ucam vulkan: device hooks installed (maxPushConstantsSize {}): vertex stages will be patched as pipelines are created", g_maxPush);
		}
	}

	void OnDevice(void* a_device, void* a_phys, void* a_gdpa, void* a_getProps)
	{
		{
			std::scoped_lock l(g_installLock);
			if (g_device) return;  // the first device (a second one would need its own hooks; games use one)
			g_device = static_cast<VkDevice>(a_device);
			g_phys = static_cast<VkPhysicalDevice>(a_phys);
			g_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(a_gdpa);
			if (auto props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(a_getProps); props && g_phys) {
				VkPhysicalDeviceProperties p{};
				props(g_phys, &p);
				g_maxPush = p.limits.maxPushConstantsSize;
			}
			HMODULE self = nullptr;
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&OnDevice), &self);
			MODULEINFO mi{};
			if (self && GetModuleInformation(GetCurrentProcess(), self, &mi, sizeof(mi))) {
				g_selfLo = reinterpret_cast<std::uintptr_t>(mi.lpBaseOfDll);
				g_selfHi = g_selfLo + mi.SizeOfImage;
				wchar_t buf[MAX_PATH]{};
				GetModuleFileNameW(self, buf, MAX_PATH);
				g_dir = std::filesystem::path(buf).parent_path();
				if (g_dir.filename() == L"x86") g_dir = g_dir.parent_path();
			}
			wchar_t env[8]{};
			g_dump = GetEnvironmentVariableW(L"PM_UCAM_DUMP", env, 8) && env[0] == L'1';
		}
		if (ucam::WantedAtStartup()) {
			log::Info("ucam vulkan: Universal Camera is on for this game at startup");
			InstallHooks();
		}
	}

	void OnEnable() { InstallHooks(); }
	int  Patched() { return g_patched; }
	bool Active() { return g_hooked; }

	void OnPresent(unsigned w, unsigned h)
	{
		if (!g_hooked) return;
		g_swW = w;
		g_swH = h;
		ucam::TickVk(w, h);
		{
			std::scoped_lock l(g_lock);
			VkImage best = VK_NULL_HANDLE;
			int     most = 0, cur = 0;
			for (const auto& [img, n] : g_bindsPer) {
				if (img == g_scene.load()) cur = n;
				if (n > most) {
					most = n;
					best = img;
				}
			}
			g_bindsPer.clear();
			if (cur * 2 >= most && cur > 0) best = g_scene.load();  // keep the pick while it is still in real use (no flipping between twins)
			if (best != g_scene.load()) {
				g_scene = best;
				if (best) {
					const auto was = g_sceneInfo;
					g_sceneInfo = g_images[best];
					if (was.w != g_sceneInfo.w || was.h != g_sceneInfo.h)  // (games rotate through a pool of same-sized depth images: say it once per size)
						log::Info("ucam vulkan: scene depth {}x{} ({} pipeline binds a frame)", g_sceneInfo.w, g_sceneInfo.h, most);
				}
			}
		}
		float rows[spirv::kRows][4];
		ucam::BuildRows(rows, g_reversed, YDown());
		{
			std::scoped_lock l(g_rowLock);
			std::memcpy(g_rows, rows, sizeof(rows));
			g_rowsLive = true;
		}
		g_lastPushes = g_pushes.exchange(0);
		g_lastMovePushes = g_movePushes.exchange(0);
		static int frame = 0;
		if (ucam::MovingNow() && ++frame % 600 == 0) log::Info("ucam vulkan: {}", Status());
	}

	std::string Status()
	{
		return std::format("{} vertex stages patched, {} refused, {} pipelines, {} layouts with our range ({} without room), {} inline skipped, {} retries; "
						   "pushes last frame {} ({} moving); scene depth {}x{}{}; depth {}; y {} ({})",
			g_patched.load(), g_refused.load(), g_pipesPatched.load(), g_layoutsAdded.load(), g_layoutsNoRoom.load(), g_inlineSkipped.load(), g_retries.load(),
			g_lastPushes.load(), g_lastMovePushes.load(), g_sceneInfo.w, g_sceneInfo.h, g_scene.load() ? "" : " (none yet)",
			g_reversed == 1 ? "reversed" : g_reversed == 0 ? "standard" : "unknown", YDown() ? "down" : "up",
			g_yMode < 0 ? "auto" : "forced");
	}

	void FlipVertical(bool on) { g_yMode = on ? (g_negViewport.load() != 1 ? 0 : 1) : -1; }  // the opposite of what auto picked
	bool VerticalFlipped() { return g_yMode.load() >= 0; }

	void Command(const std::string& a_args)
	{
		std::istringstream is(a_args);
		std::string        c, v;
		is >> c >> v;
		if (c == "yflip") g_yMode = v == "on" ? 1 : v == "off" ? 0 : -1;
		if (c == "yup") g_yMode = 0;    // the game draws its scene y-up (flipped later): look / up-down were upside down
		if (c == "ydown") g_yMode = 1;
		log::Info("ucam vulkan: {}", Status());
	}
}
