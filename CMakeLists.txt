cmake_minimum_required(VERSION 3.25)

project(Photomode VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

option(PM_BUILD_CORE "Build pm_core.dll and the launcher (needs vcpkg: imgui, minhook, stb)" ON)

if(MSVC)
	add_compile_options(/utf-8 /permissive- /Zc:preprocessor /EHsc /W4)
	add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
	# the binaries name only their pdb file, not the build folder (no personal paths in a release)
	add_link_options("/PDBALTPATH:%_PDB%")
endif()

# --- Game-independent logic (unit-tested offline) ------------------------------
add_library(pm_logic STATIC
	core/src/logic/Keys.cpp
	core/src/logic/Ini.cpp
	core/src/logic/Hotkeys.cpp
	core/src/logic/CameraMath.cpp
	core/src/logic/Shutter.cpp
	core/src/logic/CleanShot.cpp
	core/src/logic/CameraModel.cpp
	core/src/logic/Meter.cpp
	core/src/logic/FilmRecipes.cpp
	core/src/logic/SceneFile.cpp)
target_include_directories(pm_logic PUBLIC core/src/logic common/include)

add_executable(pm_logic_tests tests/LogicTests.cpp)
target_link_libraries(pm_logic_tests PRIVATE pm_logic)
enable_testing()
add_test(NAME logic COMMAND pm_logic_tests)

# --- Injected core + launcher ------------------------------------------------------
if(PM_BUILD_CORE)
	find_package(imgui CONFIG REQUIRED)
	find_package(minhook CONFIG REQUIRED)
	find_package(Stb REQUIRED)
	find_package(VulkanHeaders CONFIG REQUIRED)  # headers only: the game's own vulkan-1.dll is used at run time

	# The film pass for OpenGL / Vulkan (core/shaders/film.glsl): embedded as text for OpenGL (the driver compiles it),
	# compiled to SPIR-V for Vulkan with glslangValidator (vcpkg host tool: glslang[tools]).
	find_program(PM_GLSLANG glslangValidator REQUIRED
		HINTS "${VCPKG_INSTALLED_DIR}/${VCPKG_HOST_TRIPLET}/tools/glslang" "${VCPKG_INSTALLED_DIR}/x64-windows/tools/glslang" NO_DEFAULT_PATH)
	set(PM_GEN "${CMAKE_BINARY_DIR}/gen")
	set(PM_SHADERS "${CMAKE_SOURCE_DIR}/core/shaders")
	file(MAKE_DIRECTORY "${PM_GEN}")
	add_custom_command(OUTPUT "${PM_GEN}/film_frag_spv.h"
		COMMAND "${PM_GLSLANG}" -V --target-env vulkan1.0 --vn kFilmFragSpv -o "${PM_GEN}/film_frag_spv.h" "${PM_SHADERS}/film_vk.frag"
		DEPENDS "${PM_SHADERS}/film_vk.frag" "${PM_SHADERS}/film.glsl" VERBATIM)
	add_custom_command(OUTPUT "${PM_GEN}/film_vert_spv.h"
		COMMAND "${PM_GLSLANG}" -V --target-env vulkan1.0 --vn kFilmVertSpv -o "${PM_GEN}/film_vert_spv.h" "${PM_SHADERS}/film_vk.vert"
		DEPENDS "${PM_SHADERS}/film_vk.vert" VERBATIM)
	# Vulkan scene depth -> R32 float (VkDepth.cpp), single-sampled and multisampled variants
	add_custom_command(OUTPUT "${PM_GEN}/depth_resolve_spv.h"
		COMMAND "${PM_GLSLANG}" -V --target-env vulkan1.0 --vn kDepthResolveSpv -o "${PM_GEN}/depth_resolve_spv.h" "${PM_SHADERS}/depth_resolve_vk.frag"
		DEPENDS "${PM_SHADERS}/depth_resolve_vk.frag" VERBATIM)
	add_custom_command(OUTPUT "${PM_GEN}/depth_resolve_ms_spv.h"
		COMMAND "${PM_GLSLANG}" -V --target-env vulkan1.0 -DMS --vn kDepthResolveMsSpv -o "${PM_GEN}/depth_resolve_ms_spv.h" "${PM_SHADERS}/depth_resolve_vk.frag"
		DEPENDS "${PM_SHADERS}/depth_resolve_vk.frag" VERBATIM)
	add_custom_command(OUTPUT "${PM_GEN}/film_glsl.h"
		COMMAND "${CMAKE_COMMAND}" -DSRC=${PM_SHADERS}/film.glsl -DDST=${PM_GEN}/film_glsl.h -DNAME=kFilmGlsl -P "${CMAKE_SOURCE_DIR}/cmake/EmbedText.cmake"
		DEPENDS "${PM_SHADERS}/film.glsl" "${CMAKE_SOURCE_DIR}/cmake/EmbedText.cmake" VERBATIM)

	add_library(pm_core SHARED
		core/src/DllMain.cpp
		core/src/Log.cpp
		core/src/Settings.cpp
		core/src/Adapter.cpp
		core/src/Photomode.cpp
		core/src/CameraUi.cpp
		core/src/ScenePreset.cpp
		core/src/WorldLights.cpp
		core/src/PoseBankBuild.cpp
		core/src/Hooks.cpp
		core/src/RendererDx11.cpp
		$<$<EQUAL:${CMAKE_SIZEOF_VOID_P},8>:core/src/RendererDx12.cpp>  # (no 32-bit D3D12 games: vcpkg has no 32-bit imgui dx12 backend)
		core/src/Hotsample.cpp
		core/src/Vram.cpp
		core/src/ImageWriter.cpp
		core/src/Depth.cpp
		core/src/VtableIndex.cpp
		core/src/CrashLog.cpp
		core/src/TimeHook.cpp
		core/src/HudFilter.cpp
		core/src/HudFilter12.cpp
		core/src/EmuAdapter.cpp
		core/src/HookshotAdapter.cpp
		core/src/RendererDx9.cpp
		core/src/RendererGL.cpp
		core/src/VkHook.cpp
		core/src/VkDepth.cpp
		core/src/GlDepth.cpp
		core/src/Dx9Depth.cpp
		core/src/DInputHook.cpp
		core/src/Restart.cpp
		core/src/TiledShot.cpp
		core/src/LensFx.cpp
		core/src/VideoRecorder.cpp
		core/src/InputBlock.cpp
		core/src/LoaderInstall.cpp
		core/src/DxbcPatch.cpp
		core/src/UniversalCamera.cpp
		core/src/UniversalCamera12.cpp  # D3D12 universal camera
		core/src/DxilPatch.cpp
		core/src/RootSigPatch.cpp
		core/src/UniversalCameraVk.cpp
		core/src/SpirvPatch.cpp
		third_party/imgui_vulkan/imgui_impl_vulkan.cpp  # ImGui's Vulkan backend (MIT), built without Vulkan prototypes
		"${PM_GEN}/film_frag_spv.h" "${PM_GEN}/film_vert_spv.h" "${PM_GEN}/film_glsl.h" "${PM_GEN}/depth_resolve_spv.h" "${PM_GEN}/depth_resolve_ms_spv.h")
	target_include_directories(pm_core PRIVATE core/src third_party/imgui_vulkan ${Stb_INCLUDE_DIR} "${PM_GEN}")
	target_compile_definitions(pm_core PRIVATE VK_NO_PROTOTYPES IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
	target_link_libraries(pm_core PRIVATE pm_logic imgui::imgui minhook::minhook Vulkan::Headers d3d9 d3d11 d3d12 dxgi opengl32 d3dcompiler psapi dbghelp mfplat mfreadwrite mfuuid mmdevapi ole32 delayimp)
	# (video recording: Media Foundation is loaded only when a recording starts, so Windows editions without it still load pm_core)
	target_link_options(pm_core PRIVATE /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll)

	# universal camera: DXBC patch + checksum, checked on a WARP device with stream output
	add_executable(pm_ucam_tests tests/UcamTests.cpp core/src/DxbcPatch.cpp)
	target_include_directories(pm_ucam_tests PRIVATE core/src)
	target_link_libraries(pm_ucam_tests PRIVATE d3d11 d3dcompiler)
	add_test(NAME ucam COMMAND pm_ucam_tests)
	if(CMAKE_SIZEOF_VOID_P EQUAL 8)  # D3D12 universal camera: DXIL patch + root signature on WARP (needs dist/dxc or PM_DXC_DIR)
		add_executable(pm_ucam12_tests tests/Ucam12Tests.cpp core/src/DxilPatch.cpp core/src/RootSigPatch.cpp)
		target_include_directories(pm_ucam12_tests PRIVATE core/src)
		target_link_libraries(pm_ucam12_tests PRIVATE d3d12 dxgi)
		add_test(NAME ucam12 COMMAND pm_ucam12_tests)
	endif()

	# universal camera on Vulkan: SPIR-V patch, every result checked with spirv-val (vcpkg host tool spirv-tools[tools])
	find_program(PM_SPIRV_VAL spirv-val HINTS "${VCPKG_INSTALLED_DIR}/x64-windows/tools/spirv-tools" "${VCPKG_INSTALLED_DIR}/${VCPKG_HOST_TRIPLET}/tools/spirv-tools" NO_DEFAULT_PATH)
	find_program(PM_SPIRV_AS spirv-as HINTS "${VCPKG_INSTALLED_DIR}/x64-windows/tools/spirv-tools" "${VCPKG_INSTALLED_DIR}/${VCPKG_HOST_TRIPLET}/tools/spirv-tools" NO_DEFAULT_PATH)
	if(PM_SPIRV_VAL AND PM_SPIRV_AS)
		set(PM_SPVT "${CMAKE_BINARY_DIR}/spirv_tests")
		set(PM_SPVS "${CMAKE_SOURCE_DIR}/tests/spirv")
		file(MAKE_DIRECTORY "${PM_SPVT}")
		set(PM_SPV_OUT)
		foreach(s basic pushret nopos)
			add_custom_command(OUTPUT "${PM_SPVT}/${s}10.spv" "${PM_SPVT}/${s}15.spv"
				COMMAND "${PM_GLSLANG}" -V --target-env vulkan1.0 -o "${PM_SPVT}/${s}10.spv" "${PM_SPVS}/${s}.vert"
				COMMAND "${PM_GLSLANG}" -V --target-env vulkan1.2 -o "${PM_SPVT}/${s}15.spv" "${PM_SPVS}/${s}.vert"
				DEPENDS "${PM_SPVS}/${s}.vert" VERBATIM)
			list(APPEND PM_SPV_OUT "${PM_SPVT}/${s}10.spv")
		endforeach()
		add_custom_command(OUTPUT "${PM_SPVT}/naga10.spv"
			COMMAND "${PM_SPIRV_AS}" --target-env spv1.0 -o "${PM_SPVT}/naga10.spv" "${PM_SPVS}/naga.spvasm"
			DEPENDS "${PM_SPVS}/naga.spvasm" VERBATIM)
		add_custom_target(pm_spirv_test_shaders ALL DEPENDS ${PM_SPV_OUT} "${PM_SPVT}/naga10.spv")
		add_executable(pm_spirv_tests tests/SpirvTests.cpp core/src/SpirvPatch.cpp)
		target_include_directories(pm_spirv_tests PRIVATE core/src)
		add_dependencies(pm_spirv_tests pm_spirv_test_shaders)
		add_test(NAME spirv COMMAND pm_spirv_tests "${PM_SPVT}" "${PM_SPIRV_VAL}" "${PM_SPVT}/out")
	endif()

	# stand-in "game" for injection smoke tests (no real game needed)
	add_executable(pm_testhost tests/TestHost.cpp)
	target_link_libraries(pm_testhost PRIVATE d3d11 d3d12 d3d9 dxgi d3dcompiler opengl32)
	if(MSVC)
		target_link_options(pm_testhost PRIVATE /SUBSYSTEM:CONSOLE)
	endif()

	# "Always Ready" loader: a version.dll proxy copied next to a game's exe by Rig > Always Ready
	add_library(pm_loader SHARED loader/proxy.cpp)
	target_compile_definitions(pm_loader PRIVATE PM_PROXY_VERSION)
	set_target_properties(pm_loader PROPERTIES OUTPUT_NAME version RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/loader")  # (not next to the test exes: they would load it)
	add_library(pm_loader_winmm SHARED loader/proxy.cpp)
	target_compile_definitions(pm_loader_winmm PRIVATE PM_PROXY_WINMM)
	set_target_properties(pm_loader_winmm PROPERTIES OUTPUT_NAME winmm ARCHIVE_OUTPUT_NAME pm_winmm_proxy RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/loader")

	add_executable(photomode launcher/main.cpp)
	target_link_libraries(photomode PRIVATE psapi)
	if(MSVC)
		target_link_options(photomode PRIVATE /SUBSYSTEM:CONSOLE)
	endif()

	# Stage everything in dist/ (the folder the user runs from). The ini is only copied if missing,
	# so the user's own hotkeys are never overwritten by a rebuild.
	set(PM_DIST "${CMAKE_SOURCE_DIR}/dist")
	if(CMAKE_SIZEOF_VOID_P EQUAL 4)
		set(PM_DIST "${CMAKE_SOURCE_DIR}/dist/x86")  # the 32-bit build (old games); settings, logs and captures stay in dist/
	endif()
	add_custom_command(TARGET pm_core POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E make_directory "${PM_DIST}"
		COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:pm_core>" "$<TARGET_PDB_FILE:pm_core>" "${PM_DIST}/")
	add_custom_command(TARGET pm_loader POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E make_directory "${PM_DIST}/loader"
		COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:pm_loader>" "$<TARGET_FILE:pm_loader_winmm>" "${PM_DIST}/loader/")
	add_dependencies(pm_loader pm_loader_winmm)
	add_custom_command(TARGET photomode POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E make_directory "${PM_DIST}"
		COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:photomode>" "${PM_DIST}/"
		# the exe the user double-clicks (same program; photomode.exe stays for the test scripts)
		COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:photomode>" "${PM_DIST}/Legend Of Zelda OOT Remake Photomode.exe"
		COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR}/photomode.ini -DDST=${PM_DIST}/photomode.ini
			-P "${CMAKE_SOURCE_DIR}/cmake/CopyIfMissing.cmake")
endif()
