/**
 * @file        module.h
 * @brief       Interfaces, factory and module declaration
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <rex/platform.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>
#include <rex/version.h>

namespace rex {

namespace detail {

template <typename T>
constexpr const char* FunctionSignature() {
#if defined(__clang__) || defined(__GNUC__)
  return __PRETTY_FUNCTION__;
#else
  return __FUNCSIG__;
#endif
}

template <typename T>
constexpr std::string_view ExtractTypeName() {
  std::string_view signature = FunctionSignature<T>();
#if defined(__clang__) || defined(__GNUC__)
  constexpr std::string_view kMarker = "T = ";
  const size_t begin = signature.find(kMarker) + kMarker.size();
  const size_t end = signature.find_first_of(";]", begin);
#else
  constexpr std::string_view kMarker = "FunctionSignature<";
  const size_t begin = signature.find(kMarker) + kMarker.size();
  const size_t end = signature.rfind(">(");
#endif
  std::string_view name = signature.substr(begin, end - begin);
  for (std::string_view prefix :
       {std::string_view("class "), std::string_view("struct "), std::string_view("enum ")}) {
    if (name.starts_with(prefix)) {
      name.remove_prefix(prefix.size());
    }
  }
  return name;
}

template <typename T>
inline constexpr auto kTypeNameChars = [] {
  constexpr std::string_view kName = ExtractTypeName<T>();
  std::array<char, kName.size() + 1> chars{};
  for (size_t i = 0; i < kName.size(); ++i) {
    chars[i] = kName[i];
  }
  return chars;
}();

/** The qualified name of T as a null terminated string, the same text on every compiler. */
template <typename T>
inline constexpr const char* kTypeName = kTypeNameChars<T>.data();

/** Stops the program with a message that gives a text no module can have as its name. */
[[noreturn]] REX_API void FailModuleName(std::string_view text);

}  // namespace detail

/** The name of a module. Text converts to it only through the constructor. */
class ModuleName {
 public:
  /**
   * @param text The name. A text IsValid refuses fails the compile of a constant and stops the
   *        program at run time.
   */
  explicit constexpr ModuleName(std::string_view text) {
    if (!IsValid(text)) {
      detail::FailModuleName(text);
    }
    for (size_t i = 0; i < text.size(); ++i) {
      text_[i] = text[i];
    }
    size_ = static_cast<u8>(text.size());
  }

  /**
   * Checks a text that is to name a module.
   *
   * @param text The text.
   * @return True when the text has 1 to 63 characters of ASCII letters, digits, '-', '_' and '.',
   *         and is neither "." nor "..".
   */
  static constexpr bool IsValid(std::string_view text) {
    if (text.empty() || text.size() > kMaxLength || text == "." || text == "..") {
      return false;
    }
    for (const char c : text) {
      const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
      const bool digit = c >= '0' && c <= '9';
      if (!letter && !digit && c != '-' && c != '_' && c != '.') {
        return false;
      }
    }
    return true;
  }

  /** Returns the name, valid as long as this object. */
  constexpr std::string_view GetText() const { return {text_.data(), size_}; }

  friend constexpr bool operator==(const ModuleName& left, const ModuleName& right) {
    return left.GetText() == right.GetText();
  }

 private:
  static constexpr size_t kMaxLength = 63;

  std::array<char, kMaxLength> text_{};
  u8 size_ = 0;
};

/** The names of the modules of the SDK. */
namespace modules {

inline constexpr ModuleName kAppInfo{"appinfo"};
inline constexpr ModuleName kFilesystem{"rexfilesystem"};
inline constexpr ModuleName kKernel{"rexkernel"};
inline constexpr ModuleName kXAM{"rexxam"};
inline constexpr ModuleName kXBDM{"rexxbdm"};
inline constexpr ModuleName kGraphics{"rexgpu"};
inline constexpr ModuleName kGraphicsXenosD3D12{"rexgpu-xenos-d3d12"};
inline constexpr ModuleName kGraphicsXenosNull{"rexgpu-xenos-null"};
inline constexpr ModuleName kGraphicsXenosVulkan{"rexgpu-xenos-vulkan"};
inline constexpr ModuleName kGraphicsXD3D{"rexgpu-xd3d"};
inline constexpr ModuleName kAudio{"rexapu"};
inline constexpr ModuleName kAudioSDL3{"rexapu-sdl3"};
inline constexpr ModuleName kInput{"rexhid"};
inline constexpr ModuleName kInputSDL3{"rexhid-sdl3"};
inline constexpr ModuleName kInputXInput{"rexhid-xinput"};
inline constexpr ModuleName kUI{"rexui"};
inline constexpr ModuleName kUISDL3{"rexui-sdl3"};

}  // namespace modules

