/**
 * @file        kernel/memory_view.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <concepts>
#include <cstring>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include <rex/kernel/heap.h>
#include <rex/ppc/image.h>
#include <rex/types.h>
#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_runtime.h>

namespace rex::kernel {

namespace detail {

/** A number a guest memory load or store can byte swap. */
template <typename T>
concept GuestScalar = std::is_arithmetic_v<T> && !std::is_same_v<T, bool>;

/** A big endian number as the title stores it. */
template <typename T>
concept BigEndianGuestScalar = requires {
  typename T::value_type;
} && std::same_as<T, BE<typename T::value_type>> && GuestScalar<typename T::value_type>;

}  // namespace detail

/**
 * Translates between guest virtual addresses and host addresses with the same results as
 * GuestAddressSpace. Valid while the GuestAddressSpace it was built from exists.
 */
class MemoryView {
 public:
  explicit MemoryView(const GuestAddressSpace& memory)
      : memory_(&memory), membase_(memory.GetMembase()) {}

  u8* GetVirtualMembase() const { return membase_.GetBase(); }

  template <typename T = u8*>
  T TranslateVirtual(u32 address) const {
    return membase_.TranslateVirtual<T>(address);
  }

  /**
   * Translates a guest virtual address to a host address only when the title could access it, as
   * GuestAddressSpace does.
   *
   * @param required The kMemoryProtect bits the page must grant, the read bit by default.
   * @return The host address, null when the address is 0, misaligned, in no heap, or on a page
   * that lacks a required bit.
   */
  template <typename T = u8*>
  T TryTranslateVirtual(u32 address, u32 required = kMemoryProtectRead) const {
    return memory_->TryTranslateVirtual<T>(address, required);
  }

  /**
   * Translates a host address inside the guest virtual address space to a guest virtual address.
   */
  u32 HostToGuestAddress(const void* host_address) const {
    return membase_.HostToGuestAddress(host_address);
  }

  /**
   * Reads a big endian value from guest memory without checking the address.
   *
   * @param address The guest virtual address, any alignment.
   * @return The value in native byte order.
   */
  template <typename T>
    requires(detail::GuestScalar<T>)
  T Load(u32 address) const {
    BE<T> raw;
    std::memcpy(&raw, TranslateVirtual<const u8*>(address), sizeof(raw));
    return raw.Get();
  }

  /**
   * Writes a value to guest memory in big endian order without checking the address.
   *
   * @param address The guest virtual address, any alignment.
   * @param value The value in native byte order.
   */
  template <typename T>
    requires(detail::GuestScalar<T>)
  void Store(u32 address, T value) const {
    const BE<T> raw(value);
    std::memcpy(TranslateVirtual<u8*>(address), &raw, sizeof(raw));
  }

  /**
   * Reads a big endian value from guest memory only when the title could read every byte.
   *
   * @param address The guest virtual address, any alignment.
   * @return The value in native byte order, nothing when the address is 0, wraps the address
   * space, or a byte is in no heap or on an unreadable page.
   */
  template <typename T>
    requires(detail::GuestScalar<T>)
  std::optional<T> TryLoad(u32 address) const {
    if (!IsAccessible(address, sizeof(T), kMemoryProtectRead)) {
      return std::nullopt;
    }
    return Load<T>(address);
  }

  /**
   * Writes a big endian value only when the title could write every byte. Store ignores the page
   * protection.
   *
   * @param address The guest virtual address, any alignment.
   * @param value The value in native byte order.
   * @return True when the value was written, false when the address is 0, wraps the address space,
   * or a byte is in no heap or on a page that is not writable.
   */
  template <typename T>
    requires(detail::GuestScalar<T>)
  bool TryStore(u32 address, T value) const {
    if (!IsAccessible(address, sizeof(T), kMemoryProtectRead | kMemoryProtectWrite)) {
      return false;
    }
    Store<T>(address, value);
    return true;
  }

  /**
   * Reads a null terminated string from guest memory without checking the address.
   *
   * @param address The guest virtual address, 0 for an empty string.
   * @return The bytes before the terminator, a view into guest memory.
   */
  std::string_view GetCString(u32 address) const {
    if (address == 0) {
      return {};
    }
    return std::string_view(TranslateVirtual<const char*>(address));
  }

