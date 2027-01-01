/**
 * @file        ppc/hook.h
 * @brief       Hook macros and typed hooks that wrap a recompiled function
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <cstring>
#include <format>
#include <tuple>
#include <type_traits>
#include <cstddef>
#include <string>
#include <utility>

#include <rex/memory/mapped_ptr.h>
#include <rex/platform.h>
#include <rex/platform/thread.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/ppc/call.h>
#include <rex/types.h>
#include <rex/assert.h>
#include <rex/ppc/image.h>
#include <rex/utility.h>

#if __has_include("rex_variants.h")
#include "rex_variants.h"
#endif

/**
 * Stringizes a name after macro expansion, as a hook macro that forwards its name does.
 *
 * @param name The name.
 *
 * @code
 * REX_DETAIL_EXPAND_TEXT(__imp__CloseHandle)
 * @endcode
 */
#define REX_DETAIL_EXPAND_TEXT(name) #name

/**
 * Defines the function a hook macro expands to for a kernel export. Every variant shares the
 * export, and it keeps the plain symbol.
 *
 * @param name The export symbol.
 *
 * @code
 * REX_DETAIL_EXPORT_DEFINE(__imp__CloseHandle) { ctx.r3.u64 = 0; }
 * @endcode
 */
#define REX_DETAIL_EXPORT_DEFINE(name) extern "C" REX_DETAIL_ENTRY_EXPORT REX_FUNC(name)

#ifdef REX_VARIANTS

/**
 * Lists the variant names as a trailing list for REX_DETAIL_HOOK_EACH.
 *
 * @param v The variant name.
 *
 * @code
 * REX_VARIANTS(REX_DETAIL_HOOK_LIST)
 * @endcode
 */
#define REX_DETAIL_HOOK_LIST(v) , v

/**
 * Calls a macro for each of up to 8 variant names.
 *
 * @param M The macro, called as M(name, variant).
 * @param name The function name.
 * @param first The empty entry that REX_DETAIL_HOOK_LIST leaves in front.
 *
 * @code
 * REX_DETAIL_HOOK_EACH(Macro, ExampleFunction, , global, asia)
 * @endcode
 */
#define REX_DETAIL_HOOK_EACH(M, name, first, ...)                                                 \
  REX_DETAIL_HOOK_SELECT(__VA_ARGS__, REX_DETAIL_HOOK_E8, REX_DETAIL_HOOK_E7, REX_DETAIL_HOOK_E6, \
                         REX_DETAIL_HOOK_E5, REX_DETAIL_HOOK_E4, REX_DETAIL_HOOK_E3,              \
                         REX_DETAIL_HOOK_E2, REX_DETAIL_HOOK_E1, )(M, name, __VA_ARGS__)

/**
 * Picks the macro that matches the count of variant names.
 *
 * @param _1 The first of up to 8 variant names, and the following parameters hold the rest.
 * @param NAME The macro that matches the count of variant names.
 *
 * @code
 * REX_DETAIL_HOOK_SELECT(a, b, REX_DETAIL_HOOK_E8, REX_DETAIL_HOOK_E7, REX_DETAIL_HOOK_E6,
 * REX_DETAIL_HOOK_E5, REX_DETAIL_HOOK_E4, REX_DETAIL_HOOK_E3, REX_DETAIL_HOOK_E2,
 * REX_DETAIL_HOOK_E1, )
 * @endcode
 */
#define REX_DETAIL_HOOK_SELECT(_1, _2, _3, _4, _5, _6, _7, _8, NAME, ...) NAME

/**
 * Calls a macro for the first variant name and for the rest. REX_DETAIL_HOOK_E1, E2, E3, E4, E5,
 * E6, E7 and E8 take one to eight variant names, the suffix being the count.
 *
 * @param M The macro, called as M(n, a).
 * @param n The function name.
 * @param a The variant name.
 *
 * @code
 * REX_DETAIL_HOOK_E2(Macro, ExampleFunction, global, asia)
 * @endcode
 */