class IModuleManager;

template <typename T>
class Setting;

/** The name and version of an interface. Lookups match the version exactly. */
struct InterfaceType {
  const char* name; /**< The qualified type name, such as rex::kernel::IObjectTable. */
  u32 version;
  bool is_private = false; /**< Only a private factory finds it. */
};

/** Base of every versioned interface. */
class IInterface : NonCopyable {
 public:
  virtual ~IInterface() = default;
};

/**
 * Passes a class name through unchanged. A macro that declares a class writes the name through it,
 * because a class name cannot be put in parentheses.
 *
 * @param x The class name.
 */
#define REX_DETAIL_ID(x) x

/**
 * Opens an interface class that derives from IInterface and carries its identity as kInterface.
 * The name is the qualified type name the compiler gives, so declare the class in a named
 * namespace. The class body, the closing brace and the semicolon follow the macro.
 *
 * @param version The version of the interface layout.
 *
 * @code
 * namespace rex::example {
 * REX_DECLARE_INTERFACE(IExample, 1)
 *   virtual int GetValue() const = 0;
 * };
 * }  // namespace rex::example
 * @endcode
 */
#define REX_DECLARE_INTERFACE(Name, version)             \
  class REX_DETAIL_ID(Name) : public ::rex::IInterface { \
   public:                                               \
    static constexpr ::rex::InterfaceType kInterface{::rex::detail::kTypeName<Name>, version};

/**
 * Opens an interface like REX_DECLARE_INTERFACE that only the app and the kernel can reach. The
 * public factory and AppInterfaces::Get never return it.
 *
 * @param version The version of the interface layout.
 */
#define REX_DECLARE_PRIVATE_INTERFACE(Name, version)     \
  class REX_DETAIL_ID(Name) : public ::rex::IInterface { \
   public:                                               \
    static constexpr ::rex::InterfaceType kInterface{::rex::detail::kTypeName<Name>, version, true};

/** Finds the interfaces the host and the modules serve. */
class IInterfaceFactory {
 public:
  virtual ~IInterfaceFactory() = default;

  /**
   * @param version The version, matched exactly.
   * @return The interface, or null when nothing serves the name. When the name is served only at
   *         other versions, the lookup stops the program with a message that gives the asked and
   *         the served versions. A private interface asked through a public factory is null at
   *         every version.
   */
  virtual IInterface* Find(std::string_view name, u32 version) = 0;

  /**
   * Finds the interface of every module that serves it, in list order.
   *
   * @param version The version, matched exactly.
   * @return The interfaces, empty when nothing serves the name. When no module serves the asked
   *         version and a module serves the name at another version, the lookup stops the program
   *         as Find does.
   */
  virtual std::vector<IInterface*> FindAll(std::string_view name, u32 version) = 0;

  /**
   * Finds an interface by type.
   *
   * @tparam T An interface declared with REX_DECLARE_INTERFACE.
   * @return The interface, or null when nothing serves its name. A name served only at other
   *         versions stops the program, as Find does.
   */
  template <typename T>
  T* Get() {
    return static_cast<T*>(Find(T::kInterface.name, T::kInterface.version));
  }

  /**
   * Finds the interface of every module that serves it, by type.
   *
   * @tparam T An interface declared with REX_DECLARE_INTERFACE.
   * @return The interfaces in list order.
   */
  template <typename T>
  std::vector<T*> FindAll() {
    std::vector<T*> found;
    for (IInterface* iface : FindAll(T::kInterface.name, T::kInterface.version)) {
      found.push_back(static_cast<T*>(iface));
    }
    return found;
  }
};

/**
 * The interfaces and modules a module requires, as IModule::GetRequirements lists them. The batch
 * of a module is the set of modules that one rex::Init run starts together. The core modules are
 * the batch of the first run, and the modules above core are a batch in each run. A module serves
 * an interface when it serves its name at its version.
 */
struct ModuleRequirements {
  /**
   * Interfaces the module requires. For one the host and the earlier batches do not serve, the
   * module starts after every module of its batch that serves it. Connect fails when neither the
   * host, an earlier batch nor the batch serves one.
   */
  std::span<const InterfaceType> required;
  /**
   * Interfaces whose modules start first. For one the host and the earlier batches do not serve,
   * the module starts after every module of its batch that serves it. A missing one fails nothing.
   */
  std::span<const InterfaceType> init_after;
  /**
   * Names of modules that start first. The module starts after every other module of its batch
   * that has a listed name. A name no other module of its batch has must be the name of a
   * connected module, and adds no order. Connect fails for a name that neither has. A module that
   * joins a connected group alone fails for a name no connected module has.
   */
  std::span<const ModuleName> after_modules;
};

/** A unit of the SDK or of a project. It connects to the interfaces it requires and serves its own.
 */
REX_DECLARE_INTERFACE(IModule, 5)
  virtual const ModuleName& GetName() const = 0;

  /**
   * Lists the interfaces and modules the module requires. Module returns the lists of REX_REQUIRES,
   * REX_START_AFTER_INTERFACE and REX_START_AFTER_MODULE.
   *
   * @return The requirements. Empty by default.
   */
  virtual ModuleRequirements GetRequirements() const { return {}; }

  /**
   * Lists the interfaces this module serves besides IModule. REX_SERVES and REX_SERVES_FROM define
   * it. A module must list every interface it serves. A lookup and FindAll ask only the modules
   * that list the name, so an unlisted interface is never found.
   *
   * @return The served interfaces. Empty by default.
   */
  virtual std::span<const InterfaceType> GetServedInterfaces() const { return {}; }

  /**
   * Connects the module to the interfaces it uses. At Connect the factory finds only the host
   * interfaces and those of earlier modules. From Init on it finds every connected module's
   * interfaces.
   *
   * @return Success, or the reason the module cannot work.
   */
  [[nodiscard]] virtual Result<void> Connect(IInterfaceFactory& factory) = 0;

  /** Releases what Connect took. Runs in reverse list order. */
  virtual void Disconnect() = 0;

  /**
   * Loads the modules this module requires by its settings. Runs for a module above the core, after
   * the settings have their startup values and before its Init. Does not run when
   * Config::pre_init is false.
   *
   * @return Ok, or an error that fails the start of this module.
   */
  [[nodiscard]] virtual Result<void> PreInit(IModuleManager& modules) {
    (void)modules;
    return Ok();
  }

  /**
   * Starts the module after every module connected.
   *
   * @return Success, or the reason the module cannot start.
   */
  [[nodiscard]] virtual Result<void> Init() = 0;

  /**
   * Runs in reverse list order, and in IModuleManager::Unload. On return the module has no
   * thread, callback, overlay or dialog left. A guest thread of a loaded title can still call the
   * module, and such a call returns without a fault.
   */
  virtual void Shutdown() = 0;

  /**
   * Finds an interface the module serves besides IModule. It runs while the module group holds a
   * lock and must not look up interfaces. REX_SERVES and REX_SERVES_FROM define it.
   *
   * @param version The version, matched exactly.
   * @return The interface, or null when the module serves none by that name and version.
   */
  virtual IInterface* QueryInterface(std::string_view name, u32 version) {
    (void)name;
    (void)version;
    return nullptr;
  }
};

/** A module in the module list of the program. */
struct DeclaredModule {
  ModuleName name;
  bool is_required = false;       /**< Starts with the program. */
  bool is_on_demand = false;      /**< Starts only by name. */
  bool keep_on_reload = false;    /**< Stays loaded and started across a reload. */
  IModule* compiled_in = nullptr; /**< The module object, null for a module library. */
};

/** Served by a module that uses modules it does not list in REX_REQUIRES. */
REX_DECLARE_INTERFACE(IModuleEvents, 1)
/**
 * Runs on the UI thread before Unload changes anything.
 *
 * @param name The module that would unload.
 * @return Ok, or an error when this module cannot run without it. The error fails Unload.
 */
  virtual Result<void> CheckModuleUnload(const ModuleName& name) {
    (void)name;
    return Ok();
  }
  /**
   * Runs on the UI thread after a module started through Load, once the program runs.
   *
   * @param name The module that started.
   * @return Ok, or an error that fails Load.
   */
  virtual Result<void> OnModuleLoad(const ModuleName& name) {
    (void)name;
    return Ok();
  }
  /**
   * Runs on the UI thread before a module shuts down in Unload or in a failed Load. GetInterface
   * still finds the module. Release every pointer into it before returning. During the start of
   * the program it can come without an OnModuleLoad before it.
   *
   * @param name The module that unloads.
   */
  virtual void OnModuleUnload(const ModuleName& name) { (void)name; }
};