  /**
   * Reads a null terminated string from guest memory only as far as the title could read it.
   *
   * @param max_length The most bytes to read, no limit by default.
   * @return A view into guest memory, cut short at max_length or at unreadable memory. No value
   * when the address is 0 or its first byte is unreadable.
   */
  std::optional<std::string_view> TryGetCString(u32 address,
                                                size_t max_length = std::string_view::npos) const {
    const char* start = memory_->TryTranslateVirtual<const char*>(address);
    if (start == nullptr) {
      return std::nullopt;
    }
    constexpr u64 kBlock = 0x1000;
    size_t length = 0;
    while (length < max_length) {
      const u64 current = static_cast<u64>(address) + length;
      if (current > 0xFFFFFFFFull) {
        break;
      }
      if (length != 0 && current % kBlock == 0 &&
          memory_->TryTranslateVirtual<const char*>(static_cast<u32>(current)) != start + length) {
        break;
      }
      const size_t block = static_cast<size_t>(kBlock - current % kBlock);
      const size_t count = max_length - length < block ? max_length - length : block;
      if (const void* end = std::memchr(start + length, '\0', count)) {
        length = static_cast<size_t>(static_cast<const char*>(end) - start);
        break;
      }
      length += count;
    }
    return std::string_view(start, length);
  }

 private:
  bool IsAccessible(u32 address, u32 size, u32 required) const {
    const u32 last = address + (size - 1);
    return last >= address && memory_->TryTranslateVirtual<const u8*>(address, required) &&
           memory_->TryTranslateVirtual<const u8*>(last, required);
  }

  const GuestAddressSpace* memory_;
  rex::memory::GuestMembase membase_;
};

}  // namespace rex::kernel

namespace rex::kernel {

namespace detail {

/** The memory view of the process runtime, nothing when no title is loaded. */
inline std::optional<MemoryView> GetProcessView() {
  const GuestMemory* memory = GetProcessGuestMemory();
  if (memory == nullptr) {
    return std::nullopt;
  }
  return memory->GetView();
}

/**
 * Translates a guest address through the process runtime only when the title could access every
 * byte of a T there and the bytes are contiguous in host memory.
 *
 * @tparam T The type at the address, const when the caller only reads. A non const type needs
 * write access as well as read access.
 * @param address The guest virtual address.
 * @return The host pointer, null when no title is loaded, or when the address is 0, misaligned for
 * T, wraps the address space, or a page of the range is in no heap, lacks the access, or does not
 * continue the host bytes of the page before it.
 */
template <typename T>
T* TryGuestPointer(u32 address) {
  const std::optional<MemoryView> view = GetProcessView();
  if (!view) {
    return nullptr;
  }
  constexpr u32 kRequired =
      std::is_const_v<T> ? kMemoryProtectRead : kMemoryProtectRead | kMemoryProtectWrite;
  constexpr u64 kPage = 0x1000;
  T* pointer = view->TryTranslateVirtual<T*>(address, kRequired);
  const u32 last = address + (static_cast<u32>(sizeof(T)) - 1);
  if (pointer == nullptr || last < address) {
    return nullptr;
  }
  const u8* first = reinterpret_cast<const u8*>(pointer);
  for (u64 page = (address / kPage + 1) * kPage; page <= last; page += kPage) {
    if (view->TryTranslateVirtual<const u8*>(static_cast<u32>(page), kRequired) !=
        first + (page - address)) {
      return nullptr;
    }
  }
  return pointer;
}

/**
 * Reads a big endian value through the process runtime only when the title could read every byte.
 *
 * @tparam T The number to read.
 * @param address The guest virtual address, any alignment.
 * @param fallback The value to return when nothing could be read.
 * @return The value in native byte order, the fallback when no title is loaded or the title could
 * not read the address.
 */
template <typename T>
  requires(GuestScalar<T>)
T TryGuestLoad(u32 address, T fallback) {
  const std::optional<MemoryView> view = GetProcessView();
  return view ? view->TryLoad<T>(address).value_or(fallback) : fallback;
}

/**
 * Writes a big endian value through the process runtime only when the title could write every byte.
 *
 * @tparam T The number to write.
 * @param address The guest virtual address, any alignment.
 * @param value The value in native byte order.
 * @return True when the value was written, false when no title is loaded or the title could not
 * write the address.
 */
template <typename T>
  requires(GuestScalar<T>)
bool TryGuestStore(u32 address, T value) {
  const std::optional<MemoryView> view = GetProcessView();
  return view && view->TryStore<T>(address, value);
}

/**
 * Resolves a guest address that a derived global provides through GetAddress. The derived global
 * is the template argument.
 *
 * @tparam T The type the title keeps at the address.
 * @tparam Derived The global that holds the address.
 */
template <typename T, typename Derived>
struct GuestGlobalAccess {
 private:
  GuestGlobalAccess() = default;
  friend Derived;

