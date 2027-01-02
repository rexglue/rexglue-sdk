/**
 * @file        cli.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/bit.h>
#include <rex/platform.h>
#include <rex/types.h>

namespace rex {

struct CLIOption {
  /** Name without the leading dashes. */
  std::string name;
  /** Value of --name=value or --name value, empty when the option has none. */
  std::optional<std::string> value;
};

/**
 * The command line, split into options and positional arguments. An option is --name or
 * --name=value, and a token after --name that does not start with -- is its value.
 */
class CLIArgList {
 public:
  /**
   * Parses the command line main receives.
   *
   * @param argc Argument count, including the program name.
   * @param argv Argument vector. argv[0] is the program name and is skipped.
   */
  REX_API static CLIArgList Parse(i32 argc, char** argv);

  /**
   * Parses command line arguments held as strings.
   *
   * @param args Command line arguments without the program name.
   */
  REX_API static CLIArgList Parse(std::span<const std::string> args);

  /**
   * Reports whether an option is present.
   *
   * @param name Option name without the leading dashes.
   * @return True when --name or --name=value is present.
   */
  REX_API bool Has(std::string_view name) const;

  /**
   * Reads the value of an option.
   *
   * @param name Option name without the leading dashes.
   * @return The value given as --name=value or --name value, or std::nullopt when the option
   *         is absent or has no value.
   */
  REX_API std::optional<std::string_view> Get(std::string_view name) const;

  /** Returns the options in the order given. Each option has a name and a value if it has one. */
  REX_API std::span<const CLIOption> GetOptions() const;

  /** Returns the arguments that are not options or option values. */
  REX_API std::span<const std::string> GetPositionals() const;

  /**
   * @return The arguments in their original order, without the program name.
   */
  REX_API std::span<const std::string> GetAll() const;

 private:
  std::vector<std::string> all_;
  std::vector<CLIOption> options_;
  std::vector<std::string> positionals_;
};

/** What a tool action uses beyond the system modules. */
enum class CLIToolOption : u8 {
  kInstanceLock, /**< Takes the app.instance_lock lock, as a game run does. */
  kLogFile,      /**< Opens the log file under app.log_root, as a game run does. */
  kCount,
};

/** A one shot request an app takes from the command line, such as --repair. */
struct CLIAction {
  std::string_view name; /**< Name without the leading dashes. */
  std::string_view description;
  /** True for a tool action, which does one job in place of the game and exits. */
  bool tool = false;
  /** What a tool action uses beyond the system modules. Empty for any other action. */
  // NOLINTNEXTLINE(readability-redundant-member-init): brace initializers omit this field
  EnumSet<CLIToolOption> tool_options = {};
};

struct CLIActionMatch {
  CLIAction action;
  CLIOption option;
};

namespace detail {

/**
 * Reports whether a character can appear in an action name.
 *
 * @return True when c is a lowercase letter, a digit, an underscore or a hyphen.
 */
constexpr bool IsActionChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

/**
 * Reports whether a name can be an action. It starts with a lowercase letter and holds lowercase
 * letters, digits, underscores and hyphens.
 */
constexpr bool IsActionName(std::string_view name) {
  return !name.empty() && name.front() >= 'a' && name.front() <= 'z' &&
         std::ranges::all_of(name, IsActionChar);
}

/**
 * Builds an action and stops the compile on an invalid name.
 *
 * @param description One line on what the action does.
 */
consteval CLIAction MakeAction(std::string_view name, std::string_view description) {
  if (!IsActionName(name)) {
    throw "an action name is lowercase letters, digits, underscores and hyphens";
  }
  return CLIAction{name, description};
}

/**
 * The text of a stringized action name with the spaces next to a hyphen removed, usable as a
 * template argument. Any other space stays and the name is refused.
 *
 * @tparam N The size of the stringized name, with its terminator.
 */
template <size_t N>
struct ActionNameText {
  /**
   * @param source The stringized name, which can hold a space next to a hyphen, as in lua - docs.
   */
  consteval ActionNameText(const char (&source)[N]) {
    for (size_t i = 0; i + 1 < N; ++i) {
      const bool next_to_hyphen =
          (i > 0 && source[i - 1] == '-') || (i + 2 < N && source[i + 1] == '-');
      if (source[i] != ' ' || !next_to_hyphen) {
        chars[size++] = source[i];
      }
    }
  }

  /** Returns the name. */
  constexpr std::string_view View() const { return {chars.data(), size}; }

  std::array<char, N> chars{};
  size_t size = 0;
};

/**
 * Holds an action name for the life of the program.
 *
 * @tparam Name The stringized name.
 */
template <ActionNameText Name>
inline constexpr ActionNameText kActionName = Name;

/**
 * Builds an action from a stringized name and stops the compile on an invalid name.
 *
 * @tparam Name The stringized name. Spaces next to a hyphen in it are removed.
 * @param description One line on what the action does.
 */
template <ActionNameText Name>
consteval CLIAction MakeAction(std::string_view description) {
  return MakeAction(kActionName<Name>.View(), description);
}

/**
 * Builds a tool action from a stringized name and stops the compile on an invalid name.
 *
 * @tparam Name The stringized name. Spaces next to a hyphen in it are removed.
 * @param description One line on what the action does.
 * @param tool_options What the action uses beyond the system modules.
 */
template <ActionNameText Name>
consteval CLIAction MakeAction(std::string_view description, EnumSet<CLIToolOption> tool_options) {
  CLIAction action = MakeAction(kActionName<Name>.View(), description);
  action.tool = true;
  action.tool_options = tool_options;
  return action;
}

}  // namespace detail

}  // namespace rex

/**
 * Declares a command line action. The name is a bare token and never a dotted name.
 *
 * @param name The action name without quotes, such as repair.
 * @param description One line on what the action does.
 * @code
 * static constexpr std::array<rex::CLIAction, 1> kActions = {
 *     REX_CLI_ACTION(repair, "Opens the installer wizard in repair mode.")};
 * @endcode
 */
#define REX_CLI_ACTION(name, description) ::rex::detail::MakeAction<#name>(description)

/**
 * Declares a command line tool action. A run with it does one job and exits, with no driver, no
 * window and no title. The app handles it in OnToolAction, in place of OnInit.
 *
 * @param name The action name without quotes, such as lua-docs.
 * @param description One line on what the action does.
 * @param ... rex::CLIToolOption values for what the action uses beyond the system modules. None
 *            takes no instance lock and opens no log file.
 * @code
 * static constexpr std::array<rex::CLIAction, 2> kActions = {
 *     REX_CLI_TOOL_ACTION(lua-docs, "Writes the Lua API reference to a folder."),
 *     REX_CLI_TOOL_ACTION(prepare-content, "Prepares the game content.",
 *                         rex::CLIToolOption::kInstanceLock, rex::CLIToolOption::kLogFile)};
 * @endcode
 */
#define REX_CLI_TOOL_ACTION(name, description, ...) \
  ::rex::detail::MakeAction<#name>(description, ::rex::EnumSet<::rex::CLIToolOption>{__VA_ARGS__})