/** Loads, unloads and finds the modules of the running program. Served by the host. */
REX_DECLARE_INTERFACE(IModuleManager, 3)
/**
 * Registers a module compiled into the program, so that Load finds it in this run. Nothing of
 * it runs before that. Call on the UI thread, the thread of the first rex::Init, after the core
 * modules connected.
 *
 * @param module The module, which must outlive the run.
 * @return Ok, or an error for a name another module has.
 */
  [[nodiscard]] virtual Result<void> Register(IModule& module) = 0;

  /**
   * Loads a registered module, or a module library, by name. Connects it, calls its PreInit and
   * its Init. Call on the UI thread, the thread of the first rex::Init, from the first PreInit of
   * the run on, and never from Connect, Shutdown or Disconnect.
   *
   * @return Ok once the module runs. kNotFound when no registered module and no library has the
   *         name. The error of the library, Connect, PreInit, Init or OnModuleLoad otherwise. A
   *         failure unloads the modules this call loaded. Once the program runs, or when a
   *         started module serves IUIThread, their code stays in memory as after Unload. A module
   *         that a module of the module list loaded during the call stays, unless a module it
   *         requires unloads. The start of the program fails when a module of the module list uses
   *         one that unloads. A Load of a module whose code is still in memory starts the same
   *         module again.
   */
  [[nodiscard]] virtual Result<void> Load(ModuleName name) = 0;

  /**
   * Unloads a module that Load started, and the modules it loaded. Call on the UI thread. The
   * modules shut down before the call returns. Their code stays in memory until the UI thread
   * has run the work posted before, or until the title ended, and a Load before that starts
   * the same module again. Without a UI it stays until the modules stop.
   *
   * @return Ok. kNotFound when no running module has the name. An error for a module of the
   *         module list, for a module another module requires, and while a title starts or ends.
   */
  [[nodiscard]] virtual Result<void> Unload(ModuleName name) = 0;

  /** Finds an interface of one running module by module name, or null. */
  virtual IInterface* FindInterface(ModuleName module, InterfaceType type) = 0;

  /**
   * Finds an interface of one running module by module name and type.
   *
   * @tparam T An interface declared with REX_DECLARE_INTERFACE.
   * @return The interface, or null.
   */
  template <typename T>
  T* GetInterface(ModuleName module) {
    return static_cast<T*>(FindInterface(module, T::kInterface));
  }

  /** Returns the module list of the program, in list order. */
  virtual std::span<const DeclaredModule> GetDeclaredModules() const = 0;

  /**
   * Finds the declared drivers that serve an interface. Opens the libraries of the declared drivers
   * without a start of the modules. Call on the UI thread.
   *
   * @return The names in list order. Required modules and modules on demand are left out.
   */
  virtual std::vector<ModuleName> FindDeclaredModules(InterfaceType type) = 0;
};

