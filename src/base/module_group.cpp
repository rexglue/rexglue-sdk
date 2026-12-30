#include "base/module_group.h"

#include <algorithm>
#include <array>
#include <format>
#include <atomic>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <ranges>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rex/platform/dynlib.h>
#include <rex/platform/file.h>

#include <rex/logging/logger.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/ui_thread.h>

#include "base/core_unload.h"
#include "base/library_name.h"
#include "base/process_control.h"

namespace rex {

namespace {

/** The build of the SDK this host was compiled from. */
constexpr std::string_view kHostBuild = REXGLUE_BUILD_IDENTITY;

struct Entry {
  platform::DynamicLibrary library;
  std::vector<InterfaceType> types;
  IModule* module = nullptr;
  CreateInterfaceFn create = nullptr;
  std::string label;
  /** The build the library reports, or empty when the library reports none. */
  std::string build;
  std::unique_ptr<IInterfaceFactory> factory;
  std::atomic<bool> connected = false;
  std::atomic<bool> inited = false;
  /**
   * True for an entry added to a group that is running, from the add until its Init returns Ok.
   * Lookups of other modules skip such an entry, but for those that name it in loaders.
   */
  std::atomic<bool> hidden = false;
  /** The add numbers of the entries whose start led Load to add this one, the direct one last. */
  std::vector<u64> loaders;
  /** The add numbers of the entries whose PreInit or Init called Load for this one. */
  std::vector<u64> users;
  /** True once Load was called for this one from outside every PreInit and Init. */
  bool loaded_outside = false;
  /** True for an entry Load added. Only such an entry unloads while the program runs. */
  bool by_load = false;
  /** True from the send of OnModuleLoad until the module leaves. */
  bool announced = false;
  /**
   * True from the unload of an entry whose code stays in memory until its removal or its next
   * start. Lookups skip it.
   */
  std::atomic<bool> retired = false;
  /** The position of the last retirement of the entry among all retirements of the group. */
  u64 retired_number = 0;
  /** True once a listed module that Load started early may use it. A failed Load leaves it. */
  bool kept = false;
  /** The position of the entry among all entries ever added to the group. */
  u64 add_number = 0;
  /** The position of the last Connect of the entry among all connects of the group. */
  u64 connect_number = 0;
  /** True for a module ConnectCore holds. A failed Connect or Init leaves it connected. */
  bool core = false;
  /** True from the return of PreInit until Disconnect. */
  bool preinited = false;
  /** True when a failed early Load undid PreInit, which Init then calls with pre_init false too. */
  bool preinit_again = false;
};

struct Served {
  IInterface* iface;
  InterfaceType type;
};

bool Matches(const InterfaceType& type, std::string_view name, u32 version) {
  return type.version == version && name == type.name;
}

/** Returns "version N" for one version, or "versions N, M" for more. */
std::string VersionsText(std::span<const u32> versions) {
  std::string text = versions.size() == 1 ? "version " : "versions ";
  for (size_t i = 0; i < versions.size(); ++i) {
    text += std::format("{}{}", i ? ", " : "", versions[i]);
  }
  return text;
}

/** Returns the type the entry lists under the name and version, or null. */
const InterfaceType* Listed(const Entry& entry, std::string_view name, u32 version) {
  for (const InterfaceType& type : entry.types) {
    if (Matches(type, name, version)) {
      return &type;
    }
  }
  return nullptr;
}

/** Asks the entry for a type it lists. The listed name ends in NUL, so it needs no copy. */
IInterface* Ask(Entry& entry, const InterfaceType& listed) {
  if (Matches(IModule::kInterface, listed.name, listed.version)) {
    return entry.module;
  }
  if (entry.create) {
    return entry.create(listed.name, listed.version);
  }
  return entry.module->QueryInterface(listed.name, listed.version);
}

/**
 * A requirement of a module waiting for Connect on another waiting module, which serves the
 * interface or has the name the module starts after.
 */
struct Wait {
  size_t server;           /**< The position of the other module among the waiting modules. */
  InterfaceType type;      /**< The interface, with a null name for a wait on a module name. */
  std::string_view module; /**< The module name the module starts after, empty for an interface. */
  bool required; /**< True for a required interface, false for one the module inits after. */
};

/**
 * Returns the message for a cycle among the waiting modules that have no place. Each of those
 * modules waits on another. The message gives each module of the cycle and the interface it waits
 * on.
 *
 * @param labels The labels of the waiting modules.
 * @param waits The requirements of each waiting module that another waiting module serves.
 * @param placed True for each waiting module that has a place.
 */
std::string CycleText(std::span<const std::string> labels, std::span<const std::vector<Wait>> waits,
                      const std::vector<bool>& placed) {
  constexpr size_t kUnseen = static_cast<size_t>(-1);
  size_t current = static_cast<size_t>(std::ranges::find(placed, false) - placed.begin());
  std::vector<size_t> seen_at(labels.size(), kUnseen);
  std::vector<size_t> path;
  std::vector<const Wait*> steps;
  while (seen_at[current] == kUnseen) {
    seen_at[current] = path.size();
    const Wait* wait = &*std::ranges::find_if(
        waits[current], [&](const Wait& candidate) { return !placed[candidate.server]; });
    path.push_back(current);
    steps.push_back(wait);
    current = wait->server;
  }
  const size_t first = seen_at[current];
  std::string names;
  std::string requirements;
  for (size_t i = first; i < path.size(); ++i) {
    names += std::format("{}'{}'", i == first ? "" : ", ", labels[path[i]]);
    const Wait& step = *steps[i];
    if (!step.module.empty()) {
      requirements += std::format(", '{}' starts after module '{}'", labels[path[i]], step.module);
    } else if (step.required) {
      requirements += std::format(", '{}' requires {} version {} from '{}'", labels[path[i]],
                                  step.type.name, step.type.version, labels[step.server]);
    } else {
      requirements += std::format(", '{}' starts after '{}' for {} version {}", labels[path[i]],
                                  labels[step.server], step.type.name, step.type.version);
    }
  }
  return std::format("the requirements of modules {} form a cycle{}", names, requirements);
}

/** Makes one error of several, with every message. */
void JoinErrors(std::vector<Error>& errors) {
  if (errors.size() < 2) {
    return;
  }
  Error all = errors.front();
  for (size_t i = 1; i < errors.size(); ++i) {
    all.message += "; " + errors[i].message;
    if (errors[i].category != all.category) {
      all.category = ErrorCategory::kModule;
    }
  }
  errors.clear();
  errors.push_back(std::move(all));
}

/** The error for a name of a setting that is not in the module list. */
Error UnknownModule(IModuleManager& modules, InterfaceType type, std::string_view setting,
                    std::string_view name) {
  std::vector<ModuleName> served = modules.FindDeclaredModules(type);
  if (auto* group = dynamic_cast<ModuleGroup*>(&modules)) {
    std::ranges::copy(group->FindOnDemandModules(type), std::back_inserter(served));
  }
  std::string list;
  for (const ModuleName& module : served) {
    list += list.empty() ? "" : ", ";
    list += module.GetText();
  }
  return Error(
      ErrorCategory::kConfig,
      std::format("{} gives '{}', which is not a module of this program. {}", setting, name,
                  list.empty() ? std::string("This program has no module for this setting")
                               : "The modules for this setting are " + list));
}

}  // namespace

namespace detail {

void FailModuleName(std::string_view text) {
  REX_FATAL("'{}' is not a module name", text);
}

ModuleLoadResult<IInterface> LoadModules(IModuleManager& modules, InterfaceType type,
                                         std::span<const ModuleName> names, bool first_only) {
  ModuleLoadResult<IInterface> loaded;
  for (const ModuleName& module : names) {
    if (Result<void> result = modules.Load(module); !result) {
      loaded.errors.push_back(std::move(result.error()));
      continue;
    }
    IInterface* iface = modules.FindInterface(module, type);
    if (!iface) {
      loaded.errors.emplace_back(ErrorCategory::kModule,
                                 std::format("module '{}' does not serve {} version {}",
                                             module.GetText(), type.name, type.version));
      continue;
    }
    loaded.interfaces.push_back(iface);
    if (first_only) {
      for (const Error& error : loaded.errors) {
        REXLOG_WARN("{}", error.message);
      }
      loaded.errors.clear();
      break;
    }
  }
  if (first_only) {
    JoinErrors(loaded.errors);
  }
  return loaded;
}

ModuleLoadResult<IInterface> LoadModules(IModuleManager& modules, InterfaceType type,
                                         const Setting<std::string>& setting, bool first_only) {
  const std::string text = setting.Get();
  if (string::Trim(text) == "none") {
    return {};
  }
  const std::span<const DeclaredModule> declared = modules.GetDeclaredModules();
  std::vector<ModuleName> wanted;
  std::vector<std::string_view> unknown;
  for (const auto part : std::views::split(std::string_view(text), ',')) {
    const std::string_view name = string::Trim(std::string_view(part.begin(), part.end()));
    if (name.empty() || name == "none") {
      continue;
    }
    const auto found = std::ranges::find_if(
        declared, [&](const DeclaredModule& module) { return module.name.GetText() == name; });
    if (found == declared.end()) {
      unknown.push_back(name);
    } else if (std::ranges::find(wanted, found->name) == wanted.end()) {
      wanted.push_back(found->name);
    }
  }
  if (!unknown.empty()) {
    if (setting.GetLayer() != SettingLayer::kFile) {
      return {{}, {UnknownModule(modules, type, setting.GetName(), unknown.front())}};
    }
    for (const std::string_view name : unknown) {
      REXLOG_WARN("{}", UnknownModule(modules, type, setting.GetName(), name).message);
    }
  }
  const bool use_declared = string::Trim(text).empty() || (wanted.empty() && !unknown.empty());
  if (use_declared) {
    wanted = modules.FindDeclaredModules(type);
    if (wanted.empty()) {
      ModuleLoadResult<IInterface> none;
      if (auto* group = dynamic_cast<ModuleGroup*>(&modules)) {
        none.errors = group->GetOpenErrors();
      }
      if (first_only) {
        JoinErrors(none.errors);
      }
      return none;
    }
  }
  return LoadModules(modules, type, wanted, first_only);
}

}  // namespace detail

struct ModuleGroup::State {
  /**
   * Guards entries, served and private_types. A lookup takes it shared. A change to a list and
   * RebuildPrivate take it exclusive and release it before any Connect, Init, Shutdown,
   * Disconnect or observer call, which look up interfaces themselves. The destructor takes no
   * lock. No lookup may overlap it. QueryInterface and ReXCreateInterface run under the shared
   * lock.
   */
  mutable std::shared_mutex mutex;
  std::vector<std::unique_ptr<Entry>> entries;
  std::vector<Served> served;
  std::function<void(IModule&, bool)> observer;
  std::unique_ptr<IInterfaceFactory> private_factory;
  bool connected = false;
  bool inited = false;
  u64 add_count = 0;
  u64 connect_count = 0;

