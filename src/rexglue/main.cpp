/**
 * @file        rexglue/main.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "cli_context.h"
#include "codegen/tool_runtime.h"
#include "log_categories.h"
#include "command/codegen_command.h"
#include "command/init_command.h"
#include "command/vfs_command.h"
#include "command/list_command.h"
#include "command/shadergen_command.h"
#include "command/test_recompiler.h"
#include "ui/ui.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <CLI/CLI.hpp>
#include <format>

#include <rex/app/app.h>
#include <rex/cli.h>
#include <rex/exit_code.h>
#include <rex/logging/logger.h>
#include <rex/logging/log_category.h>
#include <rex/platform/process.h>
#include <rex/result.h>
#include <rex/version.h>

namespace {

std::string BannerString() {
  return std::format("ReXGlue v{} Recompilation Toolkit", REXGLUE_VERSION_STRING);
}

bool IsStderrTty() {
  return rex::platform::IsTerminal(stderr);
}

bool ColorEnabled(bool tty) {
  auto nc = rex::platform::GetEnvironmentValue("NO_COLOR");
  if (nc.has_value() && !nc->empty()) {
    return false;
  }
  return tty;
}

std::unique_ptr<rex::log::LogFileSink> g_file_sink;
rex::ScopeGuard g_file_sink_guard;
rex::ScopeGuard g_ui_sink_guard;

[[nodiscard]] rex::Result<void> StartLogging(rex::log::Level parsed_level,
                                             const std::string& log_file) {
  rex::Logger& logger = REX_LOGGER();
  REX_TRY_VOID(logger.level.Set(std::string(rex::log::GetLevelName(parsed_level))));
  REX_TRY_VOID(logger.console.Set(false));
  REX_TRY_VOID(logger.debugger.Set(false));
  REX_TRY_VOID(logger.pattern.Set("%^%Y-%m-%d %H:%M:%S.%e %Q %j %v%$"));
  REX_TRY_VOID(logger.AddCategories(rexglue::kLogCategories));
  g_ui_sink_guard = logger.AddSink(rexglue::ui::GetLogSink());
  if (!log_file.empty()) {
    REX_TRY(g_file_sink, rex::log::LogFileSink::Open(
                             log_file, {rex::log::TimestampStyle::kDateTime, true, true, false}));
    g_file_sink_guard = logger.AddSink(*g_file_sink);
  }
  return rex::Ok();
}

void StopLogging() {
  rex::Logger& logger = REX_LOGGER();
  if (g_file_sink) {
    g_file_sink_guard.Reset();
    g_file_sink.reset();
  }
  g_ui_sink_guard.Reset();
  logger.RemoveCategories(rexglue::kLogCategories);
  logger.Flush();
}

int RunCLI(rex::codegen::ToolApp& tools, const rex::CLIArgList& args) {
  CLI::App app{BannerString(), "rexglue"};
  app.set_version_flag("--version",
                       std::format("{}\nLicensed under GPL-2.0-or-later, see rexglue-NOTICE.txt",
                                   REXGLUE_VERSION_STRING));
  app.require_subcommand(1);
  app.fallthrough();

  rexglue::cli::CLIContext ctx;
  ctx.tools = &tools;
  std::string log_level = "info";
  std::string log_file;
  bool verbose = false;
  bool force = false;

  app.add_option("--log-level", log_level,
                 "Log level (trace, dev, debug, info, warn, error, critical, off)")
      ->type_name("LEVEL");
  app.add_option("--log-file", log_file, "Append diagnostics to file")->type_name("PATH");
  app.add_flag("-v,--verbose", verbose, "Equivalent to --log-level=trace");
  app.add_flag(
      "-f,--force", force,
      "Replace existing init files, skip the stamp check and write despite validation errors");

  rexglue::cli::DeferredAction pending;
  rexglue::cli::RegisterCodegen(app, ctx, pending);
  rexglue::cli::RegisterInit(app, ctx, pending);
  rexglue::cli::RegisterRecompileTests(app, ctx, pending);
  rexglue::cli::RegisterVFS(app, ctx, pending);
  rexglue::cli::RegisterList(app, ctx, pending);
  rexglue::cli::RegisterShadergen(app, ctx, pending);

  std::vector<std::string> reversed(args.GetAll().rbegin(), args.GetAll().rend());
  try {
    app.parse(std::move(reversed));
  } catch (const CLI::ParseError& error) {
    const int library_code = app.exit(error);
    return static_cast<int>(library_code == 0 ? rex::ExitCode::kSuccess : rex::ExitCode::kUsage);
  }

  ctx.verbose = verbose;
  ctx.overwrite_existing = force;
  ctx.generate_despite_errors = force;

  bool tty = IsStderrTty();
  const bool sdk_warnings_only = !verbose && app.get_option("--log-level")->count() == 0;
  rexglue::ui::Init(
      {.tty = tty, .color = ColorEnabled(tty), .sdk_warnings_only = sdk_warnings_only});
  rex::log::Level level = rex::log::Level::kTrace;
  if (!verbose) {
    auto parsed = rex::log::ParseLevel(log_level);
    if (!parsed) {
      rexglue::ui::FailureSummary(parsed.error().GetDescription(), std::chrono::milliseconds(0));
      rexglue::ui::Shutdown();
      return static_cast<int>(rex::ExitCode::kUsage);
    }
    level = *parsed;
  }
  if (auto started = StartLogging(level, log_file); !started) {
    rexglue::ui::FailureSummary(started.error().GetDescription(), std::chrono::milliseconds(0));
    rexglue::ui::Shutdown();
    return static_cast<int>(rex::ExitCode::kFailure);
  }
  rexglue::ui::Banner(BannerString());

  auto start = std::chrono::steady_clock::now();
  rex::Result<void> result = pending ? pending() : rex::Ok();
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);

  int exit_code = static_cast<int>(rex::ExitCode::kSuccess);
  if (!result) {
    rexglue::ui::FailureSummary(result.error().GetDescription(), elapsed);
    exit_code = static_cast<int>(rex::ExitCode::kFailure);
  } else {
    rexglue::ui::DoneSummary(elapsed);
  }
  StopLogging();
  rexglue::ui::Shutdown();
  return exit_code;
}

class RexglueApp final : public rex::codegen::ToolApp {
 public:
  RexglueApp() : ToolApp("rexglue") {}
};

int RexglueMain(RexglueApp& app, const rex::CLIArgList& args) {
  const int code = RunCLI(app, args);
  app.Shutdown();
  return code;
}

}  // namespace

REX_CONSOLE_APP_MAIN(RexglueApp, RexglueMain)