/** What LoadAllModules loaded. */
template <typename T>
struct ModuleLoadResult {
  std::vector<T*> interfaces;
  std::vector<Error> errors; /**< One for each name that did not load. */
};

namespace detail {

/**
 * Loads modules by name, for LoadFirstModule.
 *
 * @param type The interface each module must serve.
 * @param first_only True to stop at the first module that loads and to return one error for a list
 *        of which no module loads.
 */
[[nodiscard]] REX_API ModuleLoadResult<IInterface> LoadModules(IModuleManager& modules,
                                                               InterfaceType type,
                                                               std::span<const ModuleName> names,
                                                               bool first_only);

/**
 * Loads the modules a setting gives, for LoadFirstModule and LoadAllModules.
 *
 * @param type The interface each module must serve.
 * @param setting A comma separated list of module names of the module list.
 * @param first_only True to stop at the first module that loads and to return one error for a list
 *        of which no module loads.
 */
[[nodiscard]] REX_API ModuleLoadResult<IInterface> LoadModules(IModuleManager& modules,
                                                               InterfaceType type,
                                                               const Setting<std::string>& setting,
                                                               bool first_only);

/** Returns the result of LoadFirstModule from what LoadModules loaded. */
template <typename T>
Result<T*> GetFirstLoaded(ModuleLoadResult<IInterface> loaded) {
  if (!loaded.interfaces.empty()) {
    return static_cast<T*>(loaded.interfaces.front());
  }
  if (!loaded.errors.empty()) {
    return std::unexpected(std::move(loaded.errors.front()));
  }
  return static_cast<T*>(nullptr);
}

}  // namespace detail

