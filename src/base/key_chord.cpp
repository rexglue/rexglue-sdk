#include <rex/string/text.h>
#include <rex/input_keys.h>

#include <algorithm>
#include <array>
#include <format>

#include <rex/bit.h>

namespace rex {

namespace {

struct ModifierPrefix {
  std::string_view name;
  KeyModifiers mod;
};

constexpr auto kModifierPrefixes = std::to_array<ModifierPrefix>({
    {"Shift", KeyModifiers::kShift},
    {"Ctrl", KeyModifiers::kCtrl},
    {"Control", KeyModifiers::kCtrl},
    {"Alt", KeyModifiers::kAlt},
});

}  // namespace

KeyModifiers GetKeyModifier(VirtualKey key) {
  switch (key) {
    case VirtualKey::kShift:
    case VirtualKey::kLShift:
    case VirtualKey::kRShift:
      return KeyModifiers::kShift;
    case VirtualKey::kControl:
    case VirtualKey::kLControl:
    case VirtualKey::kRControl:
      return KeyModifiers::kCtrl;
    case VirtualKey::kMenu:
    case VirtualKey::kLMenu:
    case VirtualKey::kRMenu:
      return KeyModifiers::kAlt;
    default:
      return KeyModifiers::kNone;
  }
}

bool MatchesKey(VirtualKey bound, VirtualKey pressed) {
  if (bound == pressed) {
    return true;
  }
  switch (bound) {
    case VirtualKey::kShift:
      return pressed == VirtualKey::kLShift || pressed == VirtualKey::kRShift;
    case VirtualKey::kControl:
      return pressed == VirtualKey::kLControl || pressed == VirtualKey::kRControl;
    case VirtualKey::kMenu:
      return pressed == VirtualKey::kLMenu || pressed == VirtualKey::kRMenu;
    default:
      return false;
  }
}

bool ChordModifiersMatch(const KeyChord& chord, KeyModifiers held) {
  return chord.modifiers == (held & ~GetKeyModifier(chord.key));
}

[[nodiscard]] Result<KeyChord> ParseKeyChord(std::string_view text) {
  if (text.empty()) {
    return KeyChord{};
  }
  KeyChord chord;
  std::string_view rest = text;
  for (;;) {
    const size_t plus = rest.find('+');
    if (plus == 0 || plus == std::string_view::npos) {
      break;
    }
    const auto prefix =
        std::ranges::find(kModifierPrefixes, rest.substr(0, plus), &ModifierPrefix::name);
    if (prefix == kModifierPrefixes.end()) {
      break;
    }
    chord.modifiers |= prefix->mod;
    rest.remove_prefix(plus + 1);
  }
  chord.key = rest == "Ctrl" ? VirtualKey::kControl : ParseVirtualKey(rest);
  if (chord.key == VirtualKey::kNone) {
    return Err<KeyChord>(ErrorCategory::kConfig,
                         std::format("no key named '{}' in '{}'", rest, text));
  }
  if (const KeyModifiers own = GetKeyModifier(chord.key);
      own != KeyModifiers::kNone && HasFlags(chord.modifiers, own)) {
    return Err<KeyChord>(ErrorCategory::kConfig,
                         std::format("'{}' names its modifier twice", text));
  }
  return chord;
}

[[nodiscard]] Result<std::vector<KeyChord>> ParseKeyChordList(std::string_view text) {
  std::vector<KeyChord> chords;
  while (!text.empty()) {
    const size_t comma = text.find(',');
    const std::string_view item = string::Trim(text.substr(0, comma));
    text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
    if (item.empty()) {
      continue;
    }
    auto chord = ParseKeyChord(item);
    if (!chord) {
      return Err<std::vector<KeyChord>>(std::move(chord.error()));
    }
    chords.push_back(*chord);
  }
  return chords;
}

std::string KeyChordToString(KeyChord chord) {
  const std::string name = VirtualKeyToString(chord.key);
  if (name.empty()) {
    return {};
  }
  std::string text;
  if (HasFlags(chord.modifiers, KeyModifiers::kShift)) {
    text += "Shift+";
  }
  if (HasFlags(chord.modifiers, KeyModifiers::kCtrl)) {
    text += "Ctrl+";
  }
  if (HasFlags(chord.modifiers, KeyModifiers::kAlt)) {
    text += "Alt+";
  }
  text += name;
  return text;
}

}  // namespace rex