  /** The group as IModuleManager, which PreInit takes. */
  IModuleManager* manager = nullptr;
  /** The thread that may call Register and Load. */
  std::thread::id thread = std::this_thread::get_id();
  std::vector<IModule*> registered;
  bool registry_open = false;
  /** The module list of the program. */
  std::vector<DeclaredModule> declared;
  /** The libraries of declared modules that no Load has taken yet. */
  std::vector<std::unique_ptr<Entry>> opened;
  /** The names of the declared libraries that could not be opened, with the error of each. */
  std::vector<std::pair<std::string, Error>> unopened;
  /** True from the first PreInit until the modules above the core stop. */
  bool loads_open = false;
  /** False when Init calls no PreInit. */
  bool pre_init = true;
  /** The number of Connect, Shutdown and Disconnect calls in progress. */
  u32 busy = 0;
  /** The number of Load calls in progress. */
  u32 load_depth = 0;
  /** The entries the Load calls in progress added, in order. */
  std::vector<Entry*> loaded;
  /** The entries whose PreInit or Init is running, outermost first. */
  std::vector<const Entry*> starting;
  /** The number of module events and checks in progress. */
  u32 delivering = 0;
  /** The error that fails the start of the program, set by a failed Load. */
  std::optional<Error> start_error;
  /** The number of retirements. */
  u64 retire_count = 0;
  /** Expires with the group, for the task that closes retired modules. */
  std::shared_ptr<const bool> alive = std::make_shared<const bool>(true);

  /** Hides an entry that joins a running group. Call under the exclusive lock. */
  void HideIfRunning(Entry& entry) const { entry.hidden = connected && inited; }

  /** Appends an entry to the list. Call under the exclusive lock. */
  void Append(std::unique_ptr<Entry> entry) {
    entry->add_number = add_count++;
    entries.push_back(std::move(entry));
  }

  /** Returns the first entry in list order that passes, or null. */
  template <typename Passes>
  Entry* FindFirst(Passes&& passes) const {
    for (const auto& entry : entries) {
      if (passes(*entry)) {
        return entry.get();
      }
    }
    return nullptr;
  }

  void StopEntry(Entry& entry) {
    ++busy;
    if (observer) {
      observer(*entry.module, false);
    }
    entry.module->Shutdown();
    entry.inited = false;
    --busy;
  }

  /** The private types of the host and of every module, rebuilt when either list changes. */
  std::vector<InterfaceType> private_types;

  void RebuildPrivate() {
    private_types.clear();
    for (const Served& host : served) {
      if (host.type.is_private) {
        private_types.push_back(host.type);
      }
    }
    for (const auto& entry : entries) {
      for (const InterfaceType& type : entry->types) {
        if (type.is_private) {
          private_types.push_back(type);
        }
      }
    }
  }

  bool IsPrivate(std::string_view name, u32 version) const {
    return std::ranges::any_of(
        private_types, [&](const InterfaceType& type) { return Matches(type, name, version); });
  }

  /**
   * Finds the first answer among the candidates in list order. Only a module that lists the name
   * is asked, so a name no candidate lists is not found.
   *
   * @param name The interface name.
   * @param version The interface version.
   * @param each Calls its argument for each candidate entry in order until that returns true.
   * @return The interface, or null.
   */
  template <typename Each>
  IInterface* Lookup(std::string_view name, u32 version, Each&& each) {
    IInterface* found = nullptr;
    each([&](Entry& entry) {
      if (const InterfaceType* listed = Listed(entry, name, version)) {
        found = Ask(entry, *listed);
      }
      return found != nullptr;
    });
    return found;
  }

  /** Collects the answer of every candidate that lists the name, in list order. */
  template <typename Each>
  std::vector<IInterface*> Collect(std::string_view name, u32 version, Each&& each) {
    std::vector<IInterface*> found;
    each([&](Entry& entry) {
      if (const InterfaceType* listed = Listed(entry, name, version)) {
        if (IInterface* iface = Ask(entry, *listed)) {
          found.push_back(iface);
        }
      }
      return false;
    });
    return found;
  }

  /**
   * Lists the versions other than the asked one at which the candidates serve a name.
   *
   * @param with_host True to look at the host list before the candidates.
   * @param allow_private True when the caller may find private interfaces.
   * @param each Calls its argument for each candidate entry in order until that returns true.
   * @return The other versions in the order first seen. Empty when a candidate lists the asked
   *         version or no candidate lists the name.
   */
  template <typename Each>
  std::vector<u32> OtherVersions(std::string_view name, u32 version, bool with_host,
                                 bool allow_private, Each&& each) const {
    std::vector<u32> versions;
    bool asked = false;
    const auto see = [&](const InterfaceType& type) {
      if ((type.is_private && !allow_private) || name != type.name) {
        return;
      }
      if (type.version == version) {
        asked = true;
      } else if (std::ranges::find(versions, type.version) == versions.end()) {
        versions.push_back(type.version);
      }
    };
    if (with_host) {
      for (const Served& host : served) {
        see(host.type);
      }
    }
    each([&](Entry& entry) {
      for (const InterfaceType& type : entry.types) {
        see(type);
      }
      return asked;
    });
    if (asked) {
      versions.clear();
    }
    return versions;
  }

  /**
   * Returns the build of the host and of every loaded library.
   *
   * @param pending A library that is loaded but not in the list yet, or null.
   */
  std::vector<std::pair<std::string_view, std::string_view>> Builds(
      const Entry* pending = nullptr) const {
    std::vector<std::pair<std::string_view, std::string_view>> builds{{"host", kHostBuild}};
    const auto add = [&](const Entry& entry) {
      if (entry.library) {
        builds.emplace_back(entry.label, entry.build.empty() ? std::string_view("unknown")
                                                             : std::string_view(entry.build));
      }
    };
    for (const auto& entry : entries) {
      add(*entry);
    }
    if (pending) {
      add(*pending);
    }
    return builds;
  }

  /** Returns the builds as "host X, label Y". */
  static std::string BuildsText(
      std::span<const std::pair<std::string_view, std::string_view>> builds) {
    std::string text;
    for (size_t i = 0; i < builds.size(); ++i) {
      text += std::format("{}{} {}", i ? ", " : "", builds[i].first, builds[i].second);
    }
    return text;
  }