/**
 * Loads the modules a setting gives until one succeeds. The setting holds whole module names of the
 * module list, comma separated, and "none" loads nothing. An empty text loads the first declared
 * driver that starts, in list order. A name that is not in the module list is ignored with a
 * warning when the value comes from a settings file and fails from every other layer.
 *
 * @tparam T The interface the module must serve.
 * @return The interface of the loaded module, null when nothing is to load, or an error with the
 *         failure of every name.
 */
template <typename T>
[[nodiscard]] Result<T*> LoadFirstModule(IModuleManager& modules,
                                         const Setting<std::string>& setting) {
  return detail::GetFirstLoaded<T>(detail::LoadModules(modules, T::kInterface, setting, true));
}

/** Loads modules by name until one succeeds, for a list the code gives. */
template <typename T>
[[nodiscard]] Result<T*> LoadFirstModule(IModuleManager& modules,
                                         std::span<const ModuleName> names) {
  return detail::GetFirstLoaded<T>(detail::LoadModules(modules, T::kInterface, names, true));
}

/**
 * Loads every module a setting gives, with the rules of LoadFirstModule. An empty text loads every
 * declared driver.
 */
template <typename T>
[[nodiscard]] ModuleLoadResult<T> LoadAllModules(IModuleManager& modules,
                                                 const Setting<std::string>& setting) {
  ModuleLoadResult<IInterface> loaded = detail::LoadModules(modules, T::kInterface, setting, false);
  ModuleLoadResult<T> typed{{}, std::move(loaded.errors)};
  for (IInterface* iface : loaded.interfaces) {
    typed.interfaces.push_back(static_cast<T*>(iface));
  }
  return typed;
}

/**
 * A module whose class body declares its name, what it serves and what it requires, with
 * REX_MODULE_NAME, REX_SERVES or REX_SERVES_FROM, REX_REQUIRES, REX_START_AFTER_INTERFACE and
 * REX_START_AFTER_MODULE. Connect, Disconnect, Init and Shutdown do nothing until the class
 * overrides them.
 */
class Module : public IModule {
 public:
  ModuleRequirements GetRequirements() const override {
    return {GetRequiredInterfaces(), GetInitAfterInterfaces(), GetAfterModules()};
  }
  [[nodiscard]] Result<void> Connect(IInterfaceFactory&) override { return Ok(); }
  void Disconnect() override {}
  [[nodiscard]] Result<void> Init() override { return Ok(); }
  void Shutdown() override {}

 private:
  /** Returns the interfaces REX_REQUIRES lists, empty by default. */
  virtual std::span<const InterfaceType> GetRequiredInterfaces() const { return {}; }

  /** Returns the interfaces REX_START_AFTER_INTERFACE lists, empty by default. */
  virtual std::span<const InterfaceType> GetInitAfterInterfaces() const { return {}; }

  /** Returns the module names REX_START_AFTER_MODULE lists, empty by default. */
  virtual std::span<const ModuleName> GetAfterModules() const { return {}; }
};

/**
 * Finds an interface among those an object derives from, for QueryInterface.
 *
 * @tparam Interfaces The interfaces the object serves.
 * @param object The object that derives the interfaces.
 * @param version The version, matched exactly.
 * @return The interface, or null when the object serves none by that name and version.
 */
template <typename... Interfaces, typename Object>
IInterface* FindModuleInterface(Object& object, std::string_view name, u32 version) {
  IInterface* found = nullptr;
  ((!found && name == Interfaces::kInterface.name && version == Interfaces::kInterface.version
        ? (found = static_cast<Interfaces*>(&object))
        : nullptr),
   ...);
  return found;
}

