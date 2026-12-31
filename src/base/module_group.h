/**
 * @file        base/module_group.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include <rex/module.h>
#include <rex/platform.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex {

/**
 * Owns the modules of one app and acts as their factory. Connect orders the modules that wait for
 * it by their requirements (IModule::GetRequirements). Connect and Init run in list order. An
 * inited module moves behind the last inited one, so list order is then the order Init returned.
 * Shutdown runs in reverse Init order, Disconnect in reverse connect order, and libraries unload in
 * reverse list order when the group is destroyed. It serves itself as IModuleManager. The thread
 * that creates the group is the one that may call Register and Load(ModuleName).
 */
class REX_EXPORT_TYPE_INFO ModuleGroup final : public IInterfaceFactory, public IModuleManager {
 public:
  REX_API ModuleGroup();

  REX_API ~ModuleGroup() override;

  /**
   * Serves a host interface, found before those of the modules.
   *
   * @param iface The interface, which must outlive the group.
   * @param type The name and version it is served under.
   */
  REX_API void Serve(IInterface& iface, InterfaceType type);

  /**
   * Returns the factory that also finds private interfaces. Only the app and the kernel take it.
   */
  REX_API IInterfaceFactory& GetPrivateFactory();

  /**
   * Adds a module compiled into the program at the end of the list. A module added after Connect
   * connects immediately where it is added, and inits too when the group is inited. It fails there
   * for a module name it starts after that no connected module has.
   *
   * @param module The module, which must outlive the group.
   * @return Success, or why the module could not connect or init.
   */
  [[nodiscard]] REX_API Result<void> Add(IModule& module);

  /**
   * Adds modules compiled into the program at the end of the list. When the group is connected,
   * they are ordered among themselves by their requirements as Connect orders, connect in that
   * order and then init in that order. At Connect a module finds only the host interfaces and the
   * modules before it, at Init every connected module. A failure shuts down and disconnects the
   * batch and everything loaded since, in reverse, and removes them. Add of one module and Load
   * fail the same way.
   *
   * @param modules The modules, which must outlive the group.
   * @return Success, why a module could not connect or init, or an error of the order as Connect
   *         returns.
   */
  [[nodiscard]] REX_API Result<void> Add(std::span<IModule* const> modules);

  /**
   * Loads one module by name from the folder rexbase was loaded from, then from the executable
   * folder. A loaded module is not loaded again. The build the library reports is logged, one line
   * for each module, and not compared: a module loads on the interface names and versions it serves
   * and requires.
   *
   * @param module_name The module name without postfix or extension, such as rexapu-sdl3.
   * @return Success, or an error naming the module when it is missing, exports no module
   *         symbols, serves no IModule or another version of it, holds a module whose name differs
   *         from module_name, or fails to connect or init. An error ends with a line that names
   *         the build of the host and of each loaded library when they are not all the same.
   */
  [[nodiscard]] REX_API Result<void> Load(std::string_view module_name);

  [[nodiscard]] REX_API Result<void> Register(IModule& module) override;

  [[nodiscard]] REX_API Result<void> Load(ModuleName name) override;

  [[nodiscard]] REX_API Result<void> Unload(ModuleName name) override;

  REX_API IInterface* FindInterface(ModuleName module, InterfaceType type) override;

  /** Sets the module list that GetDeclaredModules returns. */
  REX_API void SetDeclaredModules(std::vector<DeclaredModule> modules);

  REX_API std::span<const DeclaredModule> GetDeclaredModules() const override;

  REX_API std::vector<ModuleName> FindDeclaredModules(InterfaceType type) override;

  /**
   * Finds the declared modules on demand that serve an interface. Opens their libraries without a
   * start of the modules.
   *
   * @return The names in list order.
   */
  REX_API std::vector<ModuleName> FindOnDemandModules(InterfaceType type);

