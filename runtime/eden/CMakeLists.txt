# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds Eden's common, shader_recompiler and video_core libraries (third_party/eden)
# as static libraries for the port, with clang-cl. Only what these libraries
# need is fetched, from source, at the versions in Eden's cpmfile.json:
#   Boost (headers + filesystem/context), lz4, zstd, xbyak, zbic, sirit, SPIRV-Headers,
#   Vulkan-Headers, Vulkan-Utility-Libraries, VulkanMemoryAllocator, FFmpeg (headers, unless an
#   FFmpeg package is present, see B3_FFMPEG_DIR).
# Unused links (OpenSSL, hydrocarbon, jacinth, dynarmic) get empty stand-ins; common's
# networking code is excluded.

cmake_minimum_required(VERSION 3.25)
project(b3_eden C CXX)
# Static Visual C++ runtime (/MT): runs on a clean Windows 10/11 without the VC++ redistributable
# (the Universal CRT is part of Windows). Static libraries built otherwise fail to link.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(EDEN_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/eden" CACHE PATH "Eden source tree")
get_filename_component(EDEN_ROOT "${EDEN_ROOT}" ABSOLUTE)
if (NOT EXISTS "${EDEN_ROOT}/src/video_core/CMakeLists.txt")
    message(FATAL_ERROR "Eden not found at ${EDEN_ROOT} (clone it into third_party/eden)")
endif()

list(APPEND CMAKE_MODULE_PATH "${EDEN_ROOT}/CMakeModules" "${EDEN_ROOT}/externals/cmake-modules")
include(DetectPlatform)
include(DetectArchitecture)
include(CompilerChecks)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(BUILD_SHARED_LIBS OFF)
set(BUILD_TESTING OFF)
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# Feature switches read by Eden's video_core CMakeLists
set(ENABLE_OPENGL OFF)
set(ENABLE_RESHADE OFF)
set(ENABLE_LSFG OFF)
set(ENABLE_NSIGHT_AFTERMATH OFF)
set(YUZU_USE_EXTERNAL_FFMPEG OFF)

# Global settings equivalent to Eden's top-level and src/ CMakeLists (Windows / clang-cl branch)
add_compile_definitions(
    EDEN_BUILD_ID="amd64" $<$<CONFIG:Debug>:_DEBUG> $<$<NOT:$<CONFIG:Debug>>:NDEBUG> YUZU_BOOST_v1)
if (WIN32)
    add_compile_definitions(_WIN32_WINNT=0x0A00 WINVER=0x0A00 _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE
                            _SCL_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
endif()
if (MSVC)
    add_compile_options(/EHsc /utf-8 /permissive- /volatile:iso /Zc:externConstexpr /Zc:inline /Zc:preprocessor
                        $<$<COMPILE_LANGUAGE:CXX>:/GR-> /w)
    if (ARCHITECTURE_x86_64)
        # SSE4.1 baseline (all x86-64 CPUs since ~2008): host1x/vic.cpp uses SSE4.1/SSSE3 intrinsics
        add_compile_options(-mcx16 -msse4.1)
    endif()
else()
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-fwrapv> $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti> -w)
    if (ARCHITECTURE_x86_64)
        add_compile_options(-mcx16 -msse4.1)
    endif()
endif()

function(create_target_directory_groups target_name)
endfunction()

# ------------------------------------------------------------------ dependencies (from source)
include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

function(b3_fetch name repo tag)
    FetchContent_Declare(${name} GIT_REPOSITORY "https://github.com/${repo}.git" GIT_TAG "${tag}" ${ARGN})
endfunction()

