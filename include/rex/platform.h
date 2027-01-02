/**
 * @file        platform.h
 * @brief       Platform flags, packing macros and export markers
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's xenia/base/platform.h (Ben Vanik, 2020).
 */

#pragma once

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(TARGET_OS_MAC) && TARGET_OS_MAC
#define REX_PLATFORM_MAC 1
#elif defined(WIN32) || defined(_WIN32)
#define REX_PLATFORM_WIN32 1
#elif defined(__ANDROID__)
#define REX_PLATFORM_ANDROID 1
#define REX_PLATFORM_LINUX 1
#elif defined(__gnu_linux__)
#define REX_PLATFORM_GNU_LINUX 1
#define REX_PLATFORM_LINUX 1
#else
#error Unsupported target OS.
#endif

/**
 * Each REX_PLATFORM_ flag not set above is 0, so it works in preprocessor conditions and
 * static_assert.
 */
#ifndef REX_PLATFORM_MAC
#define REX_PLATFORM_MAC 0
#endif
#ifndef REX_PLATFORM_WIN32
#define REX_PLATFORM_WIN32 0
#endif
#ifndef REX_PLATFORM_ANDROID
#define REX_PLATFORM_ANDROID 0
#endif
#ifndef REX_PLATFORM_GNU_LINUX
#define REX_PLATFORM_GNU_LINUX 0
#endif
#ifndef REX_PLATFORM_LINUX
#define REX_PLATFORM_LINUX 0
#endif

#if defined(__GNUC__) && !defined(__clang__)
#define REX_COMPILER_GNUC 1
#endif

#if defined(_M_AMD64) || defined(__amd64__)
#define REX_ARCH_AMD64 1
#elif defined(_M_ARM64) || defined(__aarch64__)
#define REX_ARCH_ARM64 1
#elif defined(_M_IX86) || defined(__i386__) || defined(_M_ARM) || defined(__arm__)
#error ReX is not supported on 32 bit platforms.
#endif

#if REX_PLATFORM_WIN32
#include <intrin.h>
#endif  // REX_PLATFORM_WIN32

#if REX_PLATFORM_MAC
#include <libkern/OSByteOrder.h>
#endif  // REX_PLATFORM_MAC

#include <bit>
#include <cstdint>

/**
 * Wraps a declaration in 1 byte packing.
 *
 * @code
 * REX_DETAIL_PACKED_SCOPE(struct Header { u8 tag; u32 size; })
 * @endcode
 */
// NOLINTBEGIN(bugprone-macro-parentheses): body is a whole declaration
#define REX_DETAIL_PACKED_SCOPE(body) \
  _Pragma("pack(push, 1)") body;      \
  _Pragma("pack(pop)");
// NOLINTEND(bugprone-macro-parentheses)

/**
 * Declares a struct with 1 byte packing.
 *
 * @param name An identifier, pasted after struct.
 * @param value Braced member list.
 *
 * @code
 * REX_PACKED_STRUCT(Header, {
 *   u8 tag;
 *   u32 size;
 * })
 * @endcode
 */
#define REX_PACKED_STRUCT(name, value) REX_DETAIL_PACKED_SCOPE(struct name value)
/**
 * Declares an unnamed struct with 1 byte packing.
 *
 * @param value Braced member list.
 *
 * @code
 * REX_PACKED_STRUCT_ANONYMOUS({
 *   u8 tag;
 *   u32 size;
 * })
 * @endcode
 */
#define REX_PACKED_STRUCT_ANONYMOUS(value) REX_DETAIL_PACKED_SCOPE(struct value)
/**
 * Declares a union with 1 byte packing.
 *
 * @param value Braced member list.
 *
 * @code
 * REX_PACKED_UNION(Word, {
 *   u32 value;
 *   u8 bytes[4];
 * })
 * @endcode
 */
#define REX_PACKED_UNION(name, value) REX_DETAIL_PACKED_SCOPE(union name value)

/**
 * Turns the argument into a string literal without expanding it first.
 *
 * @code
 * REX_XSTRINGIFY(__LINE__)
 * @endcode
 */