 public:
  /**
   * Resolves the value through the guest memory of the calling thread, or of the process runtime
   * on a thread with no guest state. Stops the process when neither exists.
   */
  T* GetHost() const {
    if (auto* thread_state = rex::kernel::ThreadState::Get()) {
      return rex::memory::GuestToHostPointer<T*>(
          thread_state->GetAddressSpace()->GetVirtualMembase(), Derived::GetAddress());
    }
    const std::optional<MemoryView> view = GetProcessView();
    REXSYS_CHECK(view.has_value(), "GetHost needs a guest thread or a loaded title");
    return view->TranslateVirtual<T*>(Derived::GetAddress());
  }

  /** Resolves the value through a memory view, for a host thread with no bound runtime. */
  T* GetHost(const rex::kernel::MemoryView& view) const {
    return view.TranslateVirtual<T*>(Derived::GetAddress());
  }

  /**
   * Like GetHost, but checks that the title could read the value.
   *
   * @return The host pointer, null when the address is in no heap or its page is not readable, or
   * when the calling thread has no guest state and no title is loaded.
   */
  T* TryGetHost() const {
    auto* thread_state = rex::kernel::ThreadState::Get();
    if (thread_state != nullptr && thread_state->GetAddressSpace() != nullptr) {
      return thread_state->GetAddressSpace()->TryTranslateVirtual<T*>(Derived::GetAddress());
    }
    const std::optional<MemoryView> view = GetProcessView();
    return view ? view->TryTranslateVirtual<T*>(Derived::GetAddress()) : nullptr;
  }

  /**
   * Like GetHost with a view, but checks that the title could read the value.
   *
   * @return The host pointer, null when the address is in no heap or its page is not readable.
   */
  T* TryGetHost(const rex::kernel::MemoryView& view) const {
    return view.TryTranslateVirtual<T*>(Derived::GetAddress());
  }

  /**
   * Reads the big endian number of the global only when the title could read every byte, through
   * the memory GetHost uses.
   *
   * @param fallback The value to return when nothing could be read.
   * @return The value in native byte order, the fallback when the calling thread has no guest state
   * and no title is loaded, or when the title could not read the value.
   */
  template <BigEndianGuestScalar Value = T>
  typename Value::value_type TryLoad(typename Value::value_type fallback) const {
    const std::optional<MemoryView> view = GetCallingView();
    return view
               ? view->TryLoad<typename Value::value_type>(Derived::GetAddress()).value_or(fallback)
               : fallback;
  }

  /**
   * Writes the big endian number of the global only when the title could write every byte, through
   * the memory GetHost uses.
   *
   * @param value The value in native byte order.
   * @return True when the value was written.
   */
  template <BigEndianGuestScalar Value = T>
  bool TryStore(typename Value::value_type value) const {
    const std::optional<MemoryView> view = GetCallingView();
    return view && view->TryStore<typename Value::value_type>(Derived::GetAddress(), value);
  }

  T* operator->() const { return GetHost(); }

  T& operator*() const { return *GetHost(); }