#define REX_DETAIL_HOOK_E1(M, n, a) M(n, a)
#define REX_DETAIL_HOOK_E2(M, n, a, ...) M(n, a) REX_DETAIL_HOOK_E1(M, n, __VA_ARGS__)
#define REX_DETAIL_HOOK_E3(M, n, a, ...) M(n, a) REX_DETAIL_HOOK_E2(M, n, __VA_ARGS__)
#define REX_DETAIL_HOOK_E4(M, n, a, ...) M(n, a) REX_DETAIL_HOOK_E3(M, n, __VA_ARGS__)
#define REX_DETAIL_HOOK_E5(M, n, a, ...) M(n, a) REX_DETAIL_HOOK_E4(M, n, __VA_ARGS__)
#define REX_DETAIL_HOOK_E6(M, n, a, ...) M(n, a) REX_DETAIL_HOOK_E5(M, n, __VA_ARGS__)
#define REX_DETAIL_HOOK_E7(M, n, a, ...) M(n, a) REX_DETAIL_HOOK_E6(M, n, __VA_ARGS__)
#define REX_DETAIL_HOOK_E8(M, n, a, ...) M(n, a) REX_DETAIL_HOOK_E7(M, n, __VA_ARGS__)

/**
 * Passes the expanded variant list on to REX_DETAIL_HOOK_EACH.
 *
 * @param M The macro, called as M(name, variant).
 * @param name The function name.
 * @param ... The empty entry that REX_DETAIL_HOOK_LIST leaves in front, then the variant names.
 *
 * @code
 * REX_DETAIL_HOOK_EACH_OF(Macro, ExampleFunction, , global, asia)
 * @endcode
 */
#define REX_DETAIL_HOOK_EACH_OF(M, name, ...) REX_DETAIL_HOOK_EACH(M, name, __VA_ARGS__)

/**
 * Keeps the link reference of a hook alias. ELF section collection removes an unreferenced static
 * unless it is retained.
 *
 * @code
 * [[maybe_unused]] REX_DETAIL_HOOK_KEEP static const u8* const guard = &marker;
 * @endcode
 */
#if defined(__ELF__)
#define REX_DETAIL_HOOK_KEEP __attribute__((used, retain))
#else
#define REX_DETAIL_HOOK_KEEP __attribute__((used))
#endif

#if defined(__APPLE__)

/**
 * Defines the function that the symbol of one variant resolves to. Mach-O has no alias. The
 * function jumps to the body. It refers to the marker that a tree emits for each function with a
 * name in its function table. A variant without that name fails to link.
 *
 * @param name The function name the hook replaces.
 * @param v The variant name.
 *
 * @code
 * REX_DETAIL_HOOK_ALIAS(ExampleFunction, global)
 * @endcode
 */
