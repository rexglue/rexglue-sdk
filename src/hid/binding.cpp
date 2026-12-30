/**
 * @file        hid/binding.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "hid/binding_set.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <iterator>
#include <mutex>

#include <rex/platform/lock_order.h>
#include <rex/setting.h>
#include <rex/string/text.h>

namespace rex::hid {

namespace {

bool IsStickRow(const BindingConfig& config) {
  return config.axes != PadStick::kNone;
}

}  // namespace

class BindingOwner final : public SettingOwner {
 public:
  explicit BindingOwner(std::string_view scope) : SettingOwner(scope) {}
};

struct BindingSet::Impl {
  explicit Impl(std::string_view scope_name) : owner(scope_name) {}

  std::span<const BindingConfig> configs;
  std::string scope;
  BindingOwner owner;
  std::vector<std::vector<InputSource>> sources;
  std::vector<u64> built;
  std::vector<std::unique_ptr<Setting<std::string>>> vars;
  ScopeGuard watch;
  std::vector<std::string> parse_errors;
  std::atomic<ISettingsRegistry*> registry{nullptr};
  std::atomic<u32> generation{1};
  mutable platform::RankedMutex sources_mutex{platform::LockRank::kLeaf};
  platform::RankedMutex edit_mutex{platform::lock_rank::kBindingEdit};

  /** Rebuilds the inputs of every binding whose setting moved past the generation they hold. */
  void Refresh() {
    for (size_t i = 0; i < vars.size(); ++i) {
      Refresh(i);
    }
  }

  /** Rebuilds the inputs of one binding when its setting moved past the generation they hold. */
  void Refresh(size_t binding) {
    const u64 generation_now = vars[binding]->GetGeneration();
    {
      std::lock_guard lock(sources_mutex);
      if (built[binding] >= generation_now) {
        return;
      }
    }
    const std::string value = vars[binding]->Get();
    std::lock_guard lock(sources_mutex);
    if (built[binding] >= generation_now) {
      return;
    }
    built[binding] = generation_now;
    Apply(binding, value);
  }

  /** Parses a value into the inputs of a binding. Called under the sources lock. */
  void Apply(size_t binding, std::string_view value) {
    const BindingConfig& config = configs[binding];
    std::vector<InputSource> out;
    std::vector<std::string> errors;
    u8 key_slot = 0;
    size_t position = 0;
    while (position <= value.size()) {
      const size_t comma = value.find(',', position);
      const bool last = comma == std::string_view::npos;
      const std::string_view token =
          string::Trim(value.substr(position, last ? std::string_view::npos : comma - position));
      position = last ? value.size() + 1 : comma + 1;
      if (token.empty()) {
        if (IsStickRow(config) && key_slot < kAxisKeyCount) {
          ++key_slot;
        }
        continue;
      }
      auto parsed = ParseInputSource(token);
      if (!parsed) {
        errors.push_back(std::format("{}: {}", config.name, parsed.error().message));
        continue;
      }
      InputSource source = *parsed;
      if (IsStickRow(config) && source.type != InputSourceType::kPadStick) {
        if (key_slot >= kAxisKeyCount) {
          errors.push_back(std::format("{}: '{}' is ignored, the stick row already has {} keys",
                                       config.name, token, kAxisKeyCount));
          continue;
        }
        source.axis_key_slot = ++key_slot;
      }
      const bool repeat = !IsStickRow(config) && std::ranges::any_of(out, [&](const auto& have) {
        return IsSameInput(have, source);
      });
      if (!repeat) {
        out.push_back(source);
      }
    }
    if (!errors.empty()) {
      std::ranges::move(errors, std::back_inserter(parse_errors));
      return;
    }
    sources[binding] = std::move(out);
    generation.fetch_add(1, std::memory_order_acq_rel);
  }

  std::string Format(std::span<const InputSource> list) const {
    std::array<std::string, kAxisKeyCount> axis_keys;
    u8 last_key_slot = 0;
    for (const InputSource& source : list) {
      if (source.axis_key_slot == 0 || source.axis_key_slot > kAxisKeyCount) {
        continue;
      }
      std::string text = InputSourceToString(source);
      if (text.empty()) {
        continue;
      }
      axis_keys[source.axis_key_slot - 1] = std::move(text);
      last_key_slot = std::max(last_key_slot, source.axis_key_slot);
    }
    std::string out;
    bool first = true;
    const auto add = [&](const std::string& text) {
      if (!first) {
        out += ",";
      }
      out += text;
      first = false;
    };
    for (u8 i = 0; i < last_key_slot; ++i) {
      add(axis_keys[i]);
    }
    for (const InputSource& source : list) {
      if (source.axis_key_slot != 0) {
        continue;
      }
      std::string text = InputSourceToString(source);
      if (!text.empty()) {
        add(text);
      }
    }
    return out;
  }

  bool SetText(size_t binding, std::string_view text) {
    if (!registry.load(std::memory_order_acquire) || binding >= configs.size()) {
      return false;
    }
    return vars[binding]->Set(std::string(text)).has_value();
  }
};

BindingSet::BindingSet(std::span<const BindingConfig> configs, std::string_view scope)
    : impl_(std::make_unique<Impl>(scope)) {
  impl_->configs = configs;
  impl_->scope = std::string(scope);
  impl_->sources.resize(configs.size());
  impl_->built.resize(configs.size(), 0);
  impl_->vars.reserve(configs.size());
  for (size_t i = 0; i < configs.size(); ++i) {
    impl_->vars.push_back(std::make_unique<Setting<std::string>>(
        &impl_->owner, configs[i].name, std::string(configs[i].defaults), configs[i].description,
        kKeyChord));
  }
  impl_->Refresh();
}