  /**
   * Stops the program when a lookup that found nothing found the name at other versions. The
   * caller was built against an interface layout that nothing in the program serves.
   *
   * @param others The other versions, from OtherVersions.
   * @param caller The module that asked, or null for a lookup with no known module.
   */
  void StopOnVersionMiss(std::span<const u32> others, std::string_view name, u32 version,
                         const Entry* caller) const {
    if (others.empty()) {
      return;
    }
    REX_FATAL(
        "{} asked for {} version {}, which is served only at {}. Rebuild the program and its "
        "modules against the installed SDK. builds: {}",
        caller ? std::format("module '{}'", caller->label) : std::string("a lookup"), name, version,
        VersionsText(others), BuildsText(Builds()));
  }

  /**
   * Calls visit for each connected entry among the first limit entries in list order. Stops when
   * visit returns true.
   */
  auto EachBefore(size_t limit) const {
    return [this, limit](auto&& visit) {
      for (size_t i = 0; i < limit && i < entries.size(); ++i) {
        if (entries[i]->hidden || !entries[i]->connected) {
          continue;
        }
        if (visit(*entries[i])) {
          return;
        }
      }
    };
  }

  /** True when lookups of the module self skip the entry other. */
  static bool IsHiddenFrom(const Entry& other, const Entry& self) {
    return other.retired || (other.hidden && std::ranges::find(self.loaders, other.add_number) ==
                                                 self.loaders.end());
  }

  /**
   * Returns a function that calls visit for each entry a module can see. That is every entry before
   * it, and once the module is open every other connected entry. Stops when visit returns true.
   */
  auto EachVisible(const Entry& self, bool open) const {
    return [this, &self, open](auto&& visit) {
      for (const auto& other : entries) {
        if (other.get() == &self) {
          if (!open) {
            break;
          }
          continue;
        }
        if (IsHiddenFrom(*other, self) || (open && !other->connected)) {
          continue;
        }
        if (visit(*other)) {
          return;
        }
      }
    };
  }

  IInterface* FindBefore(size_t limit, std::string_view name, u32 version, bool allow_private) {
    if (!allow_private && IsPrivate(name, version)) {
      return nullptr;
    }
    for (const Served& host : served) {
      if (Matches(host.type, name, version)) {
        return host.iface;
      }
    }
    IInterface* found = Lookup(name, version, EachBefore(limit));
    if (!found) {
      StopOnVersionMiss(OtherVersions(name, version, true, allow_private, EachBefore(limit)), name,
                        version, nullptr);
    }
    return found;
  }

  /** Shuts down the inited members, the last in list order first. */
  template <typename Member>
  void ShutdownMembers(Member&& member) {
    for (;;) {
      Entry* last = nullptr;
      for (const auto& entry : entries) {
        if (entry->inited && member(*entry)) {
          last = entry.get();
        }
      }
      if (!last) {
        return;
      }
      StopEntry(*last);
    }
  }

  /** Disconnects the connected members, the last connected first. */
  template <typename Member>
  void DisconnectMembers(Member&& member) {
    for (;;) {
      Entry* last = nullptr;
      for (const auto& entry : entries) {
        if (entry->connected && member(*entry) &&
            (!last || entry->connect_number > last->connect_number)) {
          last = entry.get();
        }
      }
      if (!last) {
        return;
      }
      ++busy;
      last->module->Disconnect();
      last->connected = false;
      last->preinited = false;
      --busy;
    }
  }

  /** Removes the members, which must be disconnected, and closes their libraries, last first. */
  template <typename Member>
  void RemoveMembers(Member&& member) {
    std::vector<std::unique_ptr<Entry>> removed;
    {
      std::unique_lock lock(mutex);
      for (auto& entry : entries) {
        if (member(*entry)) {
          removed.push_back(std::move(entry));
        }
      }
      std::erase(entries, nullptr);
      RebuildPrivate();
    }
    ::rex::detail::ResetAppInterfaces();
    while (!removed.empty()) {
      removed.pop_back();
    }
  }

  static bool IsAboveCore(const Entry& entry) { return !entry.core; }

  void ShutdownAboveCore() {
    ShutdownMembers(IsAboveCore);
    inited = false;
  }

  void DisconnectAboveCore() {
    DisconnectMembers(IsAboveCore);
    connected = false;
  }

  void StopAboveCore() {
    loads_open = false;
    ShutdownAboveCore();
    DisconnectAboveCore();
  }

  void ShutdownAll() {
    ShutdownMembers([](const Entry&) { return true; });
    inited = false;
  }

  void DisconnectAll() {
    DisconnectMembers([](const Entry&) { return true; });
    connected = false;
  }

  class Prefix final : public IInterfaceFactory {
   public:
    Prefix(State& state, const Entry& self) : state_(state), self_(self) {}
    void Open() { open_ = true; }
    IInterface* Find(std::string_view name, u32 version) override {
      std::shared_lock lock(state_.mutex);
      IInterface* found = SearchLocked(name, version);
      if (!found && !state_.IsPrivate(name, version)) {
        state_.StopOnVersionMiss(OtherVersionsLocked(name, version), name, version, &self_);
      }
      return found;
    }
    std::vector<IInterface*> FindAll(std::string_view name, u32 version) override {
      std::shared_lock lock(state_.mutex);
      if (state_.IsPrivate(name, version)) {
        return {};
      }
      std::vector<IInterface*> found = state_.FindAllFor(self_, open_, name, version);
      if (found.empty()) {
        state_.StopOnVersionMiss(
            state_.OtherVersions(name, version, false, false, state_.EachVisible(self_, open_)),
            name, version, &self_);
      }
      return found;
    }

    /** Finds as Find does, and returns null for a name served only at other versions. */
    IInterface* Search(std::string_view name, u32 version) {
      std::shared_lock lock(state_.mutex);
      return SearchLocked(name, version);
    }

    /** Returns the other versions at which the host and the visible modules serve the name. */
    std::vector<u32> OtherVersions(std::string_view name, u32 version) const {
      std::shared_lock lock(state_.mutex);
      return OtherVersionsLocked(name, version);
    }

   private:
    IInterface* SearchLocked(std::string_view name, u32 version) {
      if (state_.IsPrivate(name, version)) {
        return nullptr;
      }
      return state_.FindFor(self_, open_, name, version);
    }

    std::vector<u32> OtherVersionsLocked(std::string_view name, u32 version) const {
      return state_.OtherVersions(name, version, true, false, state_.EachVisible(self_, open_));
    }

    State& state_;
    const Entry& self_;
    std::atomic<bool> open_ = false;
  };

  IInterface* FindFor(const Entry& self, bool open, std::string_view name, u32 version) {
    for (const Served& host : served) {
      if (Matches(host.type, name, version)) {
        return host.iface;
      }
    }
    return Lookup(name, version, EachVisible(self, open));
  }

  std::vector<IInterface*> FindAllFor(const Entry& self, bool open, std::string_view name,
                                      u32 version) {
    return Collect(name, version, EachVisible(self, open));
  }

  /**
   * Finds the interface of every module that serves it, and stops the program when none does and a
   * module serves the name at another version.
   */
  std::vector<IInterface*> FindAllEntries(std::string_view name, u32 version, bool allow_private) {
    std::vector<IInterface*> found = Collect(name, version, EachBefore(entries.size()));
    if (found.empty()) {
      StopOnVersionMiss(
          OtherVersions(name, version, false, allow_private, EachBefore(entries.size())), name,
          version, nullptr);
    }
    return found;
  }

  /**
   * Adds a line to an error message that names the build of the host and of every loaded library,
   * when they are not all the same. A mixed install is then named where the failure is.
   *
   * @param message The error message.
   * @param pending A library that is loaded but not in the list yet, or null.
   * @return The message, with the line when the builds differ.
   */
  std::string WithBuilds(std::string message, const Entry* pending = nullptr) const {
    const auto builds = Builds(pending);
    const bool same = std::ranges::all_of(
        builds, [&](const auto& build) { return build.second == builds.front().second; });
    if (same) {
      return message;
    }
    return message + "\nbuilds: " + BuildsText(builds);
  }

  /** True when a connected module that the lookups of self do not skip has the name. */
  bool IsModuleConnected(std::string_view name, const Entry& self) const {
    return std::ranges::any_of(entries, [&](const std::unique_ptr<Entry>& entry) {
      return entry->connected && !IsHiddenFrom(*entry, self) && entry->label == name;
    });
  }