 private:
  static std::optional<MemoryView> GetCallingView() {
    auto* thread_state = rex::kernel::ThreadState::Get();
    if (thread_state != nullptr && thread_state->GetAddressSpace() != nullptr) {
      return MemoryView(*thread_state->GetAddressSpace());
    }
    return GetProcessView();
  }
};

}  // namespace detail

/**
 * Binds a type to a guest address. Every access resolves it through guest memory.
 *
 * @tparam T The type the title keeps at the address, laid out as the title stores it.
 * @tparam Address The guest address.
 */
template <typename T, u32 Address>
struct GuestGlobal : detail::GuestGlobalAccess<T, GuestGlobal<T, Address>> {
  static_assert(Address != 0, "A guest global needs a nonzero address");
  static_assert(Address % alignof(T) == 0, "A guest global address must be aligned for its type");
  static_assert(std::is_trivially_copyable_v<T>, "A guest global holds a trivially copyable type");

  constexpr GuestGlobal() = default;

  /** Returns the address. */
  static constexpr u32 GetAddress() { return Address; }
};

/**
 * Binds a type to a named guest address of a project with variant tables. The address is the one of
 * the selected variant after Load.
 *
 * @tparam T The type the title keeps at the address, laid out as the title stores it.
 * @tparam Address The named address.
 */
template <typename T, rex::ppc::NamedAddress* Address>
struct NamedGuestGlobal : detail::GuestGlobalAccess<T, NamedGuestGlobal<T, Address>> {
  static_assert(std::is_trivially_copyable_v<T>, "A guest global holds a trivially copyable type");

  constexpr NamedGuestGlobal() = default;

  /** Returns the address. Stops the process before Load. */
  static u32 GetAddress() {
    const u32 address = rex::ppc::AddressOf(*Address);
    REX_ASSERT(address % alignof(T) == 0, "A guest global address must be aligned for its type");
    return address;
  }
};

namespace detail {

/**
 * Stops compilation of a guest global whose address does not fit 32 bits. A constant expression
 * cannot call it.
 */
void GuestAddressMustFitIn32Bits();

/**
 * Returns the value of a guest address that is a literal or a constant. An address below 0 or
 * above 32 bits stops compilation.
 *
 * @tparam V The integer type of the address.
 * @param address The address.
 * @return The address.
 */
template <std::integral V>
consteval u32 GuestAddressArgument(V address) {
  if (!std::in_range<u32>(address)) {
    GuestAddressMustFitIn32Bits();
  }
  return static_cast<u32>(address);
}

/**
 * Returns the value of a guest address that is an enumerator. A value below 0 or above 32 bits
 * stops compilation.
 *
 * @tparam E The enumeration type of the address.
 * @param address The address.
 * @return The address.
 */
template <typename E>
  requires std::is_enum_v<E>
consteval u32 GuestAddressArgument(E address) {
  return GuestAddressArgument(std::to_underlying(address));
}

/**
 * Returns the pointer to a named address for use as a template argument.
 *
 * @param address The named address.
 * @return The pointer to the named address.
 */
constexpr rex::ppc::NamedAddress* GuestAddressArgument(rex::ppc::NamedAddress& address) {
  return &address;
}

/**
 * Selects the global for a template argument that is an address value.
 *
 * @tparam T The type at the address.
 * @tparam Address The address value.
 */
template <typename T, auto Address>
struct GuestGlobalSelect {
  using Type = GuestGlobal<T, Address>;
};

/**
 * Selects the global for a template argument that is the pointer to a named address.
 *
 * @tparam T The type at the address.
 * @tparam Address The pointer to the named address.
 */
template <typename T, rex::ppc::NamedAddress* Address>
struct GuestGlobalSelect<T, Address> {
  using Type = NamedGuestGlobal<T, Address>;
};

}  // namespace detail

/**
 * The global type of an address argument. A value gives GuestGlobal and a named address gives
 * NamedGuestGlobal.
 *
 * @tparam T The type at the address.
 * @tparam Address The result of detail::GuestAddressArgument.
 */
template <typename T, auto Address>
using GuestGlobalType = detail::GuestGlobalSelect<T, Address>::Type;

}  // namespace rex::kernel

/**
 * Marks the type argument of REX_GUEST_GLOBAL so a pair of parentheses around it can be removed.
 *
 * @code
 * REX_DETAIL_GUEST_GLOBAL_MARK (Pair<u32, u32>)
 * @endcode
 */
#define REX_DETAIL_GUEST_GLOBAL_MARK(...) REX_DETAIL_GUEST_GLOBAL_MARK __VA_ARGS__