namespace detail {

/**
 * Returns the factory of the running app, or null before the app connects its modules and after it
 * shuts them down.
 */
REX_API IInterfaceFactory* GetAppInterfaceFactory();

/**
 * Returns the counter of GetAppInterfaceGeneration, which lives as long as the process.
 */
REX_API const std::atomic<u64>& GetAppInterfaceCounter();

/**
 * Returns the count of times the interfaces of the running app may have changed. Each call to
 * ResetAppInterfaces and each change of the app factory raises it.
 */
inline u64 GetAppInterfaceGeneration() {
  static constinit std::atomic<const std::atomic<u64>*> counter{nullptr};
  const std::atomic<u64>* kept = counter.load(std::memory_order_relaxed);
  if (kept == nullptr) {
    kept = &GetAppInterfaceCounter();
    counter.store(kept, std::memory_order_relaxed);
  }
  return kept->load();
}

/**
 * Makes every later AppInterfaces::Get ask the factory again. Call it after any change that makes
 * a module answer a lookup with a different interface, such as a module that retires its system
 * or a title that starts or stops serving its interfaces. Any thread.
 */
REX_API void ResetAppInterfaces();

/**
 * The interface of type T that AppInterfaces::Get found, kept until the generation changes. A
 * reader that races a change takes the slow path, so no call returns a pointer found before
 * ResetAppInterfaces or SetAPIFactory returned.
 *
 * @tparam T An interface declared with REX_DECLARE_INTERFACE.
 */
template <typename T>
class AppInterfaceSlot {
 public:
  /** Returns the kept interface, or the one the app factory serves now. */
  T* Get() {
    const u64 generation = GetAppInterfaceGeneration();
    const u32 before = sequence_.load();
    if ((before & 1) == 0 && generation_.load() == generation) {
      T* kept = interface_.load();
      if (kept && sequence_.load() == before) {
        return kept;
      }
    }
    IInterfaceFactory* factory = GetAppInterfaceFactory();
    T* found = factory ? factory->Get<T>() : nullptr;
    if (found) {
      std::lock_guard lock(mutex_);
      sequence_.fetch_add(1);
      generation_.store(generation);
      interface_.store(found);
      sequence_.fetch_add(1);
    }
    return found;
  }

 private:
  std::mutex mutex_;
  std::atomic<u32> sequence_{0};
  std::atomic<u64> generation_{0};
  std::atomic<T*> interface_{nullptr};
};

}  // namespace detail

/**
 * Reaches the interfaces of the running app from anywhere in the program. The first call that
 * finds an interface asks the host list, then the one module that lists the name, and keeps the
 * result. Later calls return it without asking, until the app factory changes or a module reports
 * a change through detail::ResetAppInterfaces. A call that finds nothing is not kept, so a module
 * that starts later is found.
 */
class AppInterfaces {
 public:
  /**
   * Finds an interface of the running app.
   *
   * @tparam T An interface declared with REX_DECLARE_INTERFACE.
   * @return The interface, or null when no app is running or nothing serves its name. A name
   *         served only at other versions stops the program with a message that gives the asked
   *         and the served versions and the SDK builds, as IInterfaceFactory::Find does.
   */
  template <typename T>
  static T* Get() {
    static detail::AppInterfaceSlot<T> slot;
    return slot.Get();
  }
};

/**
 * Finds an interface of the running app, as AppInterfaces::Get does. The pointer stays valid until
 * the app shuts down or the module that serves it retires or unloads, and the next call returns
 * the current one. A caller on a guest thread looks the interface up for each call. It returns null
 * when nothing serves the name, and stops the program when the name is served only at other
 * versions.
 *
 * @param T An interface declared with REX_DECLARE_INTERFACE.
 */
#define REX_INTERFACE(T) ::rex::AppInterfaces::Get<T>()

/** The symbol a module exports to hand over its interfaces. */
inline constexpr const char* kCreateInterfaceSymbol = "ReXCreateInterface";

/** The symbol a module exports to list its interfaces. */
inline constexpr const char* kEnumerateInterfacesSymbol = "ReXEnumerateInterfaces";

/**
 * The symbol a module exports to report the SDK build it was compiled against. The loader logs the
 * text and does not compare it. A module loads on the interface names and versions it serves and
 * requires.
 */
inline constexpr const char* kBuildIdentitySymbol = "ReXBuildIdentity";

/** The type of ReXCreateInterface. Returns null when the module serves no such interface. */
using CreateInterfaceFn = IInterface* (*)(const char* name, u32 version);

/** The type of ReXEnumerateInterfaces. Returns the total count and writes at most capacity. */
using EnumerateInterfacesFn = u32 (*)(InterfaceType* out, u32 capacity);