  /**
   * Checks a name the entry starts after against the connected modules.
   *
   * @param entry The module that starts after the name.
   * @param name A name no other waiting module has.
   * @return Success when a connected module has the name, or an error that names a module that
   *         starts after itself or a name no connected module has.
   */
  Result<void> CheckAfterConnected(const Entry& entry, std::string_view name) const {
    if (IsModuleConnected(name, entry)) {
      return Ok();
    }
    if (name == entry.label) {
      return Err(ErrorCategory::kModule,
                 WithBuilds(std::format("module '{}' starts after itself", entry.label)));
    }
    return Err(ErrorCategory::kModule,
               WithBuilds(std::format("module '{}' starts after module '{}', and no module '{}' "
                                      "is connected",
                                      entry.label, name, name)));
  }

  Result<void> ConnectEntry(Entry& entry) {
    const ModuleRequirements requirements = entry.module->GetRequirements();
    for (const ModuleName& name : requirements.after_modules) {
      if (auto found = CheckAfterConnected(entry, name.GetText()); !found) {
        return found;
      }
    }
    auto prefix_owner = std::make_unique<Prefix>(*this, entry);
    Prefix& prefix = *prefix_owner;
    entry.factory = std::move(prefix_owner);
    for (const InterfaceType& required : requirements.required) {
      if (prefix.Search(required.name, required.version)) {
        continue;
      }
      const std::vector<u32> others = prefix.OtherVersions(required.name, required.version);
      const std::string reason =
          others.empty() ? std::string("which the host and the earlier modules do not serve")
                         : std::format("and the host and the earlier modules serve it only at {}",
                                       VersionsText(others));
      return Err(ErrorCategory::kModule,
                 WithBuilds(std::format("module '{}' requires {} version {}, {}", entry.label,
                                        required.name, required.version, reason)));
    }
    ++busy;
    auto connected_module = entry.module->Connect(prefix);
    --busy;
    if (!connected_module) {
      return Err(ErrorCategory::kModule,
                 WithBuilds(std::format("module '{}' failed to connect, {}", entry.label,
                                        connected_module.error().message)));
    }
    entry.connect_number = connect_count++;
    entry.connected = true;
    prefix.Open();
    return Ok();
  }

  /**
   * Moves an inited entry to the position after the last inited one, so that list order is the
   * order Init returned. No entry moves in front of a core entry. Call under the exclusive lock.
   */
  void MoveBehindInited(const Entry& entry) {
    const auto at = std::ranges::find_if(
        entries, [&](const std::unique_ptr<Entry>& other) { return other.get() == &entry; });
    auto to = at;
    while (to != entries.begin() && !(*std::prev(to))->inited && !(*std::prev(to))->core) {
      --to;
    }
    std::rotate(to, at, std::next(at));
  }

  Result<void> PreInitEntry(Entry& entry) {
    starting.push_back(&entry);
    auto prepared = entry.module->PreInit(*manager);
    starting.pop_back();
    if (!prepared) {
      return Err(ErrorCategory::kModule,
                 WithBuilds(std::format("module '{}' failed to preinit, {}", entry.label,
                                        prepared.error().message)));
    }
    entry.preinited = true;
    entry.preinit_again = false;
    return Ok();
  }

  Result<void> InitEntry(Entry& entry) {
    starting.push_back(&entry);
    auto started = entry.module->Init();
    starting.pop_back();
    if (!started) {
      return Err(ErrorCategory::kModule,
                 WithBuilds(std::format("module '{}' failed to init, {}", entry.label,
                                        started.error().message)));
    }
    {
      std::unique_lock lock(mutex);
      entry.inited = true;
      entry.hidden = false;
      MoveBehindInited(entry);
    }
    if (observer) {
      observer(*entry.module, true);
    }
    return Ok();
  }

  /** True when the host or a connected module serves the type. */
  bool ServedBeforeBatch(const InterfaceType& type) const {
    const auto matches = [&](const InterfaceType& served_type) {
      return Matches(served_type, type.name, type.version);
    };
    if (std::ranges::any_of(served, [&](const Served& host) { return matches(host.type); })) {
      return true;
    }
    return std::ranges::any_of(entries, [&](const std::unique_ptr<Entry>& entry) {
      return entry->connected && !entry->hidden && std::ranges::any_of(entry->types, matches);
    });
  }

  /**
   * Returns the positions among the waiting modules of those other than the user that list the
   * type, at its version when exact is true and at any version otherwise.
   *
   * @param slots The list positions of the waiting modules.
   * @param user The position of the needing module among the waiting modules.
   * @param type The required interface.
   * @param exact True to match the version too.
   */
  std::vector<size_t> FindWaitingServers(std::span<const size_t> slots, size_t user,
                                         const InterfaceType& type, bool exact) const {
    std::vector<size_t> found;
    for (size_t server = 0; server < slots.size(); ++server) {
      if (server == user) {
        continue;
      }
      const bool lists =
          std::ranges::any_of(entries[slots[server]]->types, [&](const InterfaceType& listed) {
            return exact ? Matches(listed, type.name, type.version)
                         : std::string_view(listed.name) == type.name;
          });
      if (lists) {
        found.push_back(server);
      }
    }
    return found;
  }

  /**
   * Orders the members that wait for Connect by their requirements. A module goes after every
   * waiting module that serves an interface it requires, unless the host or a connected module
   * serves that interface. When no waiting module serves the version it requires, the module goes
   * after every waiting module that serves the name at another version. A module goes after every
   * other waiting module with a name it starts after. When no other waiting module has that name, a
   * connected module must have it. Among the modules whose requirements are met, the earliest added
   * goes first.
   *
   * @return Success, or an error that lists the modules of a cycle and the requirement of each
   * step, that names a module that starts after itself, or that names a module no module has.
   */
  template <typename Member>
  Result<void> SortPending(Member&& member) {
    std::vector<size_t> slots;
    for (size_t i = 0; i < entries.size(); ++i) {
      if (!entries[i]->connected && !entries[i]->retired && member(*entries[i])) {
        slots.push_back(i);
      }
    }
    const size_t count = slots.size();
    std::vector<std::vector<Wait>> waits(count);
    for (size_t user = 0; user < count; ++user) {
      const ModuleRequirements requirements = entries[slots[user]]->module->GetRequirements();
      const std::array<std::pair<std::span<const InterfaceType>, bool>, 2> lists = {
          {{requirements.required, true}, {requirements.init_after, false}}};
      for (const auto& [types, required] : lists) {
        for (const InterfaceType& type : types) {
          if (ServedBeforeBatch(type)) {
            continue;
          }
          std::vector<size_t> servers = FindWaitingServers(slots, user, type, true);
          if (servers.empty()) {
            servers = FindWaitingServers(slots, user, type, false);
          }
          for (size_t server : servers) {
            waits[user].push_back({server, type, {}, required});
          }
        }
      }
      for (const ModuleName& module_name : requirements.after_modules) {
        const std::string_view name = module_name.GetText();
        const size_t before = waits[user].size();
        for (size_t server = 0; server < count; ++server) {
          if (server != user && entries[slots[server]]->label == name) {
            waits[user].push_back({server, {}, name, false});
          }
        }
        if (waits[user].size() == before) {
          if (auto found = CheckAfterConnected(*entries[slots[user]], name); !found) {
            return found;
          }
        }
      }
    }
    std::vector<bool> placed(count, false);
    std::vector<size_t> order;
    order.reserve(count);
    while (order.size() < count) {
      size_t next = count;
      for (size_t i = 0; i < count && next == count; ++i) {
        if (!placed[i] &&
            std::ranges::all_of(waits[i], [&](const Wait& wait) { return placed[wait.server]; })) {
          next = i;
        }
      }
      if (next == count) {
        std::vector<std::string> labels;
        labels.reserve(count);
        for (size_t slot : slots) {
          labels.push_back(entries[slot]->label);
        }
        return Err(ErrorCategory::kModule, CycleText(labels, waits, placed));
      }
      placed[next] = true;
      order.push_back(next);
    }
    std::unique_lock lock(mutex);
    std::vector<std::unique_ptr<Entry>> sorted;
    sorted.reserve(count);
    for (size_t index : order) {
      sorted.push_back(std::move(entries[slots[index]]));
    }
    for (size_t i = 0; i < count; ++i) {
      entries[slots[i]] = std::move(sorted[i]);
    }
    return Ok();
  }

  /**
   * Sorts the members that wait for Connect and connects them. A member added during a pass
   * connects too.
   */
  template <typename Member>
  Result<void> ConnectMembers(Member&& member) {
    if (auto sorted = SortPending(member); !sorted) {
      return sorted;
    }
    const auto waits = [&](const Entry& entry) {
      return !entry.connected && !entry.retired && member(entry);
    };
    while (Entry* entry = FindFirst(waits)) {
      if (auto connected_entry = ConnectEntry(*entry); !connected_entry) {
        return connected_entry;
      }
    }
    return Ok();
  }