/**
 * Expands the marked type argument, then removes the marker and the parentheses.
 *
 * @code
 * REX_DETAIL_GUEST_GLOBAL_EXPAND(REX_DETAIL_GUEST_GLOBAL_MARK (Pair<u32, u32>))
 * @endcode
 */
#define REX_DETAIL_GUEST_GLOBAL_EXPAND(...) REX_DETAIL_GUEST_GLOBAL_PASTE(__VA_ARGS__)

/**
 * Pastes the removal token onto the expanded type argument.
 *
 * @code
 * REX_DETAIL_GUEST_GLOBAL_PASTE(REX_DETAIL_GUEST_GLOBAL_MARK Pair<u32, u32>)
 * @endcode
 */
#define REX_DETAIL_GUEST_GLOBAL_PASTE(...) REX_DETAIL_GUEST_GLOBAL_DROP_##__VA_ARGS__

/**
 * Removes the marker left in front of a bare type argument.
 *
 * @code
 * REX_DETAIL_GUEST_GLOBAL_DROP_REX_DETAIL_GUEST_GLOBAL_MARK
 * @endcode
 */
#define REX_DETAIL_GUEST_GLOBAL_DROP_REX_DETAIL_GUEST_GLOBAL_MARK

/**
 * Declares a global the title keeps at a fixed guest address, at namespace scope. A type with a
 * comma goes in parentheses.
 *
 * @param type The type of the value, bare or in parentheses.
 * @param name The name of the global.
 * @param address The guest address, a nonzero literal aligned for the type, a constant of
 * <project>_addresses.h, or a NamedAddress of it.
 *
 * @code
 * REX_GUEST_GLOBAL(be_u32, kFrameCount, 0x82001234);
 * u32 frames = *kFrameCount.GetHost();
 * REX_GUEST_GLOBAL((Pair<be_u32, be_u32>), kPairGlobal, 0x82001240);
 * @endcode
 */
#define REX_GUEST_GLOBAL(type, name, address)                              \
  inline constexpr auto name =                                             \
      rex::kernel::GuestGlobalType<REX_DETAIL_GUEST_GLOBAL_EXPAND(         \
                                       REX_DETAIL_GUEST_GLOBAL_MARK type), \
                                   rex::kernel::detail::GuestAddressArgument(address)> {}

/**
 * Translates a guest address through the process runtime from any thread, checking every byte of
 * the type as TryGuestPointer does.
 *
 * @param type The type at the address, bare or in parentheses when it has a comma. A const type
 * needs read access, any other type read and write access.
 * @param address The guest virtual address.
 * @return A pointer to the type, null when no title is loaded or the title could not access it.
 *
 * @code
 * if (const auto* pad = REX_GUEST_PTR(const PadBlock, address)) { ... }
 * if (auto* pair = REX_GUEST_PTR((std::pair<u32, u32>), address)) { ... }
 * @endcode
 */
#define REX_GUEST_PTR(type, address)                                     \
  ::rex::kernel::detail::TryGuestPointer<REX_DETAIL_GUEST_GLOBAL_EXPAND( \
      REX_DETAIL_GUEST_GLOBAL_MARK type)>(address)

/**
 * Reads a big endian value through the process runtime from any thread, as MemoryView::TryLoad
 * does.
 *
 * @param type The type of the number, such as u32.
 * @param address The guest virtual address, any alignment.
 * @param fallback The value to use when no title is loaded or the title could not read it.
 * @return The value in native byte order, or the fallback.
 *
 * @code
 * u32 hp = REX_GUEST_LOAD(u32, address, 0);
 * @endcode
 */
#define REX_GUEST_LOAD(type, address, fallback) \
  ::rex::kernel::detail::TryGuestLoad<type>(address, fallback)

/**
 * Writes a big endian value through the process runtime from any thread, as MemoryView::TryStore
 * does.
 *
 * @param type The type of the number, such as u32.
 * @param address The guest virtual address, any alignment.
 * @param value The value in native byte order.
 * @return True when the value was written.
 *
 * @code
 * bool written = REX_GUEST_STORE(u32, address, 100);
 * @endcode
 */
#define REX_GUEST_STORE(type, address, value) \
  ::rex::kernel::detail::TryGuestStore<type>(address, value)