#define REX_XSTRINGIFY(x) #x
/**
 * Expands the argument, then turns it into a string literal.
 *
 * @code
 * REX_STRINGIFY(__LINE__)
 * @endcode
 */
#define REX_STRINGIFY(x) REX_XSTRINGIFY(x)

/** Makes a return statement a guaranteed tail call where the compiler supports it. */
#if defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::musttail)
#define REX_MUSTTAIL [[clang::musttail]]
#endif
#endif
#ifndef REX_MUSTTAIL
#define REX_MUSTTAIL
#endif

/**
 * Makes the compiler reject an export macro on a class or a variable.
 *
 * @code
 * #define REX_API __attribute__((visibility("default"))) REX_DETAIL_FUNCTION_ONLY
 * @endcode
 */
#define REX_DETAIL_FUNCTION_ONLY __attribute__((no_speculative_load_hardening))

/**
 * Marks a function that rexbase exports.
 *
 * @code
 * REX_API void BreakIntoDebugger();
 * @endcode
 */
#if REX_PLATFORM_WIN32
#if defined(REX_BUILDING_BASE)
#define REX_API __declspec(dllexport) REX_DETAIL_FUNCTION_ONLY
#else
#define REX_API __declspec(dllimport) REX_DETAIL_FUNCTION_ONLY
#endif
#else
#define REX_API __attribute__((visibility("default"))) REX_DETAIL_FUNCTION_ONLY
#endif

/**
 * Marks a function that rexppc exports.
 *
 * @code
 * REX_PPC_API void AttachMMIO(MMIOBlock block, const MMIOHandler& handler);
 * @endcode
 */
#if REX_PLATFORM_WIN32
#if defined(REX_BUILDING_PPC)
#define REX_PPC_API __declspec(dllexport) REX_DETAIL_FUNCTION_ONLY
#else
#define REX_PPC_API __declspec(dllimport) REX_DETAIL_FUNCTION_ONLY
#endif
#else
#define REX_PPC_API __attribute__((visibility("default"))) REX_DETAIL_FUNCTION_ONLY
#endif

/**
 * Marks a function that rexhid exports.
 *
 * @code
 * REX_HID_API std::span<const VirtualKey> GetBindableKeys();
 * @endcode
 */
#if REX_PLATFORM_WIN32
#if defined(REX_BUILDING_HID)
#define REX_HID_API __declspec(dllexport) REX_DETAIL_FUNCTION_ONLY
#else
#define REX_HID_API __declspec(dllimport) REX_DETAIL_FUNCTION_ONLY
#endif
#else
#define REX_HID_API __attribute__((visibility("default"))) REX_DETAIL_FUNCTION_ONLY
#endif

/**
 * Marks a function that rexui exports.
 *
 * @code
 * REX_UI_API void ApplyDefaultStyle(ImGuiStyle& imgui_style, const Palette& palette,
 *                                  const Metrics& metrics);
 * @endcode
 */
#if REX_PLATFORM_WIN32
#if defined(REX_BUILDING_UI)
#define REX_UI_API __declspec(dllexport) REX_DETAIL_FUNCTION_ONLY
#else
#define REX_UI_API __declspec(dllimport) REX_DETAIL_FUNCTION_ONLY
#endif
#else
#define REX_UI_API __attribute__((visibility("default"))) REX_DETAIL_FUNCTION_ONLY
#endif

/**
 * Marks a function that rexapp exports.
 *
 * @code
 * REX_APP_API void RequestReload();
 * @endcode
 */
#if REX_PLATFORM_WIN32
#if defined(REX_BUILDING_APP)
#define REX_APP_API __declspec(dllexport) REX_DETAIL_FUNCTION_ONLY
#else
#define REX_APP_API __declspec(dllimport) REX_DETAIL_FUNCTION_ONLY
#endif
#else
#define REX_APP_API __attribute__((visibility("default"))) REX_DETAIL_FUNCTION_ONLY
#endif