  /** Calls PreInit of the uninited members above the core that have not had it, in list order. */
  template <typename Member>
  Result<void> PreInitMembers(Member&& member) {
    const auto waits = [&](const Entry& entry) {
      return !entry.core && !entry.preinited && !entry.inited && !entry.retired && member(entry);
    };
    while (Entry* entry = FindFirst(waits)) {
      if (start_error) {
        return std::unexpected(*start_error);
      }
      if (auto prepared = PreInitEntry(*entry); !prepared) {
        return prepared;
      }
    }
    return Ok();
  }

  /** Connects, preinits and inits one entry, as far as it has not come. */
  Result<void> StartEntry(Entry& entry) {
    const auto only = [&](const Entry& other) { return &other == &entry; };
    Result<void> result = ConnectMembers(only);
    if (result) {
      result = PreInitMembers(only);
    }
    if (result) {
      result = InitMembers(only);
    }
    return result;
  }

  static bool Contains(const std::vector<Entry*>& list, const Entry& entry) {
    return std::ranges::find(list, &entry) != list.end();
  }

  /** Returns the member of the list with the add number, or null. */
  static Entry* FindNumber(const std::vector<Entry*>& list, u64 add_number) {
    const auto found = std::ranges::find_if(
        list, [&](const Entry* entry) { return entry->add_number == add_number; });
    return found == list.end() ? nullptr : *found;
  }

  /**
   * Returns the member of leaving that serves an interface the user requires, when the user finds
   * that interface in it and the host does not serve it. Null when there is none.
   */
  Entry* FindRequiredAmong(const Entry& user, const std::vector<Entry*>& leaving) const {
    for (const InterfaceType& type : user.module->GetRequirements().required) {
      if (std::ranges::any_of(served, [&](const Served& host) {
            return Matches(host.type, type.name, type.version);
          })) {
        continue;
      }
      Entry* server = FindFirst([&](const Entry& other) {
        return &other != &user && other.connected && !IsHiddenFrom(other, user) &&
               Listed(other, type.name, type.version);
      });
      if (server && Contains(leaving, *server)) {
        return server;
      }
    }
    return nullptr;
  }

  /** Returns the running modules that serve IModuleEvents and are not among leaving. */
  std::vector<std::pair<const Entry*, IModuleEvents*>> Receivers(
      const std::vector<Entry*>& leaving) {
    std::shared_lock lock(mutex);
    std::vector<std::pair<const Entry*, IModuleEvents*>> receivers;
    for (const auto& entry : entries) {
      if (!entry->inited || entry->hidden || Contains(leaving, *entry)) {
        continue;
      }
      if (const InterfaceType* type =
              Listed(*entry, IModuleEvents::kInterface.name, IModuleEvents::kInterface.version)) {
        receivers.emplace_back(entry.get(), static_cast<IModuleEvents*>(Ask(*entry, *type)));
      }
    }
    return receivers;
  }

  /** Sends OnModuleUnload for each member of leaving, the last in list order first. */
  void SendUnload(const std::vector<Entry*>& leaving, bool announced_only) {
    const auto receivers = Receivers(leaving);
    std::vector<Entry*> ordered;
    for (const auto& entry : entries) {
      if (entry->inited && Contains(leaving, *entry) && (!announced_only || entry->announced)) {
        ordered.push_back(entry.get());
      }
    }
    ++delivering;
    for (auto module = ordered.rbegin(); module != ordered.rend(); ++module) {
      for (const auto& [entry, events] : receivers) {
        events->OnModuleUnload((*module)->module->GetName());
      }
      (*module)->announced = false;
    }
    --delivering;
  }

  /** True when a module that serves ICoreUnload answers the query with true. */
  bool AnyCoreUnload(bool (ICoreUnload::*query)() const) {
    std::vector<IInterface*> found;
    {
      std::shared_lock lock(mutex);
      found = FindAllEntries(ICoreUnload::kInterface.name, ICoreUnload::kInterface.version, true);
    }
    return std::ranges::any_of(found, [query](IInterface* unload) {
      return (static_cast<ICoreUnload*>(unload)->*query)();
    });
  }

  bool IsTitleLoaded() { return AnyCoreUnload(&ICoreUnload::IsTitleLoaded); }

  /** Closes what is retired, from a task posted now or when the loaded title has ended. */
  void CloseLater() {
    if (!IsTitleLoaded()) {
      PostCloseRetired();
      return;
    }
    std::vector<IInterface*> found;
    {
      std::shared_lock lock(mutex);
      found = FindAllEntries(ICoreUnload::kInterface.name, ICoreUnload::kInterface.version, true);
    }
    for (IInterface* unload : found) {
      static_cast<ICoreUnload*>(unload)->SetTitleEndHandler(
          [this, held = std::weak_ptr<const bool>(alive)] {
            if (!held.expired()) {
              PostCloseRetired();
            }
          });
    }
  }

  /** True when a started module serves IUIThread, so a posted task can wait in its queue. */
  bool HasUIQueue() const {
    return std::ranges::any_of(entries, [](const std::unique_ptr<Entry>& entry) {
      return entry->inited && entry->module->QueryInterface(IUIThread::kInterface.name,
                                                            IUIThread::kInterface.version);
    });
  }

  /** Marks the members retired. They must be shut down. Their code and objects stay. */
  void Retire(const std::vector<Entry*>& members) {
    {
      std::unique_lock lock(mutex);
      const u64 number = ++retire_count;
      for (Entry* entry : members) {
        entry->retired_number = number;
        entry->retired = true;
        entry->hidden = true;
      }
    }
    ::rex::detail::ResetAppInterfaces();
  }

  /**
   * Disconnects and removes the entries retired up to a retirement number and closes their
   * libraries.
   */
  void CloseRetired(u64 through) {
    if (!loads_open || busy != 0) {
      return;
    }
    if (IsTitleLoaded()) {
      CloseLater();
      return;
    }
    const auto retired = [through](const Entry& entry) {
      return entry.retired.load() && entry.retired_number <= through;
    };
    DisconnectMembers(retired);
    ++busy;
    RemoveMembers(retired);
    --busy;
  }

  /**
   * Posts a task to the UI thread that closes what is retired now, after the work posted before
   * it. Without a UI the task runs inside this call and closes nothing.
   */
  void PostCloseRetired() {
    IUIThread* ui = nullptr;
    for (const Served& host : served) {
      if (Matches(host.type, IUIThread::kInterface.name, IUIThread::kInterface.version)) {
        ui = static_cast<IUIThread*>(host.iface);
      }
    }
    if (!ui) {
      return;
    }
    ++busy;
    ui->PostTask([this, held = std::weak_ptr<const bool>(alive), through = retire_count] {
      if (!held.expired()) {
        CloseRetired(through);
      }
    });
    --busy;
  }

  /**
   * Unloads what Load added among added. One that started for a listed module stays, unless the
   * module that added it or a module it requires leaves. A listed module that uses a leaving one
   * sets start_error and nothing unloads.
   */
  void Discard(const std::vector<Entry*>& added) {
    std::vector<Entry*> leaving;
    for (Entry* entry : added) {
      if (entry->by_load && !entry->kept) {
        leaving.push_back(entry);
      }
    }
    for (bool grew = true; grew;) {
      grew = false;
      for (Entry* entry : added) {
        if (!entry->by_load || Contains(leaving, *entry)) {
          continue;
        }
        if ((!entry->loaders.empty() && FindNumber(leaving, entry->loaders.back())) ||
            FindRequiredAmong(*entry, leaving)) {
          leaving.push_back(entry);
          grew = true;
        }
      }
    }
    for (Entry* listed : added) {
      if (listed->by_load) {
        continue;
      }
      Entry* used = FindRequiredAmong(*listed, leaving);
      for (Entry* entry : leaving) {
        if (!used && std::ranges::find(entry->users, listed->add_number) != entry->users.end()) {
          used = entry;
        }
      }
      if (used) {
        if (!start_error) {
          start_error = Error{ErrorCategory::kModule,
                              std::format("module '{}' of the module list requires module '{}', "
                                          "which a failed Load unloads",
                                          listed->label, used->label)};
        }
        return;
      }
    }
    SendUnload(leaving, inited);
    const auto member = [&](const Entry& entry) { return Contains(leaving, entry); };
    const bool retire = inited || HasUIQueue();
    ShutdownMembers(member);
    if (retire) {
      Retire(leaving);
      CloseLater();
      return;
    }
    DisconnectMembers(member);
    ++busy;
    RemoveMembers(member);
    --busy;
  }