namespace detail {

/**
 * The identities of a list of interfaces, in the order given.
 *
 * @tparam Interfaces The interfaces, each declared with REX_DECLARE_INTERFACE or
 * REX_DECLARE_PRIVATE_INTERFACE.
 */
template <typename... Interfaces>
inline constexpr std::array<InterfaceType, sizeof...(Interfaces)> kInterfaceTypes{
    Interfaces::kInterface...};

/** Lists every interface a module serves, IModule first. */
inline std::vector<InterfaceType> ListServedInterfaces(const IModule& module) {
  std::vector<InterfaceType> types{IModule::kInterface};
  for (const InterfaceType& type : module.GetServedInterfaces()) {
    if (std::string_view(type.name) != IModule::kInterface.name) {
      types.push_back(type);
    }
  }
  return types;
}

template <typename ModuleClass>
IInterface* CreateModuleInterface(ModuleClass& module, std::string_view name, u32 version) {
  if (name == IModule::kInterface.name && version == IModule::kInterface.version) {
    return static_cast<IModule*>(&module);
  }
  return module.QueryInterface(name, version);
}

inline u32 EnumerateModuleInterfaces(const IModule& module, InterfaceType* out, u32 capacity) {
  const std::vector<InterfaceType> types = ListServedInterfaces(module);
  const u32 count = static_cast<u32>(types.size());
  for (u32 i = 0; i < count && i < capacity; ++i) {
    out[i] = types[i];
  }
  return count;
}

}  // namespace detail
}  // namespace rex

/**
 * Defines GetName of a Module class. Use once in a public section of the class body. A module whose
 * name is known only at run time overrides GetName instead. The name of a module in a library is
 * the name the library loads by. The load fails for another name.
 *
 * @code
 * inline constexpr rex::ModuleName kMyModule{"mymodule"};
 *
 * class MyModule final : public rex::Module {
 *  public:
 *   REX_MODULE_NAME(kMyModule)
 * };
 * @endcode
 *
 * @param name The module name, a ModuleName expression a constant can hold.
 */
#define REX_MODULE_NAME(name)                              \
  const ::rex::ModuleName& GetName() const override {      \
    static constexpr ::rex::ModuleName kModuleName = name; \
    return kModuleName;                                    \
  }

/**
 * Defines GetServedInterfaces and QueryInterface of a module class. Each interface is answered from
 * the object expression, which every QueryInterface evaluates again. Use once in a public section
 * of the class body, in place of REX_SERVES.
 *
 * @code
 * class MyModule final : public rex::Module {
 *  public:
 *   REX_MODULE_NAME(kMyModule)
 *   REX_SERVES_FROM(GetOrCreateService(), IMyService)
 *
 *  private:
 *   MyService& GetOrCreateService();
 * };
 * @endcode
 *
 * @param object An lvalue expression of a type that derives every interface listed.
 * @param ... The interfaces, each declared with REX_DECLARE_INTERFACE or
 * REX_DECLARE_PRIVATE_INTERFACE.
 */
#define REX_SERVES_FROM(object, ...)                                                           \
  ::std::span<const ::rex::InterfaceType> GetServedInterfaces() const override {               \
    return ::rex::detail::kInterfaceTypes<__VA_ARGS__>;                                        \
  }                                                                                            \
  ::rex::IInterface* QueryInterface(::std::string_view interface_name,                         \
                                    ::rex::u32 interface_version) override {                   \
    return ::rex::FindModuleInterface<__VA_ARGS__>(object, interface_name, interface_version); \
  }

/**
 * Defines GetServedInterfaces and QueryInterface of a module class that derives every interface it
 * serves besides IModule. Use once in a public section of the class body.
 *
 * @code
 * class MyModule final : public rex::Module, public IMyService {
 *  public:
 *   REX_MODULE_NAME(kMyModule)
 *   REX_SERVES(IMyService)
 * };
 * @endcode
 *
 * @param ... The interfaces, each declared with REX_DECLARE_INTERFACE or
 * REX_DECLARE_PRIVATE_INTERFACE.
 */
#define REX_SERVES(...) REX_SERVES_FROM(*this, __VA_ARGS__)

/**
 * Lists the interfaces a Module class requires (ModuleRequirements::required). For one the host and
 * the earlier batches do not serve, the module starts after every module of its batch that serves
 * it. Connect fails when neither the host, an earlier batch nor the batch serves one. REX_REQUIRES
 * takes public interfaces only. Connect never finds a private interface. Use once in the class
 * body, with or without REX_START_AFTER_INTERFACE and REX_START_AFTER_MODULE. A class that
 * overrides GetRequirements ignores REX_REQUIRES, REX_START_AFTER_INTERFACE and
 * REX_START_AFTER_MODULE.
 *
 * @code
 * class MyModule final : public rex::Module {
 *  public:
 *   REX_MODULE_NAME(kMyModule)
 *   REX_REQUIRES(rex::ISettingsRegistry, rex::ILogger)
 * };
 * @endcode
 *
 * @param ... The interfaces, each declared with REX_DECLARE_INTERFACE.
 */