  /** Returns the errors of the declared driver libraries that could not be opened. */
  REX_API std::vector<Error> GetOpenErrors() const;

  /**
   * Sets a function called after each module inits and before each module shuts down.
   *
   * @param observer Called with the module and true after its Init, false before its Shutdown.
   */
  REX_API void Observe(std::function<void(IModule&, bool inited)> observer);

  /** Returns the number of modules in the list. */
  [[nodiscard]] REX_API size_t GetModuleCount() const;

  /**
   * Orders the unconnected modules by their requirements, connects them in that order and holds the
   * modules added so far as the core. A failed Connect or Init afterwards leaves the core
   * connected. The modules above the core then wait for the next Connect, and the group is neither
   * connected nor inited.
   *
   * @return Success, the error of the first module that failed to connect, or an error of the
   *         order as Connect returns.
   */
  [[nodiscard]] REX_API Result<void> ConnectCore();

  /**
   * Shuts down every inited module above the core in reverse Init order, then disconnects every
   * connected one in reverse connect order. The modules stay in the list with their libraries open,
   * and lookups skip them. The group is then neither connected nor inited. Call RemoveUnloaded
   * before Add or Load.
   *
   * @param stopped Called after the last Disconnect.
   */
  REX_API void UnloadNonCoreModules(const std::function<void()>& stopped = {});

  /**
   * Removes every module above the core and closes their libraries, in reverse list order. The
   * modules must be disconnected. It resets the registered modules.
   */
  REX_API void RemoveUnloaded();

  /**
   * Orders the unconnected modules by their requirements and connects them in that order. A module
   * goes after every unconnected module that serves an interface it requires or inits after, unless
   * the host or a connected module serves that interface. When no unconnected module serves the
   * version it needs, the module goes after every unconnected module that serves the name at
   * another version. A module goes after every other unconnected module with a name it starts
   * after. When no other unconnected module has that name, a connected module must have it. Among
   * the modules whose requirements are met, the earliest added goes first. A required interface
   * that the host and the earlier modules do not serve fails the module, and the error gives the
   * versions they serve when they serve the name at another version. A failure disconnects the
   * earlier modules in reverse connect order.
   *
   * @return Success, the error of the first module that failed, or an error of the order. That
   *         error lists the modules whose requirements form a cycle with the interface or module
   * name each one waits on, or gives a module that starts after itself or after a name no module
   * has.
   */
  [[nodiscard]] REX_API Result<void> Connect();

  /**
   * Inits the uninited core modules, calls PreInit of every uninited module above the core, then
   * inits the uninited modules, each in list order. Load(ModuleName) works from the first PreInit
   * on. A failure shuts down the inited modules above the core in reverse Init order and
   * disconnects all of them.
   *
   * @param pre_init False to call no PreInit, here and for a module added later. Load still calls
   *        PreInit of what it loads.
   *
   * @return Success, or the error of the first module that failed.
   */
  [[nodiscard]] REX_API Result<void> Init(bool pre_init = true);

  /** Shuts down every inited module in reverse Init order. */
  REX_API void Shutdown();

  /** Disconnects every connected module in reverse connect order. */
  REX_API void Disconnect();

  /**
   * The host interfaces come first, then each connected module in list order.
   *
   * @param version The version, matched exactly.
   * @return The interface, or null when nothing serves the name. A name served only at other
   *         versions stops the program, as IInterfaceFactory::Find states.
   */
  REX_API IInterface* Find(std::string_view name, u32 version) override;

  /**
   * Finds the interface of every connected module that serves it.
   *
   * @param version The version, matched exactly.
   * @return The interfaces in list order. When none serves the asked version and a module serves
   *         the name at another version, the lookup stops the program.
   */
  REX_API std::vector<IInterface*> FindAll(std::string_view name, u32 version) override;

  using IInterfaceFactory::FindAll;

 private:
  struct State;

  std::unique_ptr<State> state_;
};

}  // namespace rex