  /** Discards what Load added after the mark. */
  void UnloadSince(size_t mark) {
    const std::vector<Entry*> added(loaded.begin() + static_cast<std::ptrdiff_t>(mark),
                                    loaded.end());
    loaded.resize(mark);
    Discard(added);
  }

  /**
   * Sends OnModuleLoad for the running modules Load added, in list order. An error of a receiver
   * unloads all of them.
   */
  Result<void> Announce(const std::vector<Entry*>& added) {
    std::vector<Entry*> ordered;
    for (const auto& entry : entries) {
      if (entry->by_load && entry->inited && Contains(added, *entry)) {
        ordered.push_back(entry.get());
      }
    }
    for (Entry* module : ordered) {
      module->announced = true;
      const ModuleName& name = module->module->GetName();
      for (const auto& [entry, events] : Receivers({module})) {
        ++delivering;
        const Result<void> taken = events->OnModuleLoad(name);
        --delivering;
        if (!taken) {
          Error error{taken.error().category,
                      std::format("module '{}' failed to load, module '{}' refused it, {}",
                                  module->label, entry->label, taken.error().message)};
          Discard(ordered);
          return std::unexpected(std::move(error));
        }
      }
    }
    return Ok();
  }

  /** Records who called Load for the entry. */
  void CountUser(Entry& entry) {
    std::unique_lock lock(mutex);
    if (starting.empty()) {
      entry.loaded_outside = true;
    } else if (std::ranges::find(entry.users, starting.back()->add_number) == entry.users.end()) {
      entry.users.push_back(starting.back()->add_number);
    }
  }

  /**
   * Disconnects a retired entry and moves it to the end of the list, so that it starts again as an
   * added one.
   */
  void Revive(Entry& entry) {
    if (entry.connected) {
      ++busy;
      entry.module->Disconnect();
      entry.connected = false;
      entry.preinited = false;
      --busy;
    }
    std::unique_lock lock(mutex);
    entry.retired = false;
    entry.hidden = true;
    entry.kept = false;
    entry.loaded_outside = false;
    entry.users.clear();
    entry.loaders.clear();
    const auto at = std::ranges::find_if(
        entries, [&](const std::unique_ptr<Entry>& other) { return other.get() == &entry; });
    std::rotate(at, std::next(at), entries.end());
  }

  /** Unloads a module Load added, and the modules only it loaded. */
  Result<void> UnloadModule(const ModuleName& name) {
    const std::string_view text = name.GetText();
    if (!loads_open || !inited || busy != 0 || load_depth != 0 || delivering != 0) {
      return Err(ErrorCategory::kRuntime,
                 std::format("module '{}' cannot be unloaded now, modules unload while the "
                             "program runs and never from PreInit, Init, Connect, Shutdown, "
                             "Disconnect or a module event",
                             text));
    }
    Entry* target = FindFirst(
        [&](const Entry& entry) { return entry.inited && !entry.retired && entry.label == text; });
    if (!target) {
      return Err(ErrorCategory::kNotFound, std::format("no module '{}' is running", text));
    }
    if (!target->by_load) {
      return Err(
          ErrorCategory::kModule,
          std::format("module '{}' is of the module list and stays for the whole run", text));
    }
    if (AnyCoreUnload(&ICoreUnload::IsTitleChanging)) {
      return Err(
          ErrorCategory::kRuntime,
          std::format("module '{}' cannot be unloaded while a title launches or unloads", text));
    }
    std::vector<Entry*> leaving{target};
    for (bool grew = true; grew;) {
      grew = false;
      for (const auto& entry : entries) {
        if (!entry->by_load || !entry->inited || entry->loaded_outside || entry->users.empty() ||
            Contains(leaving, *entry)) {
          continue;
        }
        if (std::ranges::all_of(entry->users,
                                [&](u64 user) { return FindNumber(leaving, user) != nullptr; })) {
          leaving.push_back(entry.get());
          grew = true;
        }
      }
    }
    for (const auto& entry : entries) {
      if (!entry->inited || Contains(leaving, *entry)) {
        continue;
      }
      if (const Entry* required = FindRequiredAmong(*entry, leaving)) {
        return Err(ErrorCategory::kModule,
                   std::format("module '{}' cannot be unloaded, module '{}' requires module '{}'",
                               text, entry->label, required->label));
      }
    }
    const auto receivers = Receivers(leaving);
    for (Entry* module : leaving) {
      for (const auto& [entry, events] : receivers) {
        ++delivering;
        const Result<void> allowed = events->CheckModuleUnload(module->module->GetName());
        --delivering;
        if (!allowed) {
          return Err(allowed.error().category,
                     std::format("module '{}' cannot be unloaded, module '{}' refused, {}",
                                 module->label, entry->label, allowed.error().message));
        }
      }
    }
    SendUnload(leaving, false);
    Retire(leaving);
    for (Entry* module : leaving) {
      StopEntry(*module);
    }
    CloseLater();
    return Ok();
  }

  /** Returns an error for a call from a thread that may not change the module list. */
  Result<void> CheckThread(std::string_view call, std::string_view name) const {
    if (std::this_thread::get_id() == thread) {
      return Ok();
    }
    return Err(ErrorCategory::kRuntime,
               std::format("{} of module '{}' runs on the UI thread only, call it through "
                           "rex::IUIThread::RunSynchronous",
                           call, name));
  }

  /** Returns an error when the name is that of a module whose PreInit or Init is running. */
  Result<void> CheckLoadCycle(std::string_view name) const {
    const auto first =
        std::ranges::find_if(starting, [&](const Entry* entry) { return entry->label == name; });
    if (first == starting.end()) {
      return Ok();
    }
    if (std::next(first) == starting.end()) {
      return Err(ErrorCategory::kModule, std::format("module '{}' loads itself", name));
    }
    std::string names;
    for (auto entry = first; entry != starting.end(); ++entry) {
      names += std::format("{}'{}'", names.empty() ? "" : ", ", (*entry)->label);
    }
    return Err(ErrorCategory::kModule, std::format("the modules {} load each other", names));
  }

  /** Returns an entry for a module compiled into the program. */
  static std::unique_ptr<Entry> MakeEntry(IModule& module) {
    auto entry = std::make_unique<Entry>();
    entry->module = &module;
    entry->types = detail::ListServedInterfaces(module);
    entry->label = std::string(module.GetName().GetText());
    return entry;
  }

  /** Returns an entry for the module of a library, which is not in the list yet. */
  Result<std::unique_ptr<Entry>> OpenLibrary(std::string_view module_name) const;

  /** Returns the entry of an opened library, taken out of opened, or opens the library. */
  Result<std::unique_ptr<Entry>> TakeLibrary(std::string_view module_name) {
    const auto found = std::ranges::find_if(
        opened, [&](const std::unique_ptr<Entry>& entry) { return entry->label == module_name; });
    if (found == opened.end()) {
      return OpenLibrary(module_name);
    }
    std::unique_ptr<Entry> entry = std::move(*found);
    opened.erase(found);
    return entry;
  }

  /**
   * Returns the entry of a library in the list or in opened, which it opens on the first call. Null
   * when the library cannot be opened.
   */
  const Entry* OpenDeclared(std::string_view module_name) {
    const auto labeled = [&](const Entry& entry) { return entry.label == module_name; };
    if (const Entry* listed = FindFirst(labeled)) {
      return listed;
    }
    for (const auto& entry : opened) {
      if (labeled(*entry)) {
        return entry.get();
      }
    }
    if (std::ranges::any_of(unopened,
                            [&](const auto& failure) { return failure.first == module_name; })) {
      return nullptr;
    }
    auto library = OpenLibrary(module_name);
    if (!library) {
      REXLOG_WARN("{}", library.error().message);
      unopened.emplace_back(module_name, std::move(library.error()));
      return nullptr;
    }
    opened.push_back(std::move(*library));
    return opened.back().get();
  }

  /** Returns the declared modules that serve an interface and pass, in list order. */
  template <typename Passes>
  std::vector<ModuleName> FindServing(InterfaceType type, Passes&& passes) {
    std::vector<ModuleName> found;
    for (const DeclaredModule& module : declared) {
      if (!passes(module)) {
        continue;
      }
      const IModule* object = module.compiled_in;
      if (!object) {
        const auto registration = std::ranges::find_if(
            registered, [&](const IModule* other) { return other->GetName() == module.name; });
        if (registration != registered.end()) {
          object = *registration;
        }
      }
      std::vector<InterfaceType> types;
      if (object) {
        types = detail::ListServedInterfaces(*object);
      } else if (const Entry* entry = OpenDeclared(module.name.GetText())) {
        types = entry->types;
      }
      if (std::ranges::any_of(types, [&](const InterfaceType& served) {
            return Matches(served, type.name, type.version);
          })) {
        found.push_back(module.name);
      }
    }
    return found;
  }