# Boost: official CMake source release
set(BOOST_INCLUDE_LIBRARIES algorithm icl pool container heap asio filesystem context crc variant pfr)
set(BOOST_CONTEXT_IMPLEMENTATION winfib CACHE STRING "" FORCE)
FetchContent_Declare(Boost
    URL https://github.com/boostorg/boost/releases/download/boost-1.88.0/boost-1.88.0-cmake.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP ON EXCLUDE_FROM_ALL)
set(BOOST_NO_HEADERS ON)

set(LZ4_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(LZ4_BUILD_LEGACY_LZ4C OFF CACHE BOOL "" FORCE)
b3_fetch(lz4 lz4/lz4 v1.11.0 GIT_SHALLOW ON SOURCE_SUBDIR build/cmake EXCLUDE_FROM_ALL)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
b3_fetch(zstd facebook/zstd 33618c8 SOURCE_SUBDIR build/cmake EXCLUDE_FROM_ALL)
b3_fetch(xbyak herumi/xbyak v7.40.1 GIT_SHALLOW ON EXCLUDE_FROM_ALL)
b3_fetch(zbic kinnay/zbic 11b08f2712264bbed731545085cbd9702096ceb7)
set(SPIRV_WERROR OFF CACHE BOOL "" FORCE)
b3_fetch(SPIRV-Headers KhronosGroup/SPIRV-Headers vulkan-sdk-1.4.341.0 GIT_SHALLOW ON EXCLUDE_FROM_ALL OVERRIDE_FIND_PACKAGE)
set(SIRIT_USE_SYSTEM_SPIRV_HEADERS ON CACHE BOOL "" FORCE)
b3_fetch(sirit eden-emulator/sirit v1.0.5 GIT_SHALLOW ON EXCLUDE_FROM_ALL)
b3_fetch(VulkanHeaders KhronosGroup/Vulkan-Headers v1.4.345 GIT_SHALLOW ON EXCLUDE_FROM_ALL OVERRIDE_FIND_PACKAGE)
set(UPDATE_DEPS OFF CACHE BOOL "" FORCE)
b3_fetch(VulkanUtilityLibraries KhronosGroup/Vulkan-Utility-Libraries v1.4.345 GIT_SHALLOW ON EXCLUDE_FROM_ALL)
b3_fetch(VulkanMemoryAllocator GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator v3.3.0 GIT_SHALLOW ON EXCLUDE_FROM_ALL)
# Cutscene video (NVDEC) is decoded on the CPU by FFmpeg 8.x: avcodec and avutil with the VP9 decoder,
# as tools/build_ffmpeg.py builds them into work/ffmpeg/vp9 (include/, lib/, bin/, share/b3/ with the
# license). Without it the decoder is a stub and cutscenes stay black.
set(B3_FFMPEG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../work/ffmpeg/vp9" CACHE PATH "FFmpeg 8.x development files")
if (EXISTS "${B3_FFMPEG_DIR}/include/libavcodec/avcodec.h")
    set(B3_FFMPEG ON)
    message(STATUS "FFmpeg video decoder: ${B3_FFMPEG_DIR}")
else()
    set(B3_FFMPEG OFF)
    message(STATUS "FFmpeg video decoder: stub (no FFmpeg at ${B3_FFMPEG_DIR})")
    FetchContent_Declare(FFmpegHeaders
        URL https://github.com/FFmpeg/FFmpeg/archive/refs/tags/n8.1.4.tar.gz DOWNLOAD_EXTRACT_TIMESTAMP ON)
endif()

FetchContent_MakeAvailable(Boost lz4 zstd xbyak SPIRV-Headers sirit VulkanHeaders VulkanUtilityLibraries
                           VulkanMemoryAllocator)
FetchContent_GetProperties(zbic)
if (NOT zbic_POPULATED)
    FetchContent_Populate(zbic)
endif()
if (NOT B3_FFMPEG)
    FetchContent_GetProperties(FFmpegHeaders)
    if (NOT ffmpegheaders_POPULATED)
        FetchContent_Populate(FFmpegHeaders)
    endif()
endif()

if (NOT TARGET lz4::lz4)
    add_library(lz4::lz4 ALIAS lz4_static)
endif()
if (NOT TARGET zstd::zstd)
    add_library(zstd::zstd ALIAS libzstd_static)
endif()
if (NOT TARGET xbyak::xbyak)
    add_library(xbyak::xbyak ALIAS xbyak)
endif()
if (NOT TARGET sirit::sirit)
    add_library(sirit::sirit ALIAS sirit)
endif()

add_library(zbic INTERFACE)
target_include_directories(zbic INTERFACE ${zbic_SOURCE_DIR}/src)
add_library(zbic::zbic ALIAS zbic)

if (B3_FFMPEG)
    set(FFmpeg_INCLUDE_DIR "${B3_FFMPEG_DIR}/include")
    if (WIN32)
        set(FFmpeg_LIBRARIES "${B3_FFMPEG_DIR}/lib/avcodec.lib;${B3_FFMPEG_DIR}/lib/avutil.lib")
        # Next to b3gpu.dll, with FFmpeg's license and source information (share/b3/FFMPEG-*), which
        # build_eden.py --package ships. Files of an earlier FFmpeg are removed first.
        file(GLOB B3_FFMPEG_OLD "${CMAKE_CURRENT_BINARY_DIR}/avcodec-*.dll" "${CMAKE_CURRENT_BINARY_DIR}/avutil-*.dll"
                                "${CMAKE_CURRENT_BINARY_DIR}/swresample-*.dll" "${CMAKE_CURRENT_BINARY_DIR}/FFMPEG-*")
        if (B3_FFMPEG_OLD)
            file(REMOVE ${B3_FFMPEG_OLD})
        endif()
        file(GLOB B3_FFMPEG_DLLS "${B3_FFMPEG_DIR}/bin/avcodec-*.dll" "${B3_FFMPEG_DIR}/bin/avutil-*.dll"
                                 "${B3_FFMPEG_DIR}/bin/swresample-*.dll" "${B3_FFMPEG_DIR}/share/b3/FFMPEG-*")
        file(COPY ${B3_FFMPEG_DLLS} DESTINATION "${CMAKE_CURRENT_BINARY_DIR}")
    else()
        set(FFmpeg_LIBRARIES "-L${B3_FFMPEG_DIR}/lib;avcodec;avutil")
    endif()
else()
    # Headers only: libavutil/avconfig.h is normally generated by FFmpeg's configure
    set(B3_FFMPEG_GEN "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg_gen")
    file(WRITE "${B3_FFMPEG_GEN}/libavutil/avconfig.h"
         "#ifndef AVUTIL_AVCONFIG_H\n#define AVUTIL_AVCONFIG_H\n#define AV_HAVE_BIGENDIAN 0\n#define AV_HAVE_FAST_UNALIGNED 1\n#endif\n")
    set(FFmpeg_INCLUDE_DIR "${B3_FFMPEG_GEN};${ffmpegheaders_SOURCE_DIR}")
    set(FFmpeg_LIBRARIES "")
endif()
set(FFmpeg_LDFLAGS "")

# Empty stand-ins for dependencies these libraries link but do not use
foreach(t OpenSSL::SSL hydro::carbon jacinth::jacinth dynarmic::dynarmic)
    string(REPLACE "::" "_" n "b3_stub_${t}")
    add_library(${n} INTERFACE)
    add_library(${t} ALIAS ${n})
endforeach()

# In-tree externals used by video_core / common
add_library(stb "${EDEN_ROOT}/externals/stb/stb_dxt.cpp")
target_include_directories(stb PUBLIC "${EDEN_ROOT}/externals/stb")
add_library(stb::headers ALIAS stb)
add_library(bc_decoder "${EDEN_ROOT}/externals/bc_decoder/bc_decoder.cpp")
target_include_directories(bc_decoder PUBLIC "${EDEN_ROOT}/externals/bc_decoder")
if (WIN32)
    add_library(demangle "${EDEN_ROOT}/externals/demangle/ItaniumDemangle.cpp")
    target_include_directories(demangle PUBLIC "${EDEN_ROOT}/externals/demangle")
    add_library(LLVM::Demangle ALIAS demangle)
endif()

# ------------------------------------------------------------------ Eden libraries
include_directories("${EDEN_ROOT}/src")
add_subdirectory("${EDEN_ROOT}/src/common" common)
add_subdirectory("${EDEN_ROOT}/src/shader_recompiler" shader_recompiler)
add_subdirectory("${EDEN_ROOT}/src/video_core" video_core)

# common: drop networking (the only user of OpenSSL)
get_target_property(b3_common_src common SOURCES)
list(FILTER b3_common_src EXCLUDE REGEX "(^|/)net/net\\.(cpp|h)$")
set_property(TARGET common PROPERTY SOURCES ${b3_common_src})

# video_core: without FFmpeg, replace the FFmpeg-backed decoder with the stub
get_target_property(b3_vc_src video_core SOURCES)
if (NOT B3_FFMPEG)
    list(FILTER b3_vc_src EXCLUDE REGEX "(^|/)host1x/ffmpeg\\.cpp$")
    list(APPEND b3_vc_src "${CMAKE_CURRENT_SOURCE_DIR}/ffmpeg_stub.cpp")
endif()

# video_core: build patched copies of a few Eden files (the originals stay untouched).
# b3_patch(<path under src/> <reason> COUNT OLD NEW [COUNT OLD NEW ...]): each OLD must occur exactly
# COUNT times, otherwise configuring fails, so a change upstream cannot slip past a patch unnoticed.
function(b3_patch rel reason)
    set(src "${EDEN_ROOT}/src/${rel}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${src}")
    file(READ "${src}" text)
    # ARGV<n>, not ARGN: the C++ text contains semicolons, which would split a list
    set(i 2)
    while (i LESS ARGC)
        math(EXPR j "${i} + 1")
        math(EXPR k "${i} + 2")
        set(count "${ARGV${i}}")
        set(old "${ARGV${j}}")
        set(new "${ARGV${k}}")
        string(LENGTH "${text}" before)
        string(REPLACE "${old}" "" stripped "${text}")
        string(LENGTH "${stripped}" after)
        string(LENGTH "${old}" len)
        math(EXPR found "(${before} - ${after}) / ${len}")
        if (NOT found EQUAL count)
            message(FATAL_ERROR "Eden's ${rel} changed (${reason}): expected ${count} match(es), found ${found} of:\n${old}")
        endif()
        string(REPLACE "${old}" "${new}" text "${text}")
        math(EXPR i "${i} + 3")
    endwhile()
    get_filename_component(name "${rel}" NAME)
    set(out "${CMAKE_CURRENT_BINARY_DIR}/b3_patched/b3_${name}")
    file(WRITE "${out}.tmp" "// Generated from Eden's ${rel} by runtime/eden/CMakeLists.txt: ${reason}\n${text}")
    configure_file("${out}.tmp" "${out}" COPYONLY) # rewrites only on change, so no needless rebuilds
    get_target_property(srcs video_core SOURCES)
    string(REPLACE "." "\\." rx "${rel}")
    string(REGEX REPLACE "^video_core/" "" rx "${rx}")
    list(FILTER srcs EXCLUDE REGEX "(^|/)${rx}$")
    list(APPEND srcs "${out}")
    set_property(TARGET video_core PROPERTY SOURCES ${srcs})
endfunction()
set_property(TARGET video_core PROPERTY SOURCES ${b3_vc_src})

# End the process as soon as the GPU device is lost: upstream logs, sleeps 15 s and meanwhile other
# threads keep submitting to the broken device, which has taken a whole PC down.
# VK_KHR_shader_quad_control requires VK_KHR_shader_maximal_reconvergence, which Eden never enables
# (validation: VUID-vkCreateDevice-ppEnabledExtensionNames-01387); leave it off instead.
b3_patch(video_core/vulkan_common/vulkan_device.cpp "device loss exits; no quad_control"
    1 [==[std::this_thread::sleep_for(std::chrono::seconds{15});]==]
      [==[std::fputs("[gpu] device lost, exiting", stderr); std::fputc(10, stderr); std::fflush(stderr); std::_Exit(3);]==]
    1 [==[#include "video_core/vulkan_common/vulkan_device.h"]==]
      [==[#include <cstdio>
#include <cstdlib>
#include "video_core/vulkan_common/vulkan_device.h"]==]
    1 [==[    extensions.shader_quad_control = features.shader_quad_control.shaderQuadControl;
    RemoveExtensionFeatureIfUnsuitable(extensions.shader_quad_control, features.shader_quad_control,
                                       VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME);]==]
      [==[    RemoveExtensionFeature(extensions.shader_quad_control, features.shader_quad_control,
                           VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME); // b3: needs maximal_reconvergence]==])

# Occlusion queries may only begin inside the render pass they end in (VUID-vkCmdEndQuery-None-07007).
# Outside a pass nothing is drawn, so wait: the next draw enables the counter again.
b3_patch(video_core/renderer_vulkan/vk_query_cache.cpp "no occlusion query begun outside a render pass"
    1 [==[    void StartCounter() override {
        if (has_started) {
            return;
        }

        ReserveHostQuery();]==]
      [==[    void StartCounter() override {
        if (has_started || !scheduler.IsRenderPassActive()) { // b3
            return;
        }

        ReserveHostQuery();]==])

# With VK_EXT_vertex_input_dynamic_state the strides come from vkCmdSetVertexInputEXT, and those pipelines
# have no dynamic binding stride; passing strides here as well is invalid (VUID-vkCmdDraw-None-08608).
b3_patch(video_core/renderer_vulkan/vk_buffer_cache.cpp "no vertex strides with dynamic vertex input"
    1 [==[#include "video_core/renderer_vulkan/vk_buffer_cache.h"]==]
      [==[#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "common/settings.h"
namespace { bool B3StridesFromVertexInput(const Vulkan::Device& d) { return d.IsExtVertexInputDynamicStateSupported() && Settings::values.vertex_input_dynamic_state.GetValue(); } }]==]
    1 [==[        scheduler.Record([index, buffer, offset, size, stride](vk::CommandBuffer cmdbuf) {]==]
      [==[        scheduler.Record([index, buffer, offset, size, stride, no_stride = B3StridesFromVertexInput(device)](vk::CommandBuffer cmdbuf) {]==]
    1 [==[cmdbuf.BindVertexBuffers2EXT(index, 1, &buffer, &vk_offset, &vk_size, &vk_stride);]==]
      [==[cmdbuf.BindVertexBuffers2EXT(index, 1, &buffer, &vk_offset, &vk_size, no_stride ? nullptr : &vk_stride);]==]
    1 [==[        scheduler.Record([bindings_ = std::move(bindings), buffer_handles_ = std::move(buffer_handles), binding_count](vk::CommandBuffer cmdbuf) {
            cmdbuf.BindVertexBuffers2EXT(bindings_.min_index, binding_count, buffer_handles_.data(), bindings_.offsets.data(), bindings_.sizes.data(), bindings_.strides.data());]==]
      [==[        scheduler.Record([bindings_ = std::move(bindings), buffer_handles_ = std::move(buffer_handles), binding_count, no_stride = B3StridesFromVertexInput(device)](vk::CommandBuffer cmdbuf) {
            cmdbuf.BindVertexBuffers2EXT(bindings_.min_index, binding_count, buffer_handles_.data(), bindings_.offsets.data(), bindings_.sizes.data(), no_stride ? nullptr : bindings_.strides.data());]==])

# One stencil-export shader was created even where VK_EXT_shader_stencil_export is not enabled (NVIDIA);
# its users already check, so build it only when supported, like its siblings.
b3_patch(video_core/renderer_vulkan/blit_image.cpp "stencil-export shader only when supported"
    1 [==[      convert_msaa_to_non_msaa_depth_stencil_frag(
          BuildShader(device, CONVERT_MSAA_TO_NON_MSAA_DEPTH_STENCIL_FRAG_SPV)),]==]
      [==[      convert_msaa_to_non_msaa_depth_stencil_frag(
          device.IsExtShaderStencilExportSupported() // b3
              ? BuildShader(device, CONVERT_MSAA_TO_NON_MSAA_DEPTH_STENCIL_FRAG_SPV)
              : vk::ShaderModule{}),]==])

# Barriers around image uploads and copies left out the early fragment test stage, so a following
# depth clear or test was not ordered after the layout change (sync validation: WRITE_AFTER_WRITE).
b3_patch(video_core/renderer_vulkan/vk_texture_cache.cpp "complete upload/copy barriers"
    1 [==[    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |]==]
      [==[    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |]==]
    1 [==[            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |]==]
      [==[            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |]==]
    2 [==[VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |]==]
      [==[VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |]==]
    # A copy source goes back to GENERAL with no destination access, so the attachment writes that
    # follow are not ordered after that layout change (sync validation: WRITE_AFTER_WRITE on clear/store).
    2 [==[                .srcAccessMask = 0,
                .dstAccessMask = 0,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,]==]
      [==[                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, // b3
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,]==]
    1 [==[                        .srcAccessMask = 0,
                        .dstAccessMask = 0,
                        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,]==]
      [==[                        .srcAccessMask = 0,
                        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, // b3
                        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,]==])


# The disk shader cache (gpu/shader/<title>/vulkan.bin) is appended one pipeline at a time, so a
# process that ends mid-append (crash, killed, closed at the wrong moment) leaves a cut-off last
# entry. Upstream then deletes the whole cache and every shader compiles again, with stutter; keep
# the complete entries instead and cut the file back to them.
b3_patch(video_core/shader_environment.cpp "keep the shader cache when its last entry is cut off"
    1 [==[        u32 num_envs{};
        file.read(reinterpret_cast<char*>(&num_envs), sizeof(num_envs));
        std::vector<FileEnvironment> envs(num_envs);
        for (FileEnvironment& env : envs) {
            env.Deserialize(file);
        }
        if (envs.front().ShaderStage() == Shader::Stage::Compute) {
            load_compute(file, std::move(envs.front()));
        } else {
            load_graphics(file, std::move(envs));
        }
    }]==]
      [==[        const auto entry_start{file.tellg()}; // b3
        try {
            u32 num_envs{};
            file.read(reinterpret_cast<char*>(&num_envs), sizeof(num_envs));
            if (num_envs == 0 || num_envs > 8) {
                throw std::ios_base::failure("invalid entry");
            }
            std::vector<FileEnvironment> envs(num_envs);
            for (FileEnvironment& env : envs) {
                env.Deserialize(file);
            }
            if (envs.front().ShaderStage() == Shader::Stage::Compute) {
                load_compute(file, std::move(envs.front()));
            } else {
                load_graphics(file, std::move(envs));
            }
        } catch (const std::exception& e) {
            const auto keep{static_cast<std::uintmax_t>(static_cast<std::streamoff>(entry_start))};
            LOG_WARNING(Common_Filesystem, "Pipeline cache {}: the entry at byte {} is incomplete ({}); keeping the entries before it",
                        Common::FS::PathToUTF8String(filename), keep, e.what());
            file.close();
            std::error_code ec;
            std::filesystem::resize_file(filename, keep, ec);
            if (ec) {
                Common::FS::RemoveFile(filename);
            }
            return;
        }
    }]==])

# Pipelines built during play (not from the disk cache) block the GPU thread. Report each one to
# b3port's slow-frame profiler (B3_PROFILE) with its start and end time.
b3_patch(video_core/renderer_vulkan/vk_pipeline_cache.cpp "report pipeline build times"
    1 [==[std::unique_ptr<GraphicsPipeline> PipelineCache::CreateGraphicsPipeline() {]==]
      [==[extern "C" unsigned long long b3_prof_now();
extern "C" void b3_prof_note(const char* what, unsigned long long start_ns, unsigned long long end_ns);

std::unique_ptr<GraphicsPipeline> PipelineCache::CreateGraphicsPipeline() {]==]
    1 [==[    auto pipeline{
        CreateGraphicsPipeline(main_pools, graphics_key, environments.Span(), nullptr, true)};]==]
      [==[    const auto b3_t0 = b3_prof_now();
    auto pipeline{
        CreateGraphicsPipeline(main_pools, graphics_key, environments.Span(), nullptr, true)};
    b3_prof_note("pipeline graphics", b3_t0, b3_prof_now());]==]
    1 [==[    auto pipeline{CreateComputePipeline(main_pools, key, env, nullptr, true)};]==]
      [==[    const auto b3_t0 = b3_prof_now();
    auto pipeline{CreateComputePipeline(main_pools, key, env, nullptr, true)};
    b3_prof_note("pipeline compute", b3_t0, b3_prof_now());]==])

# Where GPU-side time goes, for the same profiler: each piece of GPU-thread work, every wait for the
# GPU to finish, and presentation.
b3_patch(video_core/gpu_thread.cpp "report GPU thread work"
    1 [==[namespace VideoCommon::GPUThread {
]==]
      [==[namespace VideoCommon::GPUThread {
extern "C" unsigned long long b3_prof_now();
extern "C" void b3_prof_note(const char* what, unsigned long long start_ns, unsigned long long end_ns);
]==]
    1 [==[            if (auto* submit_list = std::get_if<SubmitListCommand>(&next.data)) {]==]
      [==[            const auto b3_t0 = b3_prof_now();
            const char* b3_what = "gpu thread: command list";
            if (std::holds_alternative<GPUTickCommand>(next.data)) {
                b3_what = "gpu thread: tick";
            } else if (std::holds_alternative<FlushRegionCommand>(next.data)) {
                b3_what = "gpu thread: flush region";
            }
            if (auto* submit_list = std::get_if<SubmitListCommand>(&next.data)) {]==]
    1 [==[            state.signaled_fence.store(next.fence);]==]
      [==[            b3_prof_note(b3_what, b3_t0, b3_prof_now());
            state.signaled_fence.store(next.fence);]==])
b3_patch(video_core/renderer_vulkan/vk_master_semaphore.cpp "report waits for the GPU"
    1 [==[void MasterSemaphore::Wait(u64 tick) {
    if (!semaphore) {]==]
      [==[extern "C" unsigned long long b3_prof_now();
extern "C" void b3_prof_note(const char* what, unsigned long long start_ns, unsigned long long end_ns);
void MasterSemaphore::Wait(u64 tick) {
    const auto b3_t0 = b3_prof_now();
    struct B3Note {
        unsigned long long t0;
        ~B3Note() { b3_prof_note("wait for GPU", t0, b3_prof_now()); }
    } b3_note{b3_t0};
    if (!semaphore) {]==])
b3_patch(video_core/renderer_vulkan/vk_present_manager.cpp "report presentation times"
    1 [==[Frame* PresentManager::GetRenderFrame() {
]==]
      [==[extern "C" unsigned long long b3_prof_now();
extern "C" void b3_prof_note(const char* what, unsigned long long start_ns, unsigned long long end_ns);
Frame* PresentManager::GetRenderFrame() {
    const auto b3_t0 = b3_prof_now();
    struct B3Note {
        unsigned long long t0;
        ~B3Note() { b3_prof_note("wait for a free present frame", t0, b3_prof_now()); }
    } b3_note{b3_t0};
]==]
    2 [==[CopyToSwapchain(frame);]==]
      [==[{
            const auto b3_t0 = b3_prof_now();
            CopyToSwapchain(frame);
            b3_prof_note("present to the window", b3_t0, b3_prof_now());
        }]==])
b3_patch(video_core/renderer_vulkan/vk_scheduler.cpp "report waits for the Vulkan worker"
    1 [==[void Scheduler::WaitWorker() {
    DispatchWork();]==]
      [==[extern "C" unsigned long long b3_prof_now();
extern "C" void b3_prof_note(const char* what, unsigned long long start_ns, unsigned long long end_ns);
void Scheduler::WaitWorker() {
    const auto b3_t0 = b3_prof_now();
    struct B3Note {
        unsigned long long t0;
        ~B3Note() { b3_prof_note("wait for the Vulkan worker", t0, b3_prof_now()); }
    } b3_note{b3_t0};
    DispatchWork();]==])

# Pipelines are compiled by worker threads; the Vulkan worker waits at the first draw or dispatch
# that uses one still compiling (unless asynchronous shaders skip that draw). Report those waits.
b3_patch(video_core/renderer_vulkan/vk_graphics_pipeline.cpp "report waits for pipeline compiles"
    1 [==[namespace Vulkan {
]==]
      [==[namespace Vulkan {
extern "C" unsigned long long b3_prof_now();
extern "C" void b3_prof_note(const char* what, unsigned long long start_ns, unsigned long long end_ns);
]==]
    1 [==[        scheduler.Record([this](vk::CommandBuffer) {
            std::unique_lock lock{build_mutex};
            build_condvar.wait(lock, [this] { return is_built.load(std::memory_order::relaxed); });
        });]==]
      [==[        scheduler.Record([this](vk::CommandBuffer) {
            const auto b3_t0 = b3_prof_now();
            std::unique_lock lock{build_mutex};
            build_condvar.wait(lock, [this] { return is_built.load(std::memory_order::relaxed); });
            b3_prof_note("wait for a graphics pipeline to compile", b3_t0, b3_prof_now());
        });]==])
b3_patch(video_core/renderer_vulkan/vk_compute_pipeline.cpp "report waits for pipeline compiles"
    1 [==[namespace Vulkan {
]==]
      [==[namespace Vulkan {
extern "C" unsigned long long b3_prof_now();
extern "C" void b3_prof_note(const char* what, unsigned long long start_ns, unsigned long long end_ns);
]==]
    1 [==[        scheduler.Record([this](vk::CommandBuffer) {
            std::unique_lock lock{build_mutex};
            build_condvar.wait(lock, [this] { return is_built.load(std::memory_order::relaxed); });
        });]==]
      [==[        scheduler.Record([this](vk::CommandBuffer) {
            const auto b3_t0 = b3_prof_now();
            std::unique_lock lock{build_mutex};
            build_condvar.wait(lock, [this] { return is_built.load(std::memory_order::relaxed); });
            b3_prof_note("wait for a compute pipeline to compile", b3_t0, b3_prof_now());
        });]==])

# ------------------------------------------------------------------ b3gpu
# One shared library with the GPU emulation and Eden's nvdrv and nvnflinger services. Those service
# sources are compiled unmodified; the few other core/ headers they include come from shim/.
set(SVC "${EDEN_ROOT}/src/core/hle/service")
file(GLOB B3_NVDRV CONFIGURE_DEPENDS ${SVC}/nvdrv/core/*.cpp ${SVC}/nvdrv/devices/*.cpp)
file(GLOB B3_FLINGER CONFIGURE_DEPENDS ${SVC}/nvnflinger/*.cpp ${SVC}/nvnflinger/ui/*.cpp)
list(FILTER B3_FLINGER EXCLUDE REGEX "(hos_binder_driver|nvnflinger)\\.cpp$")
add_library(b3gpu SHARED glue/host.cpp glue/services.cpp glue/window.cpp glue/vma.cpp
            ${SVC}/nvdrv/nvdrv.cpp ${B3_NVDRV} ${B3_FLINGER})
target_compile_definitions(b3gpu PRIVATE B3GPU_BUILD)
target_include_directories(b3gpu BEFORE PRIVATE shim glue "${CMAKE_CURRENT_SOURCE_DIR}/../src")
target_link_libraries(b3gpu PRIVATE video_core shader_recompiler common)

# Interface ID (runtime/cmake/b3gpu_interface.cmake) and Eden's commit, compiled into b3gpu and
# written to b3gpu.txt, which b3port's CMake checks and build_eden.py --package ships.
include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/b3gpu_interface.cmake)
b3gpu_interface_id(B3GPU_ID "${CMAKE_CURRENT_BINARY_DIR}/b3gpu_interface.h")
find_package(Git QUIET)
set(B3_EDEN_COMMIT "unknown")
if (GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${EDEN_ROOT}" rev-parse HEAD
                    OUTPUT_VARIABLE B3_EDEN_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if (EXISTS "${EDEN_ROOT}/.git/HEAD")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${EDEN_ROOT}/.git/HEAD")
    endif()
endif()
target_compile_definitions(b3gpu PRIVATE B3_EDEN_COMMIT="${B3_EDEN_COMMIT}")
target_include_directories(b3gpu PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/b3gpu.txt"  # rewritten only when it changes
     CONTENT "interface ${B3GPU_ID}\neden ${B3_EDEN_COMMIT}\nffmpeg ${B3_FFMPEG}\n")
if (MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # 128-bit division helpers, which the MSVC runtime does not have
    execute_process(COMMAND ${CMAKE_CXX_COMPILER} /clang:--print-resource-dir OUTPUT_VARIABLE B3_CLANG_RES OUTPUT_STRIP_TRAILING_WHITESPACE)
    file(TO_CMAKE_PATH "${B3_CLANG_RES}" B3_CLANG_RES)
    target_link_libraries(b3gpu PRIVATE "${B3_CLANG_RES}/lib/windows/clang_rt.builtins-x86_64.lib")
endif()
