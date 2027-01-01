set(CMAKE_FOLDER "thirdparty")

# Third-party vendored dependencies for ReXGlue
# Vendored projects older than CMake 3.13 would otherwise let option() replace the settings below.
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(BUILD_SHARED_LIBS OFF)

#=============================================================================
# Architecture detection
#=============================================================================
if (APPLE AND CMAKE_OSX_ARCHITECTURES)
  # On Apple, CMAKE_OSX_ARCHITECTURES is the target arch; CMAKE_SYSTEM_PROCESSOR
  # reflects the host (e.g. arm64 on Apple Silicon even when cross-building x86_64).
  if ("arm64" IN_LIST CMAKE_OSX_ARCHITECTURES)
    set(IS_ARM64 TRUE)
    set(IS_X86_64 FALSE)
  else ()
    set(IS_ARM64 FALSE)
    set(IS_X86_64 TRUE)
  endif ()
elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
  set(IS_ARM64 FALSE)
  set(IS_X86_64 TRUE)
elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|ARM64|arm64)$")
  set(IS_ARM64 TRUE)
  set(IS_X86_64 FALSE)
else ()
  set(IS_ARM64 FALSE)
  set(IS_X86_64 FALSE)
endif ()

#=============================================================================
# Verify git submodules are initialized (only vendored ones)
#=============================================================================
set(REQUIRED_SUBMODULES
    cli11
    libmspack
    excrypt
    FFmpeg
    tomlplusplus
    simde
    xxHash
    spdlog
    imgui
    sdl3
    zstd
    smol-v
)

list(APPEND REQUIRED_SUBMODULES glslang)

if (REXGLUE_ENABLE_TRACY)
  list(APPEND REQUIRED_SUBMODULES tracy)
endif ()

if (REXGLUE_BUILD_TESTS)
  list(APPEND REQUIRED_SUBMODULES catch2)
endif ()