  /** Inits the uninited members in list order, those added during the pass too. */
  template <typename Member>
  Result<void> InitMembers(Member&& member) {
    const auto waits = [&](const Entry& entry) {
      return !entry.inited && !entry.retired && member(entry);
    };
    while (Entry* entry = FindFirst(waits)) {
      if (start_error) {
        return std::unexpected(*start_error);
      }
      if (entry->preinit_again) {
        if (auto prepared = PreInitEntry(*entry); !prepared) {
          return prepared;
        }
      }
      if (auto started = InitEntry(*entry); !started) {
        return started;
      }
    }
    return Ok();
  }

  Result<void> ConnectPending() {
    if (auto result = ConnectMembers([](const Entry&) { return true; }); !result) {
      StopAboveCore();
      return result;
    }
    connected = true;
    return Ok();
  }

  Result<void> InitPending() {
    start_error.reset();
    const auto all = [](const Entry&) { return true; };
    Result<void> result = InitMembers([](const Entry& entry) { return entry.core; });
    if (result) {
      loads_open = true;
      if (pre_init) {
        result = PreInitMembers(all);
      }
    }
    if (result) {
      result = InitMembers(all);
    }
    if (start_error) {
      result = std::unexpected(*start_error);
    }
    if (!result) {
      StopAboveCore();
      return result;
    }
    inited = true;
    return Ok();
  }

  /**
   * Starts a batch added to a connected group, as far as the group has come. A failure shuts down,
   * disconnects and removes the batch and every module added since.
   *
   * @param first The add number of the first module of the batch.
   * @param end The add number after the last module of the batch.
   */
  Result<void> Settle(u64 first, u64 end) {
    if (!connected) {
      return Ok();
    }
    const auto in_batch = [first, end](const Entry& entry) {
      return entry.add_number >= first && entry.add_number < end;
    };
    Result<void> result = ConnectMembers(in_batch);
    if (result && inited && pre_init) {
      result = PreInitMembers(in_batch);
    }
    if (result && inited) {
      result = InitMembers(in_batch);
    }
    if (!result) {
      const auto since = [first](const Entry& entry) { return entry.add_number >= first; };
      ShutdownMembers(since);
      DisconnectMembers(since);
      RemoveMembers(since);
    }
    return result;
  }
};

Result<std::unique_ptr<Entry>> ModuleGroup::State::OpenLibrary(std::string_view module_name) const {
  std::vector<std::filesystem::path> folders;
  const std::filesystem::path file =
      detail::FindLibraryFile(detail::ModuleFileName(module_name), folders);
  if (file.empty()) {
    std::string tried;
    for (const std::filesystem::path& folder : folders) {
      tried += std::format("{}'{}'", tried.empty() ? "" : ", ", rex::string::PathToUTF8(folder));
    }
    return Err<std::unique_ptr<Entry>>(
        ErrorCategory::kNotFound, std::format("module '{}' not found in {}", module_name, tried));
  }
  auto entry = std::make_unique<Entry>();
  entry->label = std::string(module_name);
  if (!entry->library.Load(file, platform::SymbolResolution::kImmediate)) {
    return Err<std::unique_ptr<Entry>>(
        ErrorCategory::kModule,
        WithBuilds(std::format("module '{}' failed to load from '{}', {}", module_name,
                               rex::string::PathToUTF8(file), entry->library.GetLastError())));
  }
  using IdentityFn = const char* (*)();
  if (auto identity = entry->library.GetSymbol<IdentityFn>(kBuildIdentitySymbol)) {
    if (const char* build = identity()) {
      entry->build = build;
    }
  }
  auto create = entry->library.GetSymbol<CreateInterfaceFn>(kCreateInterfaceSymbol);
  auto enumerate = entry->library.GetSymbol<EnumerateInterfacesFn>(kEnumerateInterfacesSymbol);
  if (!create || !enumerate) {
    return Err<std::unique_ptr<Entry>>(
        ErrorCategory::kModule,
        WithBuilds(std::format("module '{}' exports no {}", module_name,
                               create ? kEnumerateInterfacesSymbol : kCreateInterfaceSymbol),
                   entry.get()));
  }
  std::vector<InterfaceType> types(enumerate(nullptr, 0));
  enumerate(types.data(), static_cast<u32>(types.size()));
  const bool serves_module = std::ranges::any_of(types, [](const InterfaceType& type) {
    return Matches(IModule::kInterface, type.name, type.version);
  });
  if (!serves_module) {
    const auto other = std::ranges::find_if(types, [](const InterfaceType& type) {
      return std::string_view(type.name) == IModule::kInterface.name;
    });
    const std::string reason =
        other == types.end()
            ? std::format("module '{}' does not serve {}", module_name, IModule::kInterface.name)
            : std::format("module '{}' serves {} version {}, and this host requires version {}",
                          module_name, IModule::kInterface.name, other->version,
                          IModule::kInterface.version);
    return Err<std::unique_ptr<Entry>>(ErrorCategory::kModule, WithBuilds(reason, entry.get()));
  }
  entry->types = types;
  entry->create = create;
  entry->module =
      static_cast<IModule*>(create(IModule::kInterface.name, IModule::kInterface.version));
  if (!entry->module) {
    return Err<std::unique_ptr<Entry>>(
        ErrorCategory::kModule,
        WithBuilds(std::format("module '{}' returned no {}", module_name, IModule::kInterface.name),
                   entry.get()));
  }
  if (entry->module->GetName().GetText() != module_name) {
    return Err<std::unique_ptr<Entry>>(
        ErrorCategory::kModule,
        WithBuilds(std::format("library '{}' serves module '{}', the names must match", module_name,
                               entry->module->GetName().GetText()),
                   entry.get()));
  }
  REXLOG_INFO(
      "module '{}' loaded from '{}', SDK build {}", module_name, rex::string::PathToUTF8(file),
      entry->build.empty() ? std::string_view("unknown build") : std::string_view(entry->build));
  return entry;
}

namespace {

class PrivateFactory final : public IInterfaceFactory {
 public:
  explicit PrivateFactory(std::function<IInterface*(std::string_view, u32)> find,
                          std::function<std::vector<IInterface*>(std::string_view, u32)> find_all)
      : find_(std::move(find)), find_all_(std::move(find_all)) {}

  IInterface* Find(std::string_view name, u32 version) override { return find_(name, version); }
  std::vector<IInterface*> FindAll(std::string_view name, u32 version) override {
    return find_all_(name, version);
  }