BindingSet::~BindingSet() {
  Unregister();
}

Result<void> BindingSet::Register(ISettingsRegistry& settings) {
  if (impl_->registry.load(std::memory_order_acquire)) {
    return Err<void>(ErrorCategory::kConfig, "the bindings are already registered");
  }
  if (auto added = settings.Register(impl_->owner); !added) {
    return added;
  }
  impl_->registry.store(&settings, std::memory_order_release);
  std::vector<Setting<std::string>*> members;
  members.reserve(impl_->vars.size());
  for (const auto& var : impl_->vars) {
    members.push_back(var.get());
  }
  if (!members.empty()) {
    impl_->watch = rex::Bind<std::string>(
        [impl = impl_.get()](std::span<const std::string>) { impl->Refresh(); },
        std::span<Setting<std::string>* const>(members));
  }
  return Ok();
}

void BindingSet::Unregister() {
  impl_->watch.Reset();
  ISettingsRegistry* registry = impl_->registry.exchange(nullptr, std::memory_order_acq_rel);
  if (!registry) {
    return;
  }
  registry->Unregister(impl_->owner);
}

size_t BindingSet::GetCount() const {
  return impl_->configs.size();
}

std::vector<InputSource> BindingSet::GetSources(size_t binding) const {
  if (binding >= impl_->sources.size()) {
    return {};
  }
  impl_->Refresh(binding);
  std::lock_guard lock(impl_->sources_mutex);
  return impl_->sources[binding];
}

bool BindingSet::SetSource(size_t binding, size_t slot, const InputSource& source) {
  if (binding >= impl_->sources.size() || InputSourceToString(source).empty()) {
    return false;
  }
  const SettingsBatch batch;
  std::lock_guard edit(impl_->edit_mutex);
  impl_->Refresh(binding);
  std::vector<InputSource> updated;
  {
    std::lock_guard lock(impl_->sources_mutex);
    updated = impl_->sources[binding];
  }
  if (slot < updated.size()) {
    updated[slot] = source;
  } else {
    updated.push_back(source);
  }
  return impl_->SetText(binding, impl_->Format(updated));
}

bool BindingSet::SetSources(size_t binding, std::span<const InputSource> sources) {
  if (binding >= impl_->sources.size()) {
    return false;
  }
  return impl_->SetText(binding, impl_->Format(sources));
}

bool BindingSet::Clear(size_t binding) {
  return impl_->SetText(binding, "");
}

bool BindingSet::Reset(size_t binding) {
  if (!impl_->registry.load(std::memory_order_acquire) || binding >= impl_->configs.size()) {
    return false;
  }
  return impl_->vars[binding]->Reset().has_value();
}

bool BindingSet::ResetGroup(u32 group) {
  bool any = false;
  bool all = true;
  for (size_t i = 0; i < impl_->configs.size(); ++i) {
    if (impl_->configs[i].group != group) {
      continue;
    }
    any = true;
    all = Reset(i) && all;
  }
  return any && all;
}

namespace {

bool IsListed(const BindingConfig& owner, std::string_view name) {
  return std::ranges::find(owner.shares_with, name) != owner.shares_with.end();
}

bool AreRelated(const BindingConfig& a, const BindingConfig& b) {
  if (IsListed(a, b.name) || IsListed(b, a.name)) {
    return false;
  }
  if (a.conflict_mask != 0 && b.conflict_mask != 0) {
    return (a.conflict_mask & b.conflict_mask) != 0;
  }
  return a.group == b.group;
}

}  // namespace

std::vector<size_t> BindingSet::FindConflicts(size_t binding, const InputSource& source) const {
  std::vector<size_t> found;
  if (binding >= impl_->configs.size()) {
    return found;
  }
  const BindingConfig& edited = impl_->configs[binding];
  impl_->Refresh();
  std::lock_guard lock(impl_->sources_mutex);
  for (size_t i = 0; i < impl_->configs.size(); ++i) {
    const BindingConfig& other = impl_->configs[i];
    if (i == binding || !AreRelated(edited, other)) {
      continue;
    }
    if (std::ranges::any_of(impl_->sources[i],
                            [&](const auto& have) { return IsSameInput(have, source); })) {
      found.push_back(i);
    }
  }
  return found;
}

std::optional<size_t> BindingSet::FindBySetting(std::string_view setting_name) const {
  const std::string_view scope = impl_->scope;
  if (setting_name.size() <= scope.size() || !setting_name.starts_with(scope) ||
      setting_name[scope.size()] != '.') {
    return std::nullopt;
  }
  const std::string_view name = setting_name.substr(scope.size() + 1);
  for (size_t i = 0; i < impl_->configs.size(); ++i) {
    if (impl_->configs[i].name == name) {
      return i;
    }
  }
  return std::nullopt;
}

u32 BindingSet::GetGeneration() const {
  impl_->Refresh();
  return impl_->generation.load(std::memory_order_acquire);
}

std::vector<std::string> BindingSet::TakeParseErrors() {
  impl_->Refresh();
  std::lock_guard lock(impl_->sources_mutex);
  return std::exchange(impl_->parse_errors, {});
}

}  // namespace rex::hid