foreach (submodule ${REQUIRED_SUBMODULES})
  if (NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${submodule}/.git")
    message(
      FATAL_ERROR
        "Git submodule '${submodule}' is not initialized.\n"
        "Please run: git submodule update --init --recursive\n"
        "from the repository root directory."
    )
  endif ()
endforeach ()

#=============================================================================
# Header-only libraries (vendored, not in vcpkg)
#=============================================================================

# renderdoc - RenderDoc API header (header-only)
add_library(renderdoc INTERFACE)
target_include_directories(
  renderdoc INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/renderdoc>
                      $<INSTALL_INTERFACE:include/renderdoc>
)

# tomlplusplus - TOML config file parser (header-only)
add_library(tomlplusplus INTERFACE)
target_include_directories(
  tomlplusplus SYSTEM INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/tomlplusplus/include>
                                $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# simde - SIMD Everywhere (header-only, git submodule)
add_library(simde INTERFACE)
target_include_directories(
  simde
  INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/simde>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/simde/simde>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

#=============================================================================
# Compiled libraries (vendored sources)
#=============================================================================

# libmspack - LZX decompression for XEX images (lzxd.c only)
set(MSPACK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/libmspack/libmspack/mspack")
add_library(mspack STATIC ${MSPACK_DIR}/lzxd.c)
target_include_directories(
  mspack PUBLIC $<BUILD_INTERFACE:${MSPACK_DIR}> $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
# Suppress warnings in third-party C code
target_compile_options(mspack PRIVATE -w)

# ExCrypt - XeCrypt compatible primitives (git submodule, built from the sources it ships)
set(EXCRYPT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/excrypt/src")
add_library(
  excrypt STATIC
  ${EXCRYPT_DIR}/excrypt_aes.c
  ${EXCRYPT_DIR}/excrypt_bn.c
  ${EXCRYPT_DIR}/excrypt_bn_key.cpp
  ${EXCRYPT_DIR}/excrypt_bn_mod.cpp
  ${EXCRYPT_DIR}/excrypt_bn_pkcs1.cpp
  ${EXCRYPT_DIR}/excrypt_bn_sig.c
  ${EXCRYPT_DIR}/excrypt_des.c
  ${EXCRYPT_DIR}/excrypt_ecc.c
  ${EXCRYPT_DIR}/excrypt_md5.c
  ${EXCRYPT_DIR}/excrypt_mem.cpp
  ${EXCRYPT_DIR}/excrypt_parve.c
  ${EXCRYPT_DIR}/excrypt_rc4.c
  ${EXCRYPT_DIR}/excrypt_rotsum.c
  ${EXCRYPT_DIR}/excrypt_sha.c
  ${EXCRYPT_DIR}/excrypt_sha2.c
  ${EXCRYPT_DIR}/rijndael.c
)
target_include_directories(
  excrypt PUBLIC $<BUILD_INTERFACE:${EXCRYPT_DIR}> $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
set_source_files_properties(
  ${EXCRYPT_DIR}/excrypt_bn_key.cpp ${EXCRYPT_DIR}/excrypt_bn_mod.cpp
  ${EXCRYPT_DIR}/excrypt_bn_pkcs1.cpp ${EXCRYPT_DIR}/excrypt_mem.cpp
  PROPERTIES COMPILE_OPTIONS "-include;cstring;-include;algorithm"
)
set_source_files_properties(
  ${EXCRYPT_DIR}/excrypt_sha2.c PROPERTIES COMPILE_OPTIONS "-Dmin(a,b)=((a)<(b)?(a):(b))"
)
if (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
  set_source_files_properties(${EXCRYPT_DIR}/excrypt_aes.c PROPERTIES COMPILE_OPTIONS "-maes")
endif ()
target_compile_options(excrypt PRIVATE -w)

# TLSF - two level segregated fit allocator (used by GuestAllocator)
add_library(tlsf STATIC tlsf/tlsf.c)
target_include_directories(
  tlsf PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/tlsf>
              $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_compile_options(tlsf PRIVATE -w)

# zstd - the shader cache frames (git submodule, built from the source lists below). The encoder is
# for the rexglue tool.
set(ZSTD_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/zstd/lib")
add_library(
  zstd-compress OBJECT
  ${ZSTD_LIB_DIR}/common/debug.c
  ${ZSTD_LIB_DIR}/common/entropy_common.c
  ${ZSTD_LIB_DIR}/common/error_private.c
  ${ZSTD_LIB_DIR}/common/fse_decompress.c
  ${ZSTD_LIB_DIR}/common/xxhash.c
  ${ZSTD_LIB_DIR}/common/zstd_common.c
  ${ZSTD_LIB_DIR}/compress/fse_compress.c
  ${ZSTD_LIB_DIR}/compress/hist.c
  ${ZSTD_LIB_DIR}/compress/huf_compress.c
  ${ZSTD_LIB_DIR}/compress/zstd_compress.c
  ${ZSTD_LIB_DIR}/compress/zstd_compress_literals.c
  ${ZSTD_LIB_DIR}/compress/zstd_compress_sequences.c
  ${ZSTD_LIB_DIR}/compress/zstd_compress_superblock.c
  ${ZSTD_LIB_DIR}/compress/zstd_double_fast.c
  ${ZSTD_LIB_DIR}/compress/zstd_fast.c
  ${ZSTD_LIB_DIR}/compress/zstd_lazy.c
  ${ZSTD_LIB_DIR}/compress/zstd_ldm.c
  ${ZSTD_LIB_DIR}/compress/zstd_opt.c
  ${ZSTD_LIB_DIR}/compress/zstd_preSplit.c
)
target_include_directories(zstd-compress SYSTEM INTERFACE $<BUILD_INTERFACE:${ZSTD_LIB_DIR}>)
target_compile_definitions(
  zstd-compress PUBLIC ZSTD_DISABLE_ASM ZSTD_LEGACY_SUPPORT=0 ZSTD_TRACE=0 ZSTDLIB_VISIBILITY=
                       ZSTDERRORLIB_VISIBILITY=
)
target_compile_options(zstd-compress PRIVATE -w)
set_target_properties(zstd-compress PROPERTIES C_VISIBILITY_PRESET hidden)

# The zstd decoder, which rexbase compiles in with hidden visibility.
add_library(
  zstd-decompress OBJECT
  ${ZSTD_LIB_DIR}/common/debug.c
  ${ZSTD_LIB_DIR}/common/entropy_common.c
  ${ZSTD_LIB_DIR}/common/error_private.c
  ${ZSTD_LIB_DIR}/common/fse_decompress.c
  ${ZSTD_LIB_DIR}/common/xxhash.c
  ${ZSTD_LIB_DIR}/common/zstd_common.c
  ${ZSTD_LIB_DIR}/decompress/huf_decompress.c
  ${ZSTD_LIB_DIR}/decompress/zstd_ddict.c
  ${ZSTD_LIB_DIR}/decompress/zstd_decompress.c
  ${ZSTD_LIB_DIR}/decompress/zstd_decompress_block.c
)
target_include_directories(zstd-decompress SYSTEM INTERFACE $<BUILD_INTERFACE:${ZSTD_LIB_DIR}>)
target_compile_definitions(
  zstd-decompress PUBLIC ZSTD_DISABLE_ASM ZSTD_LEGACY_SUPPORT=0 ZSTD_TRACE=0 ZSTDLIB_VISIBILITY=
                         ZSTDERRORLIB_VISIBILITY=
)
target_compile_options(zstd-decompress PRIVATE -w)
set_target_properties(zstd-decompress PROPERTIES C_VISIBILITY_PRESET hidden)

# smol-v - the SPIR-V encoding inside the shader cache frames (git submodule), for the rexglue
# tool. rexxenos compiles smolv.cpp into its own source file.
set(SMOLV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/smol-v/source")
add_library(smolv OBJECT ${SMOLV_DIR}/smolv.cpp)
target_include_directories(smolv SYSTEM INTERFACE $<BUILD_INTERFACE:${SMOLV_DIR}>)
target_compile_options(smolv PRIVATE -w)
set_target_properties(smolv PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

# xxHash - extremely fast non-cryptographic hash (git submodule)
set(XXHASH_BUILD_XXHSUM OFF)
set(XXHASH_BUNDLED_MODE ON)
add_subdirectory(xxHash/cmake_unofficial)
target_compile_options(xxhash PRIVATE -w)

# spdlog - logging engine behind the rex logger (git submodule, static, std::format)
set(SPDLOG_BUILD_SHARED OFF)
set(SPDLOG_BUILD_PIC ON)
set(SPDLOG_USE_STD_FORMAT ON)
set(SPDLOG_DISABLE_DEFAULT_LOGGER ON)
if (WIN32)
  set(SPDLOG_WCHAR_FILENAMES ON)
endif ()
set(SPDLOG_BUILD_EXAMPLE OFF)
set(SPDLOG_BUILD_TESTS OFF)
set(SPDLOG_BUILD_BENCH OFF)
set(SPDLOG_INSTALL OFF)
set(SPDLOG_SYSTEM_INCLUDES ON)
add_subdirectory(spdlog)
target_compile_options(spdlog PRIVATE -w)
set_target_properties(spdlog PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

# disasm - PowerPC disassembler (existing local library)
add_subdirectory(disasm)
# Suppress warnings in disasm
target_compile_options(disasm PRIVATE -w)

#=============================================================================
# Vulkan dependencies (only when Vulkan backend is enabled)
#=============================================================================

# The Vulkan headers and VMA are submodules, so every machine and NRI build with the same ones. The
# loader and MoltenVK stay runtime loaded; no Vulkan implementation is linked into rexglue itself.
add_library(rex-vulkan-headers INTERFACE)
target_include_directories(
  rex-vulkan-headers SYSTEM
  INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Vulkan-Headers/include>
)

# VMA - header-only and private to the Vulkan backend
add_library(rex-vma INTERFACE)
target_include_directories(
  rex-vma SYSTEM
  INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/VulkanMemoryAllocator/include>
)

# macOS draws through the loader and MoltenVK of the Vulkan SDK, which the install includes. No
# other platform needs the SDK to build. macOS needs Vulkan 1.4 at run time, and 1.4.328 is the
# first SDK with MoltenVK 1.4.0, the first MoltenVK that reports 1.4. The SDKs from 1.4.304 to
# 1.4.313 include MoltenVK 1.2.11, and 1.4.321 includes 1.3.0.
if (APPLE)
  find_file(
    _moltenvk_dylib libMoltenVK.dylib
    HINTS ENV VULKAN_SDK
    PATH_SUFFIXES lib REQUIRED
  )
  file(REAL_PATH "${_moltenvk_dylib}" Vulkan_MoltenVK_LIBRARY)
  find_package(Vulkan 1.4.328 REQUIRED COMPONENTS MoltenVK GLOBAL)
endif ()

#=============================================================================
# NRI - graphics API abstraction, built as static libraries
#=============================================================================
# Direct3D 12 and the Agility SDK keep NRI's Windows defaults. NRI takes the Vulkan headers, VMA and
# the D3D12 Memory Allocator from the submodules, and on Windows downloads the Agility SDK at
# configure time.
set(FETCHCONTENT_SOURCE_DIR_VULKAN_HEADERS
    "${CMAKE_CURRENT_SOURCE_DIR}/Vulkan-Headers"
    CACHE PATH "" FORCE
)
set(FETCHCONTENT_SOURCE_DIR_VMA
    "${CMAKE_CURRENT_SOURCE_DIR}/VulkanMemoryAllocator"
    CACHE PATH "" FORCE
)
set(FETCHCONTENT_SOURCE_DIR_D3D12MA
    "${CMAKE_CURRENT_SOURCE_DIR}/D3D12MemoryAllocator"
    CACHE PATH "" FORCE
)

# The one download the SDK allows is the Direct3D 12 Agility SDK, a nuget package that the SDK pins
# by version and checksum. The version is a retail release, so D3D12SDKVersion is its second number.
# Only Windows needs it. NRI declares the same package, and the first declaration of a name wins, so
# NRI uses this copy.
include(FetchContent)
set(REXGLUE_AGILITY_SDK_VERSION 1.620.1)
set(REXGLUE_AGILITY_SDK_URL "https://www.nuget.org/api/v2/package/Microsoft.Direct3D.D3D12")
set(REXGLUE_AGILITY_SDK_SHA256 a8a494c3e5f687d9be0a465ec8248da70781ab689d888db8806b600422722be6)
string(REGEX MATCH "^1\\.([0-9]+)\\.([0-9]+)$" _agility_match "${REXGLUE_AGILITY_SDK_VERSION}")
set(REXGLUE_AGILITY_SDK_MAJOR ${CMAKE_MATCH_1})
set(REXGLUE_AGILITY_SDK_MINOR ${CMAKE_MATCH_2})
# The install and the projects of an add_subdirectory build read these.
set(REXGLUE_AGILITY_SDK_VERSION
    ${REXGLUE_AGILITY_SDK_VERSION}
    CACHE STRING "" FORCE
)
set(REXGLUE_AGILITY_SDK_MAJOR
    ${REXGLUE_AGILITY_SDK_MAJOR}
    CACHE STRING "" FORCE
)
if (WIN32)
  fetchcontent_declare(
    agilitysdk
    URL "${REXGLUE_AGILITY_SDK_URL}/${REXGLUE_AGILITY_SDK_VERSION}"
    URL_HASH SHA256=${REXGLUE_AGILITY_SDK_SHA256}
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    DOWNLOAD_NO_PROGRESS ON
    SOURCE_SUBDIR "ignore CMakeLists.txt"
  )
  fetchcontent_makeavailable(agilitysdk)
  if (IS_ARM64)
    set(_agility_arch arm64)
  else ()
    set(_agility_arch x64)
  endif ()
  set(REXGLUE_AGILITY_DIR
      "${agilitysdk_SOURCE_DIR}/build/native/bin/${_agility_arch}"
      CACHE STRING "" FORCE
  )
  set(REXGLUE_AGILITY_LICENSE
      "${agilitysdk_SOURCE_DIR}/LICENSE.txt"
      CACHE STRING "" FORCE
  )
  set(NRI_AGILITY_SDK_VERSION_MAJOR
      ${REXGLUE_AGILITY_SDK_MAJOR}
      CACHE STRING "" FORCE
  )
  set(NRI_AGILITY_SDK_VERSION_MINOR
      ${REXGLUE_AGILITY_SDK_MINOR}
      CACHE STRING "" FORCE
  )
endif ()

foreach (_nri_on NRI_STATIC_LIBRARY NRI_ENABLE_IMGUI_EXTENSION NRI_ENABLE_VK_SUPPORT
                 NRI_ENABLE_NONE_SUPPORT NRI_ENABLE_VALIDATION_SUPPORT
)
  set(${_nri_on}
      ON
      CACHE BOOL "" FORCE
  )
endforeach ()
# NRI takes metal-cpp from the submodule. Metal libraries are the only shaders of the backend, so
# the converter of DXIL stays off.
set(FETCHCONTENT_SOURCE_DIR_METAL_CPP
    "${CMAKE_CURRENT_SOURCE_DIR}/metal-cpp"
    CACHE PATH "" FORCE
)
set(NRI_ENABLE_METAL_SUPPORT
    ${REXGLUE_GPU_METAL}
    CACHE BOOL "" FORCE
)
foreach (
  _nri_off
  NRI_ENABLE_D3D11_SUPPORT
  NRI_ENABLE_WGPU_SUPPORT
  NRI_ENABLE_METAL_SHADER_CONVERTER
  NRI_ENABLE_NVAPI
  NRI_ENABLE_AMDAGS
  NRI_ENABLE_NVTX_SUPPORT
  NRI_ENABLE_NGX_SDK
  NRI_ENABLE_FFX_SDK
  NRI_ENABLE_XESS_SDK
  NRI_ENABLE_NIS_SDK
)
  set(${_nri_off}
      OFF
      CACHE BOOL "" FORCE
  )
endforeach ()
# NRI downloads nothing but the Agility package above. With the configure disconnected and CMP0170
# set to NEW, a package that has no source folder fails the configure and names the package, so a
# new NRI version that adds a download cannot fetch silently. NRI's cmake_minimum_required leaves
# CMP0170 unset, so the default below applies inside it.
set(FETCHCONTENT_FULLY_DISCONNECTED ON)
set(CMAKE_POLICY_DEFAULT_CMP0170 NEW)
add_subdirectory(NRI EXCLUDE_FROM_ALL)
unset(CMAKE_POLICY_DEFAULT_CMP0170)
unset(FETCHCONTENT_FULLY_DISCONNECTED)
# NRI builds its own sources with -Werror. A warning from a newer compiler must not fail the SDK
# build.
foreach (
  _nri_target
  NRI
  NRI_Shared
  NRI_NONE
  NRI_VK
  NRI_D3D12
  NRI_Metal
  NRI_Validation
)
  if (TARGET ${_nri_target})
    target_compile_options(${_nri_target} PRIVATE -Wno-error)
  endif ()
endforeach ()
if (UNIX
    AND NOT APPLE
    AND NOT NRI_ENABLE_XLIB_SUPPORT
    AND NOT NRI_ENABLE_WAYLAND_SUPPORT
)
  message(FATAL_ERROR "NRI found neither the X11 nor the Wayland headers. Install libx11-dev or "
                      "libwayland-dev so that NRI can create a swap chain."
  )
endif ()

#=============================================================================
# SDL3 - Cross-platform media layer
#=============================================================================
set(SDL_INSTALL ON)
set(SDL_SHARED ON)
set(SDL_STATIC OFF)
set(SDL_TEST OFF)
set(SDL_TEST_LIBRARY OFF)
set(SDL_UNIX_CONSOLE_BUILD ON)

# Video provides the windowing/event layer; presenters create their own
# D3D12/Vulkan surfaces from native handles, so SDL_RENDER stays off.
set(SDL_VIDEO ON)
if (APPLE)
  # macOS uses SDL for windowing + Metal/Vulkan surface creation.
  set(SDL_METAL ON)
  set(SDL_VULKAN ON)
else ()
  set(SDL_METAL OFF)
  # Linux picks X11 or Wayland at runtime, so the surface has to come from
  # whichever driver SDL chose. Windows presenters go straight from the HWND.
  if (UNIX)
    set(SDL_VULKAN ON)
  else ()
    set(SDL_VULKAN OFF)
  endif ()
endif ()
set(SDL_RENDER OFF)
set(SDL_HAPTIC OFF)
set(SDL_SENSOR OFF)
set(SDL_POWER OFF)
set(SDL_FILESYSTEM OFF)
set(SDL_LOCALE ON)
set(SDL_FILE OFF)
set(SDL_MISC OFF)
set(SDL_DIALOG ON)
set(SDL_TRAY OFF)
set(SDL_CAMERA OFF)

# Disable graphics APIs (unused without video) — only on non-Apple
set(SDL_OPENGL OFF)
set(SDL_OPENGLES OFF)

# The dummy video and audio drivers run TitleApp and rex-apu-sdl3 headless in tests.
set(SDL_DISKAUDIO OFF)
set(SDL_DUMMYAUDIO ON)
set(SDL_DUMMYVIDEO ON)

# Linux video and audio backends. Both video drivers are always built so the
# one in use stays a runtime choice.
if (UNIX
    AND NOT APPLE
    AND NOT ANDROID
)
  set(SDL_X11 ON)
  set(SDL_WAYLAND ON)
  set(SDL_ALSA ON)
  set(SDL_ALSA_SHARED ON)
  set(SDL_PULSEAUDIO ON)
  set(SDL_PULSEAUDIO_SHARED ON)
  set(SDL_PIPEWIRE ON)
  set(SDL_PIPEWIRE_SHARED ON)
endif ()

# The Java classes of SDL that an Android app runs, packaged by rexglue_add_android_apk.
if (ANDROID)
  set(SDL_ANDROID_JAR ON)
endif ()

add_subdirectory(sdl3)
foreach (sdl_target SDL3-static SDL3-shared SDL3_test SDL_uclibc)
  if (TARGET ${sdl_target})
    target_compile_options(${sdl_target} PRIVATE -w)
  endif ()
endforeach ()

#=============================================================================
# DXC API headers (vendored from DirectXShaderCompiler, runtime-loaded)
#=============================================================================
if (REXGLUE_GPU_D3D12)
  add_library(dxc-headers INTERFACE)
  target_include_directories(
    dxc-headers INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/dxc/include>
  )
endif ()

#=============================================================================
# SPIR-V toolchain (only when Vulkan backend is enabled)
#=============================================================================
# glslang/SPIRV - SPIR-V code generation for shader translation
set(ENABLE_GLSLANG_BINARIES OFF)
set(ENABLE_HLSL OFF)
set(ENABLE_OPT OFF)
# Enable RTTI for spv::Builder inheritance in SpirvBuilder
set(ENABLE_RTTI ON)

add_subdirectory(glslang)
foreach (glslang_target glslang MachineIndependent GenericCodeGen OSDependent SPIRV
                        glslang-default-resource-limits
)
  if (TARGET ${glslang_target})
    target_compile_options(${glslang_target} PRIVATE -w)
    set_target_properties(${glslang_target} PROPERTIES SYSTEM ON)
  endif ()
endforeach ()
# glslang sets the FOLDER of its targets itself, which replaces the folder set above
rexglue_set_folder_recursive(${CMAKE_CURRENT_SOURCE_DIR}/glslang "thirdparty/glslang")

#=============================================================================
# Catch2 - Test framework (only when tests are enabled, not part of SDK install)
#=============================================================================
if (REXGLUE_BUILD_TESTS)
  set(CATCH_CONFIG_THREAD_SAFE_ASSERTIONS ON)
  add_subdirectory(catch2)
endif ()

#=============================================================================
# Tracy Profiler (optional)
#=============================================================================
if (REXGLUE_ENABLE_TRACY)
  set(TRACY_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/tracy)
  set(TRACY_PUBLIC_DIR ${TRACY_ROOT}/public)

  find_package(Threads REQUIRED)

  add_library(TracyClient SHARED ${TRACY_PUBLIC_DIR}/TracyClient.cpp)
  add_library(Tracy::TracyClient ALIAS TracyClient)

  target_compile_features(TracyClient PUBLIC cxx_std_11)

  target_include_directories(
    TracyClient SYSTEM PUBLIC $<BUILD_INTERFACE:${TRACY_PUBLIC_DIR}>
                              $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/tracy>
  )

  target_link_libraries(TracyClient PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

  if (WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_link_libraries(TracyClient PUBLIC ws2_32 dbghelp)
  endif ()

  target_compile_definitions(
    TracyClient
    PRIVATE TRACY_EXPORTS
    PUBLIC TRACY_IMPORTS TRACY_ENABLE TRACY_ON_DEMAND TRACY_DELAYED_INIT TRACY_MANUAL_LIFETIME
           TRACY_FIBERS
  )

  # Tracy's POSIX crash handler installs a SIGSEGV handler that replaces the
  # runtime's memory write-watch handler. Disable it on non-Windows platforms.
  if (NOT WIN32)
    target_compile_definitions(TracyClient PUBLIC TRACY_NO_CRASH_HANDLER)
  endif ()

  target_compile_options(TracyClient PRIVATE -w)

  # Tracy defines dlclose as a function that returns 0 and unloads nothing. The version script makes
  # it local to TracyClient.
  if (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR ANDROID)
    target_link_options(
      TracyClient PRIVATE
      "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/../cmake/tracy_client.map"
    )
    set_property(
      TARGET TracyClient
      APPEND
      PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/../cmake/tracy_client.map
    )
  endif ()

  install(
    DIRECTORY ${TRACY_PUBLIC_DIR}/tracy
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/tracy
    FILES_MATCHING
    PATTERN "*.hpp"
    PATTERN "*.h"
    PATTERN "*.hmm"
  )
  install(
    DIRECTORY ${TRACY_PUBLIC_DIR}/client
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/tracy
    FILES_MATCHING
    PATTERN "*.hpp"
    PATTERN "*.h"
  )
  install(
    DIRECTORY ${TRACY_PUBLIC_DIR}/common
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/tracy
    FILES_MATCHING
    PATTERN "*.hpp"
    PATTERN "*.h"
  )
endif ()

#=============================================================================
# FFmpeg - Audio/video codec library (for XMA decoding)
# Only builds libavutil and libavcodec needed for WMA Pro decoding
#=============================================================================

set(FFMPEG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/FFmpeg")

# Overlay generated FFmpeg list files
set(FFMPEG_OVERLAY_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ffmpeg-overlay")
set(FFMPEG_OVERLAY_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg-overlay")
file(MAKE_DIRECTORY "${FFMPEG_OVERLAY_BUILD_DIR}/libavcodec")
configure_file(
  "${FFMPEG_OVERLAY_SRC_DIR}/codec_list.c" "${FFMPEG_OVERLAY_BUILD_DIR}/libavcodec/codec_list.c"
  COPYONLY
)
configure_file(
  "${FFMPEG_OVERLAY_SRC_DIR}/parser_list.c" "${FFMPEG_OVERLAY_BUILD_DIR}/libavcodec/parser_list.c"
  COPYONLY
)
configure_file(
  "${FFMPEG_OVERLAY_SRC_DIR}/bsf_list.c" "${FFMPEG_OVERLAY_BUILD_DIR}/libavcodec/bsf_list.c"
  COPYONLY
)

# Common defines for both libraries
set(FFMPEG_COMMON_DEFINES HAVE_AV_CONFIG_H _USE_MATH_DEFINES # For M_PI/etc
)

# Platform-specific include paths for atomics
if (WIN32)
  set(FFMPEG_ATOMICS_INCLUDE "${FFMPEG_DIR}/compat/atomics/win32")
else ()
  set(FFMPEG_ATOMICS_INCLUDE "${FFMPEG_DIR}/compat/atomics/gcc")
endif ()

#=============================================================================
# ARM64 setup for FFmpeg (NEON optimizations)
#=============================================================================
if (IS_ARM64)
  enable_language(ASM)
  set(CMAKE_ASM_FLAGS "${CMAKE_ASM_FLAGS} -march=armv8-a")
endif ()

# libavutil - FFmpeg utility library (must build first)
add_library(
  libavutil STATIC
  ${FFMPEG_DIR}/libavutil/adler32.c
  ${FFMPEG_DIR}/libavutil/aes.c
  ${FFMPEG_DIR}/libavutil/aes_ctr.c
  ${FFMPEG_DIR}/libavutil/audio_fifo.c
  ${FFMPEG_DIR}/libavutil/avstring.c
  ${FFMPEG_DIR}/libavutil/avsscanf.c
  ${FFMPEG_DIR}/libavutil/base64.c
  ${FFMPEG_DIR}/libavutil/blowfish.c
  ${FFMPEG_DIR}/libavutil/bprint.c
  ${FFMPEG_DIR}/libavutil/buffer.c
  ${FFMPEG_DIR}/libavutil/cast5.c
  ${FFMPEG_DIR}/libavutil/camellia.c
  ${FFMPEG_DIR}/libavutil/channel_layout.c
  ${FFMPEG_DIR}/libavutil/color_utils.c
  ${FFMPEG_DIR}/libavutil/cpu.c
  ${FFMPEG_DIR}/libavutil/crc.c
  ${FFMPEG_DIR}/libavutil/des.c
  ${FFMPEG_DIR}/libavutil/dict.c
  ${FFMPEG_DIR}/libavutil/display.c
  ${FFMPEG_DIR}/libavutil/dovi_meta.c
  ${FFMPEG_DIR}/libavutil/downmix_info.c
  ${FFMPEG_DIR}/libavutil/encryption_info.c
  ${FFMPEG_DIR}/libavutil/error.c
  ${FFMPEG_DIR}/libavutil/eval.c
  ${FFMPEG_DIR}/libavutil/fifo.c
  ${FFMPEG_DIR}/libavutil/file.c
  ${FFMPEG_DIR}/libavutil/file_open.c
  ${FFMPEG_DIR}/libavutil/float_dsp.c
  ${FFMPEG_DIR}/libavutil/fixed_dsp.c
  ${FFMPEG_DIR}/libavutil/frame.c
  ${FFMPEG_DIR}/libavutil/hash.c
  ${FFMPEG_DIR}/libavutil/hdr_dynamic_metadata.c
  ${FFMPEG_DIR}/libavutil/hmac.c
  ${FFMPEG_DIR}/libavutil/hwcontext.c
  ${FFMPEG_DIR}/libavutil/imgutils.c
  ${FFMPEG_DIR}/libavutil/integer.c
  ${FFMPEG_DIR}/libavutil/intmath.c
  ${FFMPEG_DIR}/libavutil/lfg.c
  ${FFMPEG_DIR}/libavutil/lls.c
  ${FFMPEG_DIR}/libavutil/log.c
  ${FFMPEG_DIR}/libavutil/log2_tab.c
  ${FFMPEG_DIR}/libavutil/mathematics.c
  ${FFMPEG_DIR}/libavutil/mastering_display_metadata.c
  ${FFMPEG_DIR}/libavutil/md5.c
  ${FFMPEG_DIR}/libavutil/mem.c
  ${FFMPEG_DIR}/libavutil/murmur3.c
  ${FFMPEG_DIR}/libavutil/opt.c
  ${FFMPEG_DIR}/libavutil/parseutils.c
  ${FFMPEG_DIR}/libavutil/pixdesc.c
  ${FFMPEG_DIR}/libavutil/pixelutils.c
  ${FFMPEG_DIR}/libavutil/random_seed.c
  ${FFMPEG_DIR}/libavutil/rational.c
  ${FFMPEG_DIR}/libavutil/reverse.c
  ${FFMPEG_DIR}/libavutil/rc4.c
  ${FFMPEG_DIR}/libavutil/ripemd.c
  ${FFMPEG_DIR}/libavutil/samplefmt.c
  ${FFMPEG_DIR}/libavutil/sha.c
  ${FFMPEG_DIR}/libavutil/sha512.c
  ${FFMPEG_DIR}/libavutil/slicethread.c
  ${FFMPEG_DIR}/libavutil/spherical.c
  ${FFMPEG_DIR}/libavutil/stereo3d.c
  ${FFMPEG_DIR}/libavutil/threadmessage.c
  ${FFMPEG_DIR}/libavutil/time.c
  ${FFMPEG_DIR}/libavutil/timecode.c
  ${FFMPEG_DIR}/libavutil/tree.c
  ${FFMPEG_DIR}/libavutil/twofish.c
  ${FFMPEG_DIR}/libavutil/utils.c
  ${FFMPEG_DIR}/libavutil/xga_font_data.c
  ${FFMPEG_DIR}/libavutil/xtea.c
  ${FFMPEG_DIR}/libavutil/tea.c
  ${FFMPEG_DIR}/libavutil/tx.c
  ${FFMPEG_DIR}/libavutil/tx_float.c
  ${FFMPEG_DIR}/libavutil/tx_double.c
  ${FFMPEG_DIR}/libavutil/tx_int32.c
  ${FFMPEG_DIR}/libavutil/video_enc_params.c
  ${FFMPEG_DIR}/libavutil/film_grain_params.c
)

# Add x86 optimizations
if (IS_X86_64)
  target_sources(
    libavutil
    PRIVATE ${FFMPEG_DIR}/libavutil/x86/cpu.c ${FFMPEG_DIR}/libavutil/x86/fixed_dsp_init.c
            ${FFMPEG_DIR}/libavutil/x86/float_dsp_init.c
            ${FFMPEG_DIR}/libavutil/x86/imgutils_init.c ${FFMPEG_DIR}/libavutil/x86/lls_init.c
  )
endif ()

# ARM64 optimizations for libavutil
if (IS_ARM64)
  target_sources(
    libavutil
    PRIVATE ${FFMPEG_DIR}/libavutil/aarch64/cpu.c ${FFMPEG_DIR}/libavutil/aarch64/float_dsp_init.c
            ${FFMPEG_DIR}/libavutil/aarch64/float_dsp_neon.S
  )
  target_compile_definitions(libavutil PRIVATE HAVE_NEON=1 HAVE_ARMV8=1 HAVE_INLINE_ASM=1)
endif ()

target_include_directories(
  libavutil
  PUBLIC $<BUILD_INTERFACE:${FFMPEG_DIR}> $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE ${FFMPEG_ATOMICS_INCLUDE}
)
target_compile_definitions(libavutil PRIVATE ${FFMPEG_COMMON_DEFINES})
target_compile_options(libavutil PRIVATE -w) # Suppress warnings in third-party code
if (WIN32)
  target_link_libraries(libavutil PRIVATE bcrypt)
endif ()

# libavcodec - FFmpeg codec library (depends on libavutil)
add_library(
  libavcodec STATIC
  ${FFMPEG_DIR}/libavcodec/ac3_parser.c
  ${FFMPEG_DIR}/libavcodec/adts_parser.c
  ${FFMPEG_DIR}/libavcodec/allcodecs.c
  ${FFMPEG_DIR}/libavcodec/avcodec.c
  ${FFMPEG_DIR}/libavcodec/avdct.c
  ${FFMPEG_DIR}/libavcodec/avpacket.c
  ${FFMPEG_DIR}/libavcodec/avpicture.c
  ${FFMPEG_DIR}/libavcodec/bitstream.c
  ${FFMPEG_DIR}/libavcodec/bitstream_filter.c
  ${FFMPEG_DIR}/libavcodec/bitstream_filters.c
  ${FFMPEG_DIR}/libavcodec/bsf.c
  ${FFMPEG_DIR}/libavcodec/codec_desc.c
  ${FFMPEG_DIR}/libavcodec/codec_par.c
  ${FFMPEG_DIR}/libavcodec/d3d11va.c
  ${FFMPEG_DIR}/libavcodec/decode.c
  ${FFMPEG_DIR}/libavcodec/dirac.c
  ${FFMPEG_DIR}/libavcodec/dv_profile.c
  ${FFMPEG_DIR}/libavcodec/encode.c
  ${FFMPEG_DIR}/libavcodec/imgconvert.c
  ${FFMPEG_DIR}/libavcodec/jni.c
  ${FFMPEG_DIR}/libavcodec/mathtables.c
  ${FFMPEG_DIR}/libavcodec/mediacodec.c
  ${FFMPEG_DIR}/libavcodec/mpeg12framerate.c
  ${FFMPEG_DIR}/libavcodec/options.c
  ${FFMPEG_DIR}/libavcodec/parser.c
  ${FFMPEG_DIR}/libavcodec/parsers.c
  ${FFMPEG_DIR}/libavcodec/profiles.c
  ${FFMPEG_DIR}/libavcodec/qsv_api.c
  ${FFMPEG_DIR}/libavcodec/raw.c
  ${FFMPEG_DIR}/libavcodec/utils.c
  ${FFMPEG_DIR}/libavcodec/vorbis_parser.c
  ${FFMPEG_DIR}/libavcodec/xiph.c
  ${FFMPEG_DIR}/libavcodec/faandct.c
  ${FFMPEG_DIR}/libavcodec/faanidct.c
  ${FFMPEG_DIR}/libavcodec/fdctdsp.c
  ${FFMPEG_DIR}/libavcodec/jfdctfst.c
  ${FFMPEG_DIR}/libavcodec/jfdctint.c
  ${FFMPEG_DIR}/libavcodec/idctdsp.c
  ${FFMPEG_DIR}/libavcodec/simple_idct.c
  ${FFMPEG_DIR}/libavcodec/jrevdct.c
  ${FFMPEG_DIR}/libavcodec/mdct_float.c
  ${FFMPEG_DIR}/libavcodec/mdct_fixed_32.c
  ${FFMPEG_DIR}/libavcodec/sinewin.c
  ${FFMPEG_DIR}/libavcodec/wma_freqs.c
  ${FFMPEG_DIR}/libavcodec/wmaprodec.c
  ${FFMPEG_DIR}/libavcodec/wmadec.c
  ${FFMPEG_DIR}/libavcodec/wma.c
  ${FFMPEG_DIR}/libavcodec/wma_common.c
  ${FFMPEG_DIR}/libavcodec/mpegaudio.c
  ${FFMPEG_DIR}/libavcodec/mpegaudiodata.c
  ${FFMPEG_DIR}/libavcodec/mpegaudiodecheader.c
  ${FFMPEG_DIR}/libavcodec/mpegaudiodec_common.c
  ${FFMPEG_DIR}/libavcodec/mpegaudiodec_float.c
  ${FFMPEG_DIR}/libavcodec/mpegaudiodec_fixed.c
  ${FFMPEG_DIR}/libavcodec/mpegaudiodsp.c
  ${FFMPEG_DIR}/libavcodec/mpegaudiodsp_data.c
  ${FFMPEG_DIR}/libavcodec/mpegaudiodsp_float.c
  ${FFMPEG_DIR}/libavcodec/mpegaudiodsp_fixed.c
  ${FFMPEG_DIR}/libavcodec/mpegaudio_parser.c
  ${FFMPEG_DIR}/libavcodec/dct.c
  ${FFMPEG_DIR}/libavcodec/dct32_float.c
  ${FFMPEG_DIR}/libavcodec/dct32_fixed.c
  ${FFMPEG_DIR}/libavcodec/rdft.c
  ${FFMPEG_DIR}/libavcodec/aactab.c
  ${FFMPEG_DIR}/libavcodec/null_bsf.c
  ${FFMPEG_DIR}/libavcodec/pthread.c
  ${FFMPEG_DIR}/libavcodec/pthread_slice.c
  ${FFMPEG_DIR}/libavcodec/pthread_frame.c
  ${FFMPEG_DIR}/libavcodec/avfft.c
  ${FFMPEG_DIR}/libavcodec/fft_float.c
  ${FFMPEG_DIR}/libavcodec/fft_fixed_32.c
  ${FFMPEG_DIR}/libavcodec/fft_init_table.c
)

# Windows-specific source
if (WIN32)
  target_sources(libavcodec PRIVATE ${FFMPEG_DIR}/libavcodec/file_open.c)
endif ()

# Add x86 optimizations
if (IS_X86_64)
  target_sources(
    libavcodec
    PRIVATE ${FFMPEG_DIR}/libavcodec/x86/constants.c
            ${FFMPEG_DIR}/libavcodec/x86/fdctdsp_init.c
            ${FFMPEG_DIR}/libavcodec/x86/fft_init.c
            ${FFMPEG_DIR}/libavcodec/x86/idctdsp_init.c
            ${FFMPEG_DIR}/libavcodec/x86/fdct.c
            ${FFMPEG_DIR}/libavcodec/x86/mpegaudiodsp.c
            ${FFMPEG_DIR}/libavcodec/x86/dct_init.c
  )
endif ()

# ARM64 optimizations for libavcodec
if (IS_ARM64)
  target_sources(
    libavcodec
    PRIVATE ${FFMPEG_DIR}/libavcodec/aarch64/fft_init_aarch64.c
            ${FFMPEG_DIR}/libavcodec/aarch64/fft_neon.S
            ${FFMPEG_DIR}/libavcodec/aarch64/mdct_neon.S
            ${FFMPEG_DIR}/libavcodec/aarch64/simple_idct_neon.S
            ${FFMPEG_DIR}/libavcodec/aarch64/videodsp.S
            ${FFMPEG_DIR}/libavcodec/aarch64/neon.S
            ${FFMPEG_DIR}/libavcodec/aarch64/mpegaudiodsp_init.c
            ${FFMPEG_DIR}/libavcodec/aarch64/mpegaudiodsp_neon.S
  )
  target_compile_definitions(libavcodec PRIVATE HAVE_NEON=1 HAVE_ARMV8=1 HAVE_INLINE_ASM=1)
endif ()

target_include_directories(libavcodec BEFORE PRIVATE "${FFMPEG_OVERLAY_BUILD_DIR}")

target_include_directories(
  libavcodec
  PUBLIC $<BUILD_INTERFACE:${FFMPEG_DIR}> $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE ${FFMPEG_ATOMICS_INCLUDE}
)
target_compile_definitions(libavcodec PRIVATE ${FFMPEG_COMMON_DEFINES})
target_compile_options(libavcodec PRIVATE -w) # Suppress warnings in third-party code
target_link_libraries(libavcodec PUBLIC libavutil)
if (WIN32)
  target_link_libraries(libavcodec PRIVATE bcrypt)
endif ()

# Hidden visibility is required on aarch64. The NEON .S files use ADRP/ADD
# PC-relative addressing (movrel) for symbols like ff_cos_*, which the linker
# only accepts against locally bound symbols when emitting a shared object.
set_target_properties(
  libavutil libavcodec
  PROPERTIES C_VISIBILITY_PRESET hidden
             VISIBILITY_INLINES_HIDDEN ON
             FOLDER "thirdparty/FFmpeg"
)