 private:
  std::function<IInterface*(std::string_view, u32)> find_;
  std::function<std::vector<IInterface*>(std::string_view, u32)> find_all_;
};

}  // namespace

ModuleGroup::ModuleGroup() : state_(std::make_unique<State>()) {
  State* state = state_.get();
  state_->private_factory = std::make_unique<PrivateFactory>(
      [state](std::string_view name, u32 version) {
        std::shared_lock lock(state->mutex);
        return state->FindBefore(state->entries.size(), name, version, true);
      },
      [state](std::string_view name, u32 version) {
        std::shared_lock lock(state->mutex);
        return state->FindAllEntries(name, version, true);
      });
  state_->manager = this;
  state_->served.push_back({static_cast<IModuleManager*>(this), IModuleManager::kInterface});
  state_->served.push_back({&REX_SETTINGS(), ISettingsRegistry::kInterface});
  state_->served.push_back({&REX_LOGGER(), ILogger::kInterface});
  state_->served.push_back({&GetProcessSettingsControl(), ISettingsRegistryControl::kInterface});
  state_->served.push_back({&GetProcessLoggerControl(), ILoggerControl::kInterface});
  state_->RebuildPrivate();
}

ModuleGroup::~ModuleGroup() {
  state_->ShutdownAll();
  state_->DisconnectAll();
  state_->private_types.clear();
  while (!state_->entries.empty()) {
    state_->entries.pop_back();
  }
  state_->opened.clear();
}

void ModuleGroup::Serve(IInterface& iface, InterfaceType type) {
  std::unique_lock lock(state_->mutex);
  state_->served.push_back({&iface, type});
  state_->RebuildPrivate();
}

Result<void> ModuleGroup::Add(IModule& module) {
  auto entry = State::MakeEntry(module);
  u64 first = 0;
  {
    std::unique_lock lock(state_->mutex);
    first = state_->add_count;
    state_->HideIfRunning(*entry);
    state_->Append(std::move(entry));
    state_->RebuildPrivate();
  }
  return state_->Settle(first, first + 1);
}

Result<void> ModuleGroup::Add(std::span<IModule* const> modules) {
  u64 first = 0;
  u64 end = 0;
  {
    std::unique_lock lock(state_->mutex);
    first = state_->add_count;
    for (IModule* module : modules) {
      state_->Append(State::MakeEntry(*module));
    }
    end = state_->add_count;
    state_->RebuildPrivate();
  }
  return state_->Settle(first, end);
}

size_t ModuleGroup::GetModuleCount() const {
  return state_->entries.size();
}

Result<void> ModuleGroup::ConnectCore() {
  State& state = *state_;
  if (auto connected = state.ConnectPending(); !connected) {
    return connected;
  }
  for (const auto& entry : state.entries) {
    entry->core = true;
  }
  state.registry_open = true;
  state.connected = false;
  state.inited = false;
  return Ok();
}

void ModuleGroup::UnloadNonCoreModules(const std::function<void()>& stopped) {
  state_->registry_open = false;
  state_->StopAboveCore();
  if (stopped) {
    stopped();
  }
}

void ModuleGroup::RemoveUnloaded() {
  state_->RemoveMembers(State::IsAboveCore);
  state_->opened.clear();
  state_->unopened.clear();
  state_->registered.clear();
  state_->registry_open = true;
}

void ModuleGroup::Observe(std::function<void(IModule&, bool)> observer) {
  state_->observer = std::move(observer);
}

Result<void> ModuleGroup::Load(std::string_view module_name) {
  if (std::ranges::any_of(state_->entries, [&](const std::unique_ptr<Entry>& entry) {
        return static_cast<bool>(entry->library) && !entry->retired && entry->label == module_name;
      })) {
    return Ok();
  }
  auto entry = state_->TakeLibrary(module_name);
  if (!entry) {
    return std::unexpected(std::move(entry.error()));
  }
  u64 first = 0;
  {
    std::unique_lock lock(state_->mutex);
    first = state_->add_count;
    state_->HideIfRunning(**entry);
    state_->Append(std::move(*entry));
    state_->RebuildPrivate();
  }
  return state_->Settle(first, first + 1);
}

void ModuleGroup::SetDeclaredModules(std::vector<DeclaredModule> modules) {
  state_->declared = std::move(modules);
}

std::span<const DeclaredModule> ModuleGroup::GetDeclaredModules() const {
  return state_->declared;
}

std::vector<ModuleName> ModuleGroup::FindDeclaredModules(InterfaceType type) {
  return state_->FindServing(type, [](const DeclaredModule& module) {
    return !module.is_required && !module.is_on_demand;
  });
}

std::vector<ModuleName> ModuleGroup::FindOnDemandModules(InterfaceType type) {
  return state_->FindServing(type,
                             [](const DeclaredModule& module) { return module.is_on_demand; });
}

std::vector<Error> ModuleGroup::GetOpenErrors() const {
  std::vector<Error> errors;
  for (const auto& [name, error] : state_->unopened) {
    if (std::ranges::any_of(state_->declared, [&](const DeclaredModule& module) {
          return module.name.GetText() == name && !module.is_required && !module.is_on_demand;
        })) {
      errors.push_back(error);
    }
  }
  return errors;
}

Result<void> ModuleGroup::Register(IModule& module) {
  State& state = *state_;
  const std::string_view name = module.GetName().GetText();
  if (auto allowed = state.CheckThread("Register", name); !allowed) {
    return allowed;
  }
  if (!state.registry_open) {
    return Err(ErrorCategory::kRuntime,
               std::format("module '{}' cannot be registered before the core modules connect or "
                           "while the modules above core are unloaded",
                           name));
  }
  const auto taken = [&](const IModule* other) {
    return other != &module && other->GetName().GetText() == name;
  };
  if (std::ranges::any_of(state.registered, taken) ||
      std::ranges::any_of(state.entries, [&](const std::unique_ptr<Entry>& entry) {
        return taken(entry->module);
      })) {
    return Err(ErrorCategory::kModule,
               std::format("module '{}' cannot be registered, another module has the name", name));
  }
  if (std::ranges::find(state.registered, &module) == state.registered.end()) {
    state.registered.push_back(&module);
  }
  return Ok();
}

Result<void> ModuleGroup::Load(ModuleName name) {
  State& state = *state_;
  const std::string_view text = name.GetText();
  if (auto allowed = state.CheckThread("Load", text); !allowed) {
    return allowed;
  }
  if (!state.loads_open || state.busy != 0) {
    return Err(ErrorCategory::kRuntime,
               std::format("module '{}' cannot be loaded now, modules load from the first PreInit "
                           "of a run on and never from Connect, Shutdown or Disconnect",
                           text));
  }
  if (Entry* running = state.FindFirst([&](const Entry& entry) {
        return entry.inited && !entry.retired && entry.label == text;
      })) {
    state.CountUser(*running);
    return Ok();
  }
  if (auto cycle = state.CheckLoadCycle(text); !cycle) {
    return cycle;
  }
  const size_t mark = state.loaded.size();
  Entry* entry =
      state.FindFirst([&](const Entry& other) { return !other.retired && other.label == text; });
  const bool listed = entry != nullptr;
  if (!listed) {
    entry =
        state.FindFirst([&](const Entry& other) { return other.retired && other.label == text; });
    std::unique_ptr<Entry> added;
    if (entry) {
      state.Revive(*entry);
    } else {
      const auto found = std::ranges::find_if(
          state.registered, [&](const IModule* module) { return module->GetName() == name; });
      if (found != state.registered.end()) {
        added = State::MakeEntry(**found);
      } else {
        auto library = state.TakeLibrary(text);
        if (!library) {
          return std::unexpected(std::move(library.error()));
        }
        added = std::move(*library);
      }
      entry = added.get();
      added->by_load = true;
      added->hidden = true;
    }
    {
      std::unique_lock lock(state.mutex);
      for (const Entry* loader : state.starting) {
        entry->loaders.push_back(loader->add_number);
      }
      if (added) {
        state.Append(std::move(added));
        state.RebuildPrivate();
      }
    }
    state.loaded.push_back(entry);
  }
  state.CountUser(*entry);
  const bool preinited = entry->preinited;
  ++state.load_depth;
  Result<void> result = state.StartEntry(*entry);
  --state.load_depth;
  if (!result) {
    state.UnloadSince(mark);
    if (listed) {
      entry->preinited = preinited;
      entry->preinit_again = !preinited && !state.pre_init;
    }
  } else if (listed) {
    state.loaded.push_back(entry);
    for (Entry* other : state.loaded) {
      if (other->inited) {
        other->kept = true;
      }
    }
  }
  if (state.load_depth == 0) {
    const std::vector<Entry*> added = std::move(state.loaded);
    state.loaded.clear();
    if (result) {
      ::rex::detail::ResetAppInterfaces();
      if (state.inited) {
        result = state.Announce(added);
      }
    }
  }
  return result;
}

Result<void> ModuleGroup::Unload(ModuleName name) {
  if (auto allowed = state_->CheckThread("Unload", name.GetText()); !allowed) {
    return allowed;
  }
  return state_->UnloadModule(name);
}

IInterface* ModuleGroup::FindInterface(ModuleName module, InterfaceType type) {
  std::shared_lock lock(state_->mutex);
  if (type.is_private || state_->IsPrivate(type.name, type.version)) {
    return nullptr;
  }
  return state_->Lookup(type.name, type.version, [&](auto&& visit) {
    for (const auto& entry : state_->entries) {
      if (entry->inited && !entry->hidden && entry->label == module.GetText() && visit(*entry)) {
        return;
      }
    }
  });
}

Result<void> ModuleGroup::Connect() {
  return state_->ConnectPending();
}

Result<void> ModuleGroup::Init(bool pre_init) {
  state_->pre_init = pre_init;
  return state_->InitPending();
}

void ModuleGroup::Shutdown() {
  state_->loads_open = false;
  state_->ShutdownAll();
}

void ModuleGroup::Disconnect() {
  state_->loads_open = false;
  state_->registry_open = false;
  state_->ShutdownAll();
  state_->DisconnectAll();
  for (const auto& entry : state_->entries) {
    entry->core = false;
  }
}

IInterfaceFactory& ModuleGroup::GetPrivateFactory() {
  return *state_->private_factory;
}

IInterface* ModuleGroup::Find(std::string_view name, u32 version) {
  std::shared_lock lock(state_->mutex);
  return state_->FindBefore(state_->entries.size(), name, version, false);
}

std::vector<IInterface*> ModuleGroup::FindAll(std::string_view name, u32 version) {
  std::shared_lock lock(state_->mutex);
  if (state_->IsPrivate(name, version)) {
    return {};
  }
  return state_->FindAllEntries(name, version, false);
}

}  // namespace rex