/**
 * Marks a function that rexkernel exports.
 *
 * @code
 * REX_KERNEL_API std::span<const ExportEntry> Exports(ExportModule module);
 * @endcode
 */
#if REX_PLATFORM_WIN32
#if defined(REX_BUILDING_KERNEL)
#define REX_KERNEL_API __declspec(dllexport) REX_DETAIL_FUNCTION_ONLY
#else
#define REX_KERNEL_API __declspec(dllimport) REX_DETAIL_FUNCTION_ONLY
#endif
#else
#define REX_KERNEL_API __attribute__((visibility("default"))) REX_DETAIL_FUNCTION_ONLY
#endif

/**
 * Marks a function that rexxam exports.
 *
 * @code
 * REX_XAM_API void RegisterApp(std::unique_ptr<XAMAppBase> app);
 * @endcode
 */
#if REX_PLATFORM_WIN32
#if defined(REX_BUILDING_XAM)
#define REX_XAM_API __declspec(dllexport) REX_DETAIL_FUNCTION_ONLY
#else
#define REX_XAM_API __declspec(dllimport) REX_DETAIL_FUNCTION_ONLY
#endif
#else
#define REX_XAM_API __attribute__((visibility("default"))) REX_DETAIL_FUNCTION_ONLY
#endif

/**
 * Marks a function that rexgpu-xd3d exports.
 *
 * @code
 * REX_GPU_XD3D_API RenderDevice* GetTitleRenderDevice();
 * @endcode
 */
#if REX_PLATFORM_WIN32
#if defined(REX_BUILDING_GPU_XD3D)
#define REX_GPU_XD3D_API __declspec(dllexport) REX_DETAIL_FUNCTION_ONLY
#else
#define REX_GPU_XD3D_API __declspec(dllimport) REX_DETAIL_FUNCTION_ONLY
#endif
#else
#define REX_GPU_XD3D_API __attribute__((visibility("default"))) REX_DETAIL_FUNCTION_ONLY
#endif

/**
 * Exports the type information of a class with virtual functions, or of one that is thrown, for
 * use in other libraries. The functions of the class need their own export macro.
 *
 * @code
 * class REX_EXPORT_TYPE_INFO RenderDevice : public kernel::xd3d::DeviceBase {
 * @endcode
 */
#if REX_PLATFORM_WIN32
#define REX_EXPORT_TYPE_INFO
#else
#define REX_EXPORT_TYPE_INFO __attribute__((type_visibility("default")))
#endif

/**
 * Marks a translation entry point definition for export. It expands to nothing outside rexkernel,
 * so a hook a consumer defines stays local to it.
 *
 * @code
 * extern "C" REX_DETAIL_ENTRY_EXPORT REX_FUNC(__imp__NtClose) {}
 * @endcode
 */
#if defined(REX_BUILDING_KERNEL)
#define REX_DETAIL_ENTRY_EXPORT REX_KERNEL_API
#else
#define REX_DETAIL_ENTRY_EXPORT
#endif

/**
 * Marks a C symbol that a module binary exports, such as the entry points REX_DECLARE_MODULE
 * generates.
 *
 * @code
 * extern "C" REX_DETAIL_EXPORT void rexmod_test_set_sink(ReXModTestSink sink);
 * @endcode
 */
#if REX_PLATFORM_WIN32
#define REX_DETAIL_EXPORT __declspec(dllexport)
#else
#define REX_DETAIL_EXPORT __attribute__((visibility("default")))
#endif

namespace rex::platform {

inline constexpr bool kWindows = REX_PLATFORM_WIN32;
inline constexpr bool kLinux = REX_PLATFORM_LINUX;
inline constexpr bool kMac = REX_PLATFORM_MAC;
inline constexpr bool kPosix = kLinux || kMac;

#if REX_PLATFORM_WIN32
inline constexpr char kPathSeparator = '\\';
#else
inline constexpr char kPathSeparator = '/';
#endif  // REX_PLATFORM_WIN32

}  // namespace rex::platform
