#include "base/module_group.h"

#include <algorithm>
#include <array>
#include <format>
#include <atomic>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <rex/platform/dynlib.h>
#include <rex/platform/file.h>

#include <rex/logging/logger.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>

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
   * Lookups of other modules skip such an entry.
   */
  std::atomic<bool> hidden = false;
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
 * A need of a module waiting for Connect on another waiting module, which serves the interface or
 * has the name the module starts after.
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
 * @param waits The needs of each waiting module that another waiting module serves.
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
  std::string needs;
  for (size_t i = first; i < path.size(); ++i) {
    names += std::format("{}'{}'", i == first ? "" : ", ", labels[path[i]]);
    const Wait& step = *steps[i];
    if (!step.module.empty()) {
      needs += std::format(", '{}' starts after module '{}'", labels[path[i]], step.module);
    } else if (step.required) {
      needs += std::format(", '{}' needs {} version {} from '{}'", labels[path[i]], step.type.name,
                           step.type.version, labels[step.server]);
    } else {
      needs += std::format(", '{}' starts after '{}' for {} version {}", labels[path[i]],
                           labels[step.server], step.type.name, step.type.version);
    }
  }
  return std::format("the needs of modules {} form a cycle{}", names, needs);
}

}  // namespace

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
  /** The number of core modules. A failed Connect or Init leaves the entries before it. */
  size_t core = 0;

  /** Hides an entry that joins a running group. Call under the exclusive lock. */
  void HideIfRunning(Entry& entry) const { entry.hidden = connected && inited; }

  void StopEntry(Entry& entry) const {
    if (observer) {
      observer(*entry.module, false);
    }
    entry.module->Shutdown();
    entry.inited = false;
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
        if (other->hidden || (open && !other->connected)) {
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

  void ShutdownFrom(size_t first) {
    for (size_t i = entries.size(); i-- > first;) {
      if (entries[i]->inited) {
        StopEntry(*entries[i]);
      }
    }
    inited = false;
  }

  void DisconnectFrom(size_t first) {
    for (size_t i = entries.size(); i-- > first;) {
      if (entries[i]->connected) {
        entries[i]->module->Disconnect();
        entries[i]->connected = false;
      }
    }
    connected = false;
  }

  void ShutdownAll() { ShutdownFrom(0); }

  void DisconnectAll() { DisconnectFrom(0); }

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

  /** True when a connected module that no lookup skips has the name. */
  bool IsModuleConnected(std::string_view name) const {
    return std::ranges::any_of(entries, [&](const std::unique_ptr<Entry>& entry) {
      return entry->connected && !entry->hidden && entry->label == name;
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
    if (IsModuleConnected(name)) {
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

  Result<void> ConnectEntry(size_t index) {
    Entry& entry = *entries[index];
    const ModuleNeeds needs = entry.module->GetNeeds();
    for (std::string_view name : needs.after_modules) {
      if (auto found = CheckAfterConnected(entry, name); !found) {
        return found;
      }
    }
    auto prefix_owner = std::make_unique<Prefix>(*this, entry);
    Prefix& prefix = *prefix_owner;
    entry.factory = std::move(prefix_owner);
    for (const InterfaceType& required : needs.required) {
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
    if (auto connected_module = entry.module->Connect(prefix); !connected_module) {
      return Err(ErrorCategory::kModule,
                 WithBuilds(std::format("module '{}' failed to connect, {}", entry.label,
                                        connected_module.error().message)));
    }
    entry.connected = true;
    prefix.Open();
    return Ok();
  }

  Result<void> InitEntry(size_t index) {
    Entry& entry = *entries[index];
    if (auto started = entry.module->Init(); !started) {
      return Err(ErrorCategory::kModule,
                 WithBuilds(std::format("module '{}' failed to init, {}", entry.label,
                                        started.error().message)));
    }
    entry.inited = true;
    entry.hidden = false;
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
   * @param type The needed interface.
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
   * Orders the modules that wait for Connect by their needs. A module goes after every waiting
   * module that serves an interface it needs, unless the host or a connected module serves that
   * interface. When no waiting module serves the version it needs, the module goes after every
   * waiting module that serves the name at another version. A module goes after every other
   * waiting module with a name it starts after. When no other waiting module has that name, a
   * connected module must have it. Among the modules whose needs are met, the earliest added goes
   * first.
   *
   * @return Success, or an error that lists the modules of a cycle and the need of each step, that
   *         names a module that starts after itself, or that names a module no module has.
   */
  Result<void> SortPending() {
    std::vector<size_t> slots;
    for (size_t i = 0; i < entries.size(); ++i) {
      if (!entries[i]->connected) {
        slots.push_back(i);
      }
    }
    const size_t count = slots.size();
    std::vector<std::vector<Wait>> waits(count);
    for (size_t user = 0; user < count; ++user) {
      const ModuleNeeds needs = entries[slots[user]]->module->GetNeeds();
      const std::array<std::pair<std::span<const InterfaceType>, bool>, 2> lists = {
          {{needs.required, true}, {needs.init_after, false}}};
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
      for (std::string_view name : needs.after_modules) {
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

  Result<void> ConnectPending() {
    if (auto sorted = SortPending(); !sorted) {
      ShutdownFrom(core);
      DisconnectFrom(core);
      return sorted;
    }
    for (size_t i = 0; i < entries.size(); ++i) {
      if (entries[i]->connected) {
        continue;
      }
      if (auto connected_entry = ConnectEntry(i); !connected_entry) {
        ShutdownFrom(core);
        DisconnectFrom(core);
        return connected_entry;
      }
    }
    connected = true;
    return Ok();
  }

  Result<void> InitPending() {
    for (size_t i = 0; i < entries.size(); ++i) {
      if (entries[i]->inited) {
        continue;
      }
      if (auto started = InitEntry(i); !started) {
        ShutdownFrom(core);
        DisconnectFrom(core);
        return started;
      }
    }
    inited = true;
    return Ok();
  }

  Result<void> SettleBatch(size_t first) {
    if (!connected) {
      return Ok();
    }
    const size_t last = entries.size();
    const auto fail = [&](Result<void> failure) {
      for (size_t i = entries.size(); i-- > first;) {
        Entry& entry = *entries[i];
        if (entry.inited) {
          StopEntry(entry);
        }
      }
      for (size_t i = entries.size(); i-- > first;) {
        Entry& entry = *entries[i];
        if (entry.connected) {
          entry.module->Disconnect();
          entry.connected = false;
        }
      }
      {
        std::unique_lock lock(mutex);
        entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(first), entries.end());
        RebuildPrivate();
      }
      ::rex::detail::ForgetAppInterfaces();
      return failure;
    };
    if (Result<void> sorted = SortPending(); !sorted) {
      return fail(std::move(sorted));
    }
    for (size_t i = first; i < last; ++i) {
      if (Result<void> connected_entry = ConnectEntry(i); !connected_entry) {
        return fail(std::move(connected_entry));
      }
    }
    if (inited) {
      for (size_t i = first; i < last; ++i) {
        if (Result<void> started = InitEntry(i); !started) {
          return fail(std::move(started));
        }
      }
    }
    return Ok();
  }

  Result<void> Settle(size_t index) {
    if (!connected) {
      return Ok();
    }
    Result<void> result = ConnectEntry(index);
    if (result && inited) {
      result = InitEntry(index);
    }
    if (!result) {
      if (entries[index]->connected) {
        entries[index]->module->Disconnect();
      }
      {
        std::unique_lock lock(mutex);
        entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(index));
        RebuildPrivate();
      }
      ::rex::detail::ForgetAppInterfaces();
    }
    return result;
  }
};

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
}

void ModuleGroup::Serve(IInterface& iface, InterfaceType type) {
  std::unique_lock lock(state_->mutex);
  state_->served.push_back({&iface, type});
  state_->RebuildPrivate();
}

Result<void> ModuleGroup::Add(IModule& module) {
  auto entry = std::make_unique<Entry>();
  entry->module = &module;
  entry->types = detail::ListServedInterfaces(module);
  entry->label = std::string(module.GetName());
  size_t index = 0;
  {
    std::unique_lock lock(state_->mutex);
    state_->HideIfRunning(*entry);
    state_->entries.push_back(std::move(entry));
    state_->RebuildPrivate();
    index = state_->entries.size() - 1;
  }
  return state_->Settle(index);
}

Result<void> ModuleGroup::Add(std::span<IModule* const> modules) {
  size_t first = 0;
  {
    std::unique_lock lock(state_->mutex);
    first = state_->entries.size();
    for (IModule* module : modules) {
      auto entry = std::make_unique<Entry>();
      entry->module = module;
      entry->types = detail::ListServedInterfaces(*module);
      entry->label = std::string(module->GetName());
      state_->entries.push_back(std::move(entry));
    }
    state_->RebuildPrivate();
  }
  return state_->SettleBatch(first);
}

size_t ModuleGroup::GetModuleCount() const {
  return state_->entries.size();
}

Result<void> ModuleGroup::ConnectCore() {
  State& state = *state_;
  if (auto connected = state.ConnectPending(); !connected) {
    return connected;
  }
  state.core = state.entries.size();
  state.ShutdownFrom(state.core);
  state.DisconnectFrom(state.core);
  return Ok();
}

void ModuleGroup::UnloadToCore(const std::function<void()>& stopped) {
  State& state = *state_;
  state.ShutdownFrom(state.core);
  state.DisconnectFrom(state.core);
  if (stopped) {
    stopped();
  }
}

void ModuleGroup::RemoveUnloaded() {
  State& state = *state_;
  std::vector<std::unique_ptr<Entry>> removed;
  {
    std::unique_lock lock(state.mutex);
    while (state.entries.size() > state.core) {
      removed.push_back(std::move(state.entries.back()));
      state.entries.pop_back();
    }
    state.RebuildPrivate();
  }
  ::rex::detail::ForgetAppInterfaces();
  for (std::unique_ptr<Entry>& entry : removed) {
    entry.reset();
  }
}

void ModuleGroup::Observe(std::function<void(IModule&, bool)> observer) {
  state_->observer = std::move(observer);
}

Result<void> ModuleGroup::Load(std::string_view module_name) {
  if (std::ranges::any_of(state_->entries, [&](const std::unique_ptr<Entry>& entry) {
        return static_cast<bool>(entry->library) && entry->label == module_name;
      })) {
    return Ok();
  }
  std::vector<std::filesystem::path> folders;
  const std::filesystem::path file =
      detail::FindLibraryFile(detail::ModuleFileName(module_name), folders);
  if (file.empty()) {
    std::string tried;
    for (const std::filesystem::path& folder : folders) {
      tried += std::format("{}'{}'", tried.empty() ? "" : ", ", rex::string::PathToUTF8(folder));
    }
    return Err(ErrorCategory::kModule,
               std::format("module '{}' not found in {}", module_name, tried));
  }
  auto entry = std::make_unique<Entry>();
  entry->label = std::string(module_name);
  if (!entry->library.Load(file, platform::SymbolResolution::kImmediate)) {
    return Err(ErrorCategory::kModule,
               state_->WithBuilds(std::format("module '{}' failed to load from '{}', {}",
                                              module_name, rex::string::PathToUTF8(file),
                                              entry->library.GetLastError())));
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
    return Err(ErrorCategory::kModule,
               state_->WithBuilds(
                   std::format("module '{}' exports no {}", module_name,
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
            : std::format("module '{}' serves {} version {}, and this host needs version {}",
                          module_name, IModule::kInterface.name, other->version,
                          IModule::kInterface.version);
    return Err(ErrorCategory::kModule, state_->WithBuilds(reason, entry.get()));
  }
  entry->types = types;
  entry->create = create;
  entry->module =
      static_cast<IModule*>(create(IModule::kInterface.name, IModule::kInterface.version));
  if (!entry->module) {
    return Err(ErrorCategory::kModule,
               state_->WithBuilds(
                   std::format("module '{}' returned no {}", module_name, IModule::kInterface.name),
                   entry.get()));
  }
  if (entry->module->GetName() != module_name) {
    return Err(
        ErrorCategory::kModule,
        state_->WithBuilds(std::format("library '{}' serves module '{}', the names must match",
                                       module_name, entry->module->GetName()),
                           entry.get()));
  }
  REXLOG_INFO(
      "module '{}' loaded from '{}', SDK build {}", module_name, rex::string::PathToUTF8(file),
      entry->build.empty() ? std::string_view("unknown build") : std::string_view(entry->build));
  size_t index = 0;
  {
    std::unique_lock lock(state_->mutex);
    state_->HideIfRunning(*entry);
    state_->entries.push_back(std::move(entry));
    state_->RebuildPrivate();
    index = state_->entries.size() - 1;
  }
  return state_->Settle(index);
}

Result<void> ModuleGroup::Connect() {
  return state_->ConnectPending();
}

Result<void> ModuleGroup::Init() {
  return state_->InitPending();
}

void ModuleGroup::Shutdown() {
  state_->ShutdownAll();
}

void ModuleGroup::Disconnect() {
  state_->ShutdownAll();
  state_->DisconnectAll();
  state_->core = 0;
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
