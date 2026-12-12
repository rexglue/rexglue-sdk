#include "tool_runtime.h"

#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include <rex/apu/audio_system.h>
#include <rex/cli.h>
#include <rex/gpu/graphics_system.h>
#include <rex/hid/input_system.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/logging/log_category.h>
#include <rex/setting.h>
#include <rex/path_settings.h>
#include <rex/ppc/image.h>
#include <rex/ui/ui_system.h>

#include "codegen_categories.h"

namespace rex::codegen {

namespace {

/**
 * Records settings as they are and returns a guard that puts them back. A setting at its default is
 * reset, and any other gets its text again at the layer it came from.
 */
ScopeGuard KeepSettings(std::initializer_list<SettingBase*> settings) {
  struct Kept {
    SettingBase* setting;
    SettingLayer layer;
    std::string text;
  };
  std::vector<Kept> kept;
  kept.reserve(settings.size());
  for (SettingBase* setting : settings) {
    const SettingEntry entry = setting->GetEntry();
    kept.push_back({setting, entry.layer, entry.text});
  }
  return ScopeGuard([kept = std::move(kept)] {
    for (const Kept& entry : kept) {
      const Result<void> restored = entry.layer == SettingLayer::kDefault
                                        ? entry.setting->Reset()
                                        : entry.setting->SetText(entry.layer, entry.text);
      if (!restored) {
        REXCG_WARN("could not restore {} after the tool runtime: {}", entry.setting->GetName(),
                   restored.error().message);
      }
    }
  });
}

}  // namespace

ToolRuntime::ToolRuntime(std::unique_ptr<rex::kernel::TitleRuntime> runtime,
                         ScopeGuard restore_paths)
    : runtime_(std::move(runtime)), restore_paths_(std::move(restore_paths)) {}

ToolRuntime::ToolRuntime(ToolRuntime&& other) noexcept
    : runtime_(std::move(other.runtime_)), restore_paths_(std::move(other.restore_paths_)) {}

ToolRuntime& ToolRuntime::operator=(ToolRuntime&& other) noexcept {
  if (this != &other) {
    if (runtime_) {
      runtime_->Unload(rex::kernel::TitleUnloadReason::kAppStop);
    }
    runtime_ = std::move(other.runtime_);
    // Runs this runtime's restore before taking the other's.
    restore_paths_ = std::move(other.restore_paths_);
  }
  return *this;
}

ToolRuntime::~ToolRuntime() {
  if (runtime_) {
    runtime_->Unload(rex::kernel::TitleUnloadReason::kAppStop);
  }
}

ToolApp::ToolApp(std::string_view app_name, std::filesystem::path app_root)
    : App(app_name), app_root_(std::move(app_root)) {}

ToolApp::~ToolApp() {
  Shutdown();
}

Result<void> ToolApp::OnConfigure(SettingsRegistry&) {
  REX_TRY_VOID(REX_PATHS().user_root.SetText(SettingLayer::kTitle, "{title.game_root}"));
  if (!app_root_.empty()) {
    REX_TRY_VOID(root.SetText(SettingLayer::kTitle, app_root_.string()));
  }
  REX_TRY_VOID(GetUI().GetSettings().driver.SetText(SettingLayer::kTitle, "none"));
  REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(SettingLayer::kTitle, "none"));
  REX_TRY_VOID(GetAudio().GetSettings().driver.SetText(SettingLayer::kTitle, "none"));
  REX_TRY_VOID(GetGraphics().GetSettings().driver.SetText(SettingLayer::kTitle, "none"));
  return Ok();
}

Result<void> ToolApp::Start() {
  if (!started_) {
    REX_TRY_VOID(Init(CLIArgList::Parse(std::span<const std::string>{})));
    started_ = true;
  }
  return Ok();
}

Result<ToolRuntime> ToolApp::Open(const std::filesystem::path& game_root, std::string_view entry,
                                  std::span<const std::string> imports) {
  REX_TRY_VOID(Start());
  auto runtime = std::make_unique<rex::kernel::TitleRuntime>();
  rex::kernel::TitlePaths& title = runtime->GetTitlePaths();
  // Back as they were when the runtime ends, or now when the open fails.
  ScopeGuard restore_paths = KeepSettings({&title.game_root, &title.entry, &title.imports});
  REX_TRY_VOID(title.game_root.Set(game_root));
  std::string joined;
  for (const std::string& file : imports) {
    joined += joined.empty() ? file : "|" + file;
  }
  REX_TRY_VOID(title.entry.Set(std::string(entry)));
  REX_TRY_VOID(title.imports.Set(joined));
  REX_TRY_VOID(runtime->Load());
  return ToolRuntime(std::move(runtime), std::move(restore_paths));
}

}  // namespace rex::codegen