#define REX_DETAIL_HOOK_ALIAS(name, v)                                                      \
  extern "C" u8 rex_named_##v##_##name;                                                     \
  [[maybe_unused]] REX_DETAIL_HOOK_KEEP static const u8* const rex_hook_link_##v##_##name = \
      &rex_named_##v##_##name;                                                              \
  extern "C" __attribute__((visibility("hidden"))) REX_FUNC(name##_rex_hook);               \
  extern "C" REX_DETAIL_ENTRY_EXPORT REX_FUNC(v##_##name) {                                 \
    REX_MUSTTAIL return name##_rex_hook(ctx, base);                                         \
  }
#else

/**
 * Defines the strong alias of the body for one variant. It refers to the marker that a tree emits
 * for each function with a name in its function table. A variant without that name fails to link.
 *
 * @param name The function name the hook replaces.
 * @param v The variant name.
 *
 * @code
 * REX_DETAIL_HOOK_ALIAS(ExampleFunction, global)
 * @endcode
 */
#define REX_DETAIL_HOOK_ALIAS(name, v)                                                      \
  extern "C" u8 rex_named_##v##_##name;                                                     \
  [[maybe_unused]] REX_DETAIL_HOOK_KEEP static const u8* const rex_hook_link_##v##_##name = \
      &rex_named_##v##_##name;                                                              \
  extern "C" REX_DETAIL_ENTRY_EXPORT __attribute__((alias(#name "_rex_hook"))) REX_FUNC(v##_##name)
#endif

/**
 * Defines the aliases of a hook body, one for each variant, in front of the body.
 *
 * @param name The function name the hook replaces.
 *
 * @code
 * REX_DETAIL_HOOK_ALIASES(ExampleFunction)
 * @endcode
 */
#define REX_DETAIL_HOOK_ALIASES(name) \
  REX_DETAIL_HOOK_EACH_OF(REX_DETAIL_HOOK_ALIAS_ONE, name, REX_VARIANTS(REX_DETAIL_HOOK_LIST))

/**
 * Defines the alias of one variant and ends it as a statement where the alias is a declaration.
 *
 * @param name The function name the hook replaces.
 * @param v The variant name.
 *
 * @code
 * REX_DETAIL_HOOK_ALIAS_ONE(ExampleFunction, global)
 * @endcode
 */
#if defined(__APPLE__)
#define REX_DETAIL_HOOK_ALIAS_ONE(name, v) REX_DETAIL_HOOK_ALIAS(name, v)
#else
#define REX_DETAIL_HOOK_ALIAS_ONE(name, v) REX_DETAIL_HOOK_ALIAS(name, v);
#endif

/**
 * Defines the function a hook macro expands to. The body has a private name, and one alias of it
 * is defined for each variant.
 *
 * @param name The function name the hook replaces.
 *
 * @code
 * REX_DETAIL_HOOK_DEFINE(ExampleFunction) { ctx.r3.u64 = 0; }
 * @endcode
 */
#define REX_DETAIL_HOOK_DEFINE(name) \
  REX_DETAIL_HOOK_ALIASES(name)      \
  extern "C" __attribute__((visibility("hidden"))) REX_FUNC(name##_rex_hook)

/**
 * Declares the plain function that a detour passes to its debug check.
 *
 * @param name The function name the hook replaces.
 *
 * @code
 * REX_DETAIL_DETOUR_HOST(ExampleFunction)
 * @endcode
 */
#define REX_DETAIL_DETOUR_HOST(name) REX_EXTERN(name);

#else

#define REX_DETAIL_HOOK_DEFINE(name) extern "C" REX_DETAIL_ENTRY_EXPORT REX_FUNC(name)
#define REX_DETAIL_DETOUR_HOST(name)

#endif

/**
 * Defines the body of a hook that calls a native function.
 *
 * @param define The macro that defines the function.
 * @param subroutine The recompiled function symbol.
 * @param function The native function the hook calls.
 * @param text The name as a string literal, stringized by the caller.
 *
 * @code
 * REX_DETAIL_HOOK_BODY(REX_DETAIL_HOOK_DEFINE, ExampleFunction, ExampleHook, "ExampleFunction");
 * @endcode
 */
#ifdef REXGLUE_ENABLE_PROFILING
#include <tracy/Tracy.hpp>
#define REX_DETAIL_HOOK_BODY(define, subroutine, function, text) \
  define(subroutine) {                                           \
    ZoneNamedN(___tracy_hook_zone, text, TracyIsStarted);        \
    rex::ppc::GuestToHostThunk<function>(ctx, base);             \
  }
#else
#define REX_DETAIL_HOOK_BODY(define, subroutine, function, text) \
  define(subroutine) {                                           \
    rex::ppc::GuestToHostThunk<function>(ctx, base);             \
  }
#endif

/**
 * Hooks a recompiled function with a native C++ function that takes plain types.
 *
 * @param subroutine The recompiled function symbol.
 * @param function The native function the hook calls.
 *
 * @code
 * REX_HOOK(ExampleFunction, ExampleHook);
 * @endcode
 */
#define REX_HOOK(subroutine, function) \
  REX_DETAIL_HOOK_BODY(REX_DETAIL_HOOK_DEFINE, subroutine, function, #subroutine)

/**
 * Defines a raw hook with access to ctx and base.
 *
 * @param name The recompiled function symbol.
 *
 * @code
 * REX_HOOK_RAW(ExampleFunction) {
 *   ctx.r3.u64 = 0;
 * }
 * @endcode
 */
#define REX_HOOK_RAW(name) REX_DETAIL_HOOK_DEFINE(name)

/**
 * Defines the body of a stub that logs a warning on the first call and at Dev level on later
 * calls.
 *
 * @param define The macro that defines the function.
 * @param subroutine The recompiled function symbol.
 * @param text The name as a string literal, stringized by the caller.
 *
 * @code
 * REX_DETAIL_STUB_BODY(REX_DETAIL_HOOK_DEFINE, ExampleFunction, "ExampleFunction");
 * @endcode
 */
#define REX_DETAIL_STUB_BODY(define, subroutine, text)                        \
  define(subroutine) {                                                        \
    static constinit ::std::atomic_flag rex_stub_seen_;                       \
    ::rex::log::detail::WriteStub(::rex::log::cpu, rex_stub_seen_, text, {}); \
  }

/**
 * Defines a stub that logs a warning on the first call and at Dev level on later calls.
 *
 * @param subroutine The recompiled function symbol.
 *
 * @code
 * REX_STUB(ExampleFunction);
 * @endcode
 */
#define REX_STUB(subroutine) REX_DETAIL_STUB_BODY(REX_DETAIL_HOOK_DEFINE, subroutine, #subroutine)

/**
 * Defines the body of a stub that logs a message on the first call and at Dev level on later
 * calls.
 *
 * @param define The macro that defines the function.
 * @param subroutine The recompiled function symbol.
 * @param msg The message logged with the stub.
 * @param text The name as a string literal, stringized by the caller.
 *
 * @code
 * REX_DETAIL_STUB_LOG_BODY(REX_DETAIL_HOOK_DEFINE, ExampleFunction, "skips the save",
 * "ExampleFunction");
 * @endcode
 */
#define REX_DETAIL_STUB_LOG_BODY(define, subroutine, msg, text)                \
  define(subroutine) {                                                         \
    static constinit ::std::atomic_flag rex_stub_seen_;                        \
    ::rex::log::detail::WriteStub(::rex::log::cpu, rex_stub_seen_, text, msg); \
  }

/**
 * Defines a stub that logs a message on the first call and at Dev level on later calls.
 *
 * @param subroutine The recompiled function symbol.
 * @param msg The message logged with the stub.
 *
 * @code
 * REX_STUB_LOG(ExampleFunction, "skips the save");
 * @endcode
 */
#define REX_STUB_LOG(subroutine, msg) \
  REX_DETAIL_STUB_LOG_BODY(REX_DETAIL_HOOK_DEFINE, subroutine, msg, #subroutine)

/**
 * Defines the body of a stub that returns a fixed value in r3 and logs it like REX_STUB.
 *
 * @param define The macro that defines the function.
 * @param subroutine The recompiled function symbol.
 * @param value The value returned in r3.
 * @param text The name as a string literal, stringized by the caller.
 *
 * @code
 * REX_DETAIL_STUB_RETURN_BODY(REX_DETAIL_HOOK_DEFINE, ExampleFunction, 0, "ExampleFunction");
 * @endcode
 */
#define REX_DETAIL_STUB_RETURN_BODY(define, subroutine, value, text)              \
  define(subroutine) {                                                            \
    static constinit ::std::atomic_flag rex_stub_seen_;                           \
    const auto rex_stub_value_ = (value);                                         \
    ::rex::log::detail::WriteStubValue(::rex::log::cpu, rex_stub_seen_, text,     \
                                       static_cast<::rex::u32>(rex_stub_value_)); \
    ctx.r3.u64 = rex_stub_value_;                                                 \
  }

/**
 * Defines a stub that returns a fixed value in r3 and logs it like REX_STUB.
 *
 * @param subroutine The recompiled function symbol.
 * @param value The value returned in r3.
 *
 * @code
 * REX_STUB_RETURN(ExampleFunction, 0);
 * @endcode
 */
#define REX_STUB_RETURN(subroutine, value) \
  REX_DETAIL_STUB_RETURN_BODY(REX_DETAIL_HOOK_DEFINE, subroutine, value, #subroutine)

/**
 * Defines a hook whose symbol a kernel export table links against.
 *
 * @param name The hook symbol.
 * @param function The host function the hook wraps.
 *
 * @code
 * REX_EXPORT(__imp__CloseHandle, rex::xam::CloseHandle_shim)
 * @endcode
 */
#define REX_EXPORT(name, function) \
  REX_DETAIL_HOOK_BODY(REX_DETAIL_EXPORT_DEFINE, name, function, REX_DETAIL_EXPAND_TEXT(name))

/**
 * Defines a stub whose symbol a kernel export table links against.
 *
 * @param name The hook symbol.
 *
 * @code
 * REX_EXPORT_STUB(__imp__AniBlockOnAnimation);
 * @endcode
 */
#define REX_EXPORT_STUB(name) \
  REX_DETAIL_STUB_BODY(REX_DETAIL_EXPORT_DEFINE, name, REX_DETAIL_EXPAND_TEXT(name))

/**
 * Defines a stub that returns a fixed value and whose symbol a kernel export table links against.
 *
 * @param name The hook symbol.
 * @param value The value returned in r3.
 *
 * @code
 * REX_EXPORT_STUB_RETURN(__imp__DmRegisterCommandProcessorEx, 0);
 * @endcode
 */
#define REX_EXPORT_STUB_RETURN(name, value) \
  REX_DETAIL_STUB_RETURN_BODY(REX_DETAIL_EXPORT_DEFINE, name, value, REX_DETAIL_EXPAND_TEXT(name))

/**
 * Declares a typed callable import of a recompiled function, with internal linkage so it cannot
 * collide with the generated weak alias on ELF.
 *
 * @param symbol The exact linker symbol to reference.
 * @param callable The name of the typed callable variable.
 * @param sig The function signature, such as u32(u32, u32).
 *
 * @code
 * REX_IMPORT(ExampleFunction, example_function, u32(u32, u32));
 * @endcode
 */
// NOLINTBEGIN(bugprone-macro-parentheses): callable is a declared name
#define REX_IMPORT(symbol, callable, sig)                          \
  REX_EXTERN(symbol);                                              \
  [[maybe_unused]] static rex::ppc::ImportFunction<sig> callable { \
    symbol                                                         \
  }
// NOLINTEND(bugprone-macro-parentheses)

namespace rex::ppc {

namespace detail {

/** The state of one running detour, linked to the detour it interrupted on the same thread. */
struct DetourFrame {
  PPCContext* ctx;
  u8* base;
  u32 entry_r1;
  u64 entry_lr;
  bool ran_original;     /**< Set once the body has run the original. */
  DetourFrame* previous; /**< The detour this one interrupted, null for the outermost. */
};

/**
 * Reports the first register a detour body changed that the image keeps in a local. Warns once per
 * flag.
 *
 * @param flags The codegen flags of the running image.
 * @param at_entry The context at detour entry.
 * @param at_exit The context at detour exit.
 * @param warned The flag that limits the warning to once.
 * @return The name of the first changed register, empty when none changed.
 */
REX_PPC_API std::string CheckDetourLocalWrites(const char* name, const PPCCodegenFlags& flags,
                                               const PPCContext& at_entry,
                                               const PPCContext& at_exit, std::atomic_flag& warned);

/**
 * Runs CheckDetourLocalWrites with the codegen flags of the runtime bound to the calling thread.
 * Does nothing when no runtime is bound.
 *
 * @param at_entry The context at detour entry.
 * @param at_exit The context at detour exit.
 * @param warned The flag that limits the warning to once.
 */
REX_PPC_API void CheckBoundDetourLocalWrites(const char* name, const PPCContext& at_entry,
                                             const PPCContext& at_exit, std::atomic_flag& warned);

/**
 * Warns when a function reads an argument register that a detour did not declare.
 *
 * @param usage The argument registers the function reads at its entry.
 * @param declared_gpr The integer argument registers the detour declares, bit 0 is r3.
 * @param declared_fpr The float argument registers the detour declares, bit 0 is f1.
 * @return True when a register was missing and the warning was logged.
 */
REX_PPC_API bool CheckDetourArguments(const char* name, const PPCCallUsage& usage, u8 declared_gpr,
                                      u16 declared_fpr);

/**
 * Runs CheckDetourArguments with the usage of the runtime bound to the calling thread. Does nothing
 * when no runtime is bound or the image lists none.
 *
 * @param host The hook, as the image maps it.
 * @param declared_gpr The integer argument registers the detour declares, bit 0 is r3.
 * @param declared_fpr The float argument registers the detour declares, bit 0 is f1.
 */
REX_PPC_API void CheckBoundDetourArguments(const char* name, PPCFunc* host, u8 declared_gpr,
                                           u16 declared_fpr);

/** The argument registers the parameters of a detour cover. */
struct DeclaredArguments {
  u8 gpr_mask;  /**< Bit n is set for r(3 + n). */
  u16 fpr_mask; /**< Bit n is set for f(1 + n). */
};

/**
 * Returns the argument registers the parameters of a detour cover. A float covers the
 * integer register of its slot.
 */
template <typename Guest>
constexpr DeclaredArguments GetDeclaredArguments() {
  DeclaredArguments declared{};
  for (const ArgPlace& place : PlaceSignatureArgs(static_cast<Guest*>(nullptr))) {
    for (u32 slot = place.slot;
         slot < place.slot + place.slots && slot < ArgTranslator::kIntegerRegisters; ++slot) {
      declared.gpr_mask = static_cast<u8>(declared.gpr_mask | (1u << slot));
    }
    if (place.fpr >= 0) {
      declared.fpr_mask = static_cast<u16>(declared.fpr_mask | (1u << place.fpr));
    }
  }
  return declared;
}

/** Splits the signature of a detour body into its guest signature and its context parameter. */
template <typename F>
struct DetourBody;

/** A body without a context parameter. */
template <typename R, typename... A>
struct DetourBody<R (*)(A...)> {
  static constexpr bool kContext = false;
  using Result = R;
  using Guest = R(A...);         /**< The signature the original has. */
  using Args = std::tuple<A...>; /**< The parameters the registers are read into. */
};

/** A body whose first parameter is the context. */
template <typename R, typename... A>
struct DetourBody<R (*)(PPCContext&, A...)> {
  static constexpr bool kContext = true;
  using Result = R;
  using Guest = R(A...);         /**< The signature the original has. */
  using Args = std::tuple<A...>; /**< The parameters the registers are read into. */
};

/**
 * Runs the original on the context of the innermost detour.
 *
 * @return The value the original left in its result register.
 */
template <typename R, typename... Args>
R CallOriginal(DetourFrame& frame, PPCFunc& fn, Args... args) {
  static_assert(!HiddenReturnType<R>, "A detour cannot return a structure by value");
  PPCContext& ctx = *frame.ctx;
  u8* base = frame.base;
  frame.ran_original = true;
  auto arguments = std::make_tuple(args...);
  const u32 caller_r1 = ctx.r1.u32;
  const u64 caller_lr = ctx.lr;
  const bool opened = caller_r1 != frame.entry_r1;
  if (opened) {
    OpenCallFrame(ctx, base, (GetStackArgumentBytes<Args...>() + 15) & ~15u);
  }
  TranslateArgsToGuest(ctx, base, arguments);
  fn(ctx, base);
  if (opened) {
    ctx.r1.u32 = caller_r1;
    ctx.lr = caller_lr;
  }
  return LoadGuestResult<R>(base, ctx.r3, ctx.f1, ctx.v1, 0);
}

/** Reads the arguments of a detour from the register file and stack image. */
template <typename Guest, typename Args, size_t... I>
void ReadDetourArgs(PPCContext& ctx, u8* base, Args& args, std::index_sequence<I...>) noexcept {
  constexpr auto kPlaces = PlaceSignatureArgs(static_cast<Guest*>(nullptr));
  ((std::get<I>(args) =
        ArgTranslator::GetValue<std::tuple_element_t<I, Args>>(ctx, base, kPlaces[I])),
   ...);
}

/** Holds the frame of one running detour and restores r1, lr and the detour links at scope exit. */
class DetourScope : public rex::NonCopyable {
 public:
  /**
   * Links a frame for the detour.
   *
   * @param chained True when the body calls the original without the context, which needs the
   *        frame on the thread chain.
   */
  DetourScope(PPCContext& ctx, u8* base, bool chained)
      : chained_(chained),
        frame_{&ctx,   base,  ctx.r1.u32,
               ctx.lr, false, chained ? GetCallingThread().detour_frame : nullptr},
        context_previous_(ctx.detour_frame) {
    if (chained_) {
      GetCallingThread().detour_frame = &frame_;
    }
    ctx.detour_frame = &frame_;
  }

  /** Restores r1 and lr and unlinks the frame. */
  ~DetourScope() {
    frame_.ctx->r1.u32 = frame_.entry_r1;
    frame_.ctx->lr = frame_.entry_lr;
    frame_.ctx->detour_frame = context_previous_;
    if (chained_) {
      ReloadCallingThread().detour_frame = frame_.previous;
    }
  }

  const DetourFrame& GetFrame() const { return frame_; }

 private:
  bool chained_; /**< False for a body that takes the context. */
  DetourFrame frame_;
  DetourFrame* context_previous_;
};

}  // namespace detail

/** Typed callable for the original of a detoured function. Declared by REX_DETOUR. */
template <typename Sig>
struct DetourOriginal;

/** The original of a detoured function of signature R(Args...). */
template <typename R, typename... Args>
struct DetourOriginal<R(Args...)> {
  PPCFunc& fn;

  constexpr explicit DetourOriginal(PPCFunc& original) noexcept : fn(original) {}

  /**
   * Runs the original on the live context of the running detour, so its other results stay in the
   * registers.
   */
  R operator()(Args... args) const {
    detail::DetourFrame* frame = detail::ReloadCallingThread().detour_frame;
    REX_ASSERT(frame != nullptr, "A detour original was called outside a detour body");
    return detail::CallOriginal<R>(*frame, fn, args...);
  }
};

/** The original of a detoured function whose body takes the context first. */
template <typename R, typename... Args>
struct DetourOriginal<R(PPCContext&, Args...)> {
  PPCFunc& fn;

  constexpr explicit DetourOriginal(PPCFunc& original) noexcept : fn(original) {}

  /** Runs the original on the register file of the running detour. */
  R operator()(PPCContext& ctx, Args... args) const {
    detail::DetourFrame* frame = ctx.detour_frame;
    REX_ASSERT(frame != nullptr, "A detour original was called outside a detour body");
    return detail::CallOriginal<R>(*frame, this->fn, args...);
  }
};

/**
 * Runs a detour body for a recompiled function.
 *
 * @tparam Body The detour body, optionally taking the context first.
 * @param host The hook, as the image maps it.
 */
template <auto Body>
__attribute__((noinline)) void RunDetour(PPCContext& ctx, u8* base, const char* name,
                                         [[maybe_unused]] PPCFunc* host) {
  using Traits = detail::DetourBody<decltype(Body)>;
  using R = Traits::Result;
  static_assert(!HiddenReturnType<R>, "A detour cannot return a structure by value");

  detail::CheckHookContext(ctx, name);
  if (ctx.stop_requested && ctx.stop_requested->load(std::memory_order_acquire)) {
    throw rex::ThreadStop{};
  }
#if !REX_PLATFORM_WIN32
  const rex::platform::HostCallDepth host_call_depth;
#endif
  typename Traits::Args args;
  detail::ReadDetourArgs<typename Traits::Guest>(
      ctx, base, args, std::make_index_sequence<std::tuple_size_v<typename Traits::Args>>());

#ifndef NDEBUG
  static constinit std::atomic_flag warned;
  static constinit std::atomic_flag arguments_checked;
  const PPCContext at_entry = ctx;
  const u32 entry_thread = rex::platform::GetCallerSystemThreadID();
  if (!arguments_checked.test_and_set()) {
    constexpr detail::DeclaredArguments kDeclared =
        detail::GetDeclaredArguments<typename Traits::Guest>();
    detail::CheckBoundDetourArguments(name, host, kDeclared.gpr_mask, kDeclared.fpr_mask);
  }
#endif
  detail::DetourScope scope(ctx, base, !Traits::kContext);

  auto invoke = [&]() -> R {
    if constexpr (Traits::kContext) {
      return std::apply([&](auto&... values) -> R { return Body(ctx, values...); }, args);
    } else {
      return std::apply(Body, args);
    }
  };
  auto check_exit = [&] {
#ifndef NDEBUG
    const detail::DetourFrame& frame = scope.GetFrame();
    if (!frame.ran_original) {
      REXCPU_ERROR("REX_DETOUR {} returned without running its original", name);
    }
    REX_ASSERT(frame.ran_original, "REX_DETOUR returned without running its original");
    if (ctx.r1.u32 != frame.entry_r1) {
      REXCPU_ERROR("REX_DETOUR {} left a StackFrame open, r1 is {:#x} and was {:#x}", name,
                   ctx.r1.u32, frame.entry_r1);
    }
    REX_ASSERT(ctx.r1.u32 == frame.entry_r1, "REX_DETOUR left a StackFrame open");
    if (ctx.r2.u64 != at_entry.r2.u64) {
      REXCPU_ERROR("REX_DETOUR {} changed r2", name);
    }
    REX_ASSERT(ctx.r2.u64 == at_entry.r2.u64, "REX_DETOUR changed r2");
    const bool moved = ctx.thread_state != at_entry.thread_state ||
                       rex::platform::GetCallerSystemThreadID() != entry_thread;
    const bool r13_kept = moved || ctx.r13.u64 == at_entry.r13.u64;
    if (!r13_kept) {
      REXCPU_ERROR("REX_DETOUR {} changed r13", name);
    }
    REX_ASSERT(r13_kept, "REX_DETOUR changed r13");
    detail::CheckBoundDetourLocalWrites(name, at_entry, ctx, warned);
#else
    (void)name;
#endif
  };
  if constexpr (std::is_void_v<R>) {
    invoke();
    asm volatile("" ::: "memory");
    check_exit();
  } else {
    auto result = invoke();
    asm volatile("" ::: "memory");
    check_exit();
    StoreHostResult(ctx, base, 0, result);
  }
  if (ctx.stop_requested && ctx.stop_requested->load(std::memory_order_acquire)) {
    throw rex::ThreadStop{};
  }
}

}  // namespace rex::ppc

/**
 * Opens a profiling zone for a detoured function when profiling is enabled.
 *
 * @param name The recompiled function symbol.
 *
 * @code
 * REX_DETAIL_DETOUR_ZONE(ExampleFunction)
 * @endcode
 */
#ifdef REXGLUE_ENABLE_PROFILING
#define REX_DETAIL_DETOUR_ZONE(name) ZoneNamedN(___tracy_hook_zone, #name, TracyIsStarted);
#else
#define REX_DETAIL_DETOUR_ZONE(name)
#endif

/**
 * Defines a typed hook whose body reads the arguments as parameters and calls original(args...) on
 * every path, or original(ctx, args...) when the first parameter is PPCContext& ctx.
 *
 * @param name The recompiled function symbol.
 * @param Ret The return type, written to r3 or f1 for the caller.
 * @param params The parameter list in parentheses, with names.
 *
 * @code
 * REX_DETOUR(ExampleFunction, u32, (u32 count)) {
 *   return original(count + 1) + 1;
 * }
 * @endcode
 */
// NOLINTBEGIN(bugprone-macro-parentheses): Ret and params declare a function
#define REX_DETOUR(name, Ret, params)                                                 \
  REX_EXTERN(__imp__##name);                                                          \
  struct name##_rex_detour {                                                          \
    static inline const rex::ppc::DetourOriginal<Ret params> original{__imp__##name}; \
    static Ret Body params;                                                           \
  };                                                                                  \
  REX_DETAIL_DETOUR_HOST(name)                                                        \
  REX_HOOK_RAW(name) {                                                                \
    REX_DETAIL_DETOUR_ZONE(name)                                                      \
    rex::ppc::RunDetour<&name##_rex_detour::Body>(ctx, base, #name, name);            \
  }                                                                                   \
  Ret name##_rex_detour::Body params
// NOLINTEND(bugprone-macro-parentheses)