#define REX_REQUIRES(...)                                                          \
  ::std::span<const ::rex::InterfaceType> GetRequiredInterfaces() const override { \
    return ::rex::detail::kInterfaceTypes<__VA_ARGS__>;                            \
  }

/**
 * Lists the interfaces whose modules start before a Module class. For one the host and the earlier
 * batches do not serve, the module starts after every module of its batch that serves it. A
 * missing one fails nothing. Use once in the class body, with or without REX_REQUIRES and
 * REX_START_AFTER_MODULE.
 *
 * @code
 * class MyModule final : public rex::Module {
 *  public:
 *   REX_MODULE_NAME(kMyModule)
 *   REX_START_AFTER_INTERFACE(rex::ui::IUISystem)
 * };
 * @endcode
 *
 * @param ... The interfaces, each declared with REX_DECLARE_INTERFACE or
 * REX_DECLARE_PRIVATE_INTERFACE.
 */
#define REX_START_AFTER_INTERFACE(...)                                              \
  ::std::span<const ::rex::InterfaceType> GetInitAfterInterfaces() const override { \
    return ::rex::detail::kInterfaceTypes<__VA_ARGS__>;                             \
  }

/**
 * Lists the modules a Module class starts after, by name (ModuleRequirements::after_modules), for
 * an order with no interface between the modules. The module starts after every other module of its
 * batch that has a listed name. A name no other module of its batch has must be the name of a
 * connected module, and adds no order. Connect fails for a name that neither has. Use once in the
 * class body, with or without REX_REQUIRES and REX_START_AFTER_INTERFACE.
 *
 * @code
 * class MyModule final : public rex::Module {
 *  public:
 *   REX_MODULE_NAME(kMyModule)
 *   REX_START_AFTER_MODULE(rex::modules::kUI)
 * };
 * @endcode
 *
 * @param ... The module names, each a ModuleName expression a constant can hold.
 */
#define REX_START_AFTER_MODULE(...)                                       \
  ::std::span<const ::rex::ModuleName> GetAfterModules() const override { \
    static constexpr ::rex::ModuleName kAfterModules[] = {__VA_ARGS__};   \
    return kAfterModules;                                                 \
  }

#define REX_DETAIL_COMPILED_GETTER_NAME(id) ReXGetModule_##id
#define REX_DETAIL_COMPILED_GETTER(id) REX_DETAIL_COMPILED_GETTER_NAME(id)

/**
 * Exports the module identity and its interfaces. Use once per module. In a target that
 * rexglue_add_module compiles into the program it defines only the function that hands the module
 * object to the module list of the program.
 *
 * @code
 * REX_DECLARE_MODULE(MyModule)
 * @endcode
 *
 * @param ModuleClass A class deriving from IModule, with a default constructor. One instance exists
 * as long as the library.
 */
#if defined(REX_COMPILED_MODULE)
#define REX_DECLARE_MODULE(ModuleClass)                               \
  namespace {                                                         \
  using ReXModuleType = ModuleClass;                                  \
  ReXModuleType& ReXModuleInstance() {                                \
    static ModuleClass instance;                                      \
    return instance;                                                  \
  }                                                                   \
  }                                                                   \
  extern "C" {                                                        \
  ::rex::IModule* REX_DETAIL_COMPILED_GETTER(REX_COMPILED_MODULE)() { \
    return &ReXModuleInstance();                                      \
  }                                                                   \
  }
#else
#define REX_DECLARE_MODULE(ModuleClass)                                                           \
  namespace {                                                                                     \
  using ReXModuleType = ModuleClass;                                                              \
  ReXModuleType& ReXModuleInstance() {                                                            \
    static ModuleClass instance;                                                                  \
    return instance;                                                                              \
  }                                                                                               \
  }                                                                                               \
  extern "C" REX_DETAIL_EXPORT const char* ReXBuildIdentity() {                                   \
    return REXGLUE_BUILD_IDENTITY;                                                                \
  }                                                                                               \
  extern "C" REX_DETAIL_EXPORT ::rex::IInterface* ReXCreateInterface(const char* name,            \
                                                                     ::rex::u32 version) {        \
    return ::rex::detail::CreateModuleInterface<ModuleClass>(ReXModuleInstance(), name, version); \
  }                                                                                               \
  extern "C" REX_DETAIL_EXPORT ::rex::u32 ReXEnumerateInterfaces(::rex::InterfaceType* out,       \
                                                                 ::rex::u32 capacity) {           \
    return ::rex::detail::EnumerateModuleInterfaces(ReXModuleInstance(), out, capacity);          \
  }
#endif
