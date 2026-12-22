/**
 * @file        tests/unit/hid/key_chord_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <string>
#include <string_view>
#include <vector>

#include <rex/input_keys.h>
#include <rex/hid/binding.h>

#include "input_harness.h"

using rex::ChordModifiersMatch;
using rex::KeyChord;
using rex::KeyChordToString;
using rex::KeyModifiers;
using rex::ParseKeyChord;
using rex::ParseKeyChordList;
using rex::VirtualKey;

REX_TEST_CASE("A plain key name parses to a chord with no modifiers", "[hid][key_chord]") {
  auto chord = ParseKeyChord("F3");
  REQUIRE(chord);
  CHECK(*chord == KeyChord{VirtualKey::kF3, KeyModifiers::kNone});
}

REX_TEST_CASE("Modifier prefixes parse in every order", "[hid][key_chord]") {
  constexpr std::array<std::string_view, 8> kTexts = {
      "Shift+Ctrl+Alt+K", "Shift+Alt+Ctrl+K", "Ctrl+Shift+Alt+K",    "Ctrl+Alt+Shift+K",
      "Alt+Shift+Ctrl+K", "Alt+Ctrl+Shift+K", "Control+Alt+Shift+K", "Alt+Control+Shift+K"};
  for (const auto text : kTexts) {
    INFO(text);
    auto chord = ParseKeyChord(text);
    REQUIRE(chord);
    CHECK(*chord == KeyChord{VirtualKey::kK,
                             KeyModifiers::kShift | KeyModifiers::kCtrl | KeyModifiers::kAlt});
  }
}

REX_TEST_CASE("Control is the same modifier as Ctrl and formats as Ctrl", "[hid][key_chord]") {
  auto long_form = ParseKeyChord("Control+K");
  auto short_form = ParseKeyChord("Ctrl+K");
  REQUIRE(long_form);
  REQUIRE(short_form);
  CHECK(*long_form == *short_form);
  CHECK(KeyChordToString(*long_form) == "Ctrl+K");
}

REX_TEST_CASE("Mouse button names parse with and without modifiers", "[hid][key_chord]") {
  CHECK(*ParseKeyChord("LMB") == KeyChord{VirtualKey::kLButton});
  CHECK(*ParseKeyChord("RMB") == KeyChord{VirtualKey::kRButton});
  CHECK(*ParseKeyChord("MMB") == KeyChord{VirtualKey::kMButton});
  CHECK(*ParseKeyChord("Shift+LMB") == KeyChord{VirtualKey::kLButton, KeyModifiers::kShift});
  CHECK(*ParseKeyChord("Mouse4") == KeyChord{VirtualKey::kXButton1});
  CHECK(*ParseKeyChord("Mouse5") == KeyChord{VirtualKey::kXButton2});
  CHECK(*ParseKeyChord("Ctrl+Mouse4") == KeyChord{VirtualKey::kXButton1, KeyModifiers::kCtrl});
  CHECK(KeyChordToString(KeyChord{VirtualKey::kXButton2, KeyModifiers::kShift}) == "Shift+Mouse5");
}

REX_TEST_CASE("Wheel names parse with modifiers and round trip", "[hid][key_chord]") {
  CHECK(*ParseKeyChord("WheelUp") == KeyChord{VirtualKey::kWheelUp});
  CHECK(*ParseKeyChord("WheelDown") == KeyChord{VirtualKey::kWheelDown});
  auto chord = ParseKeyChord("Ctrl+WheelUp");
  REQUIRE(chord);
  CHECK(*chord == KeyChord{VirtualKey::kWheelUp, KeyModifiers::kCtrl});
  CHECK(KeyChordToString(*chord) == "Ctrl+WheelUp");
  CHECK(KeyChordToString({VirtualKey::kWheelDown, KeyModifiers::kShift}) == "Shift+WheelDown");
}

REX_TEST_CASE("An empty string is the unbound chord", "[hid][key_chord]") {
  auto chord = ParseKeyChord("");
  REQUIRE(chord);
  CHECK(*chord == KeyChord{});
  CHECK(KeyChordToString(KeyChord{}).empty());
}

REX_TEST_CASE("NumpadEnter is the Return key and not an unknown key", "[hid][key_chord]") {
  auto chord = ParseKeyChord("NumpadEnter");
  REQUIRE(chord);
  CHECK(*chord == KeyChord{VirtualKey::kReturn});
  CHECK(KeyChordToString(*chord) == "Return");
}

REX_TEST_CASE("Unknown names and malformed shapes are config errors naming the text",
              "[hid][key_chord]") {
  constexpr std::array<std::string_view, 8> kBad = {
      "NoSuchKey", "f3", "Shift+NoSuchKey", "Shift+", "K+", "+", "Shift++K", "Ctrl+Alt+"};
  for (const auto text : kBad) {
    INFO(text);
    auto chord = ParseKeyChord(text);
    REQUIRE_FALSE(chord);
    CHECK(chord.error().category == rex::ErrorCategory::kConfig);
    CHECK(chord.error().message.find(text) != std::string::npos);
  }
}

REX_TEST_CASE("A modifier key alone is a key", "[hid][key_chord]") {
  CHECK(*ParseKeyChord("Shift") == KeyChord{VirtualKey::kShift, KeyModifiers::kNone});
  CHECK(*ParseKeyChord("LShift") == KeyChord{VirtualKey::kLShift, KeyModifiers::kNone});
  CHECK(*ParseKeyChord("RShift") == KeyChord{VirtualKey::kRShift, KeyModifiers::kNone});
  CHECK(*ParseKeyChord("Control") == KeyChord{VirtualKey::kControl, KeyModifiers::kNone});
  CHECK(*ParseKeyChord("LCtrl") == KeyChord{VirtualKey::kLControl, KeyModifiers::kNone});
  CHECK(*ParseKeyChord("RCtrl") == KeyChord{VirtualKey::kRControl, KeyModifiers::kNone});
  CHECK(*ParseKeyChord("Alt") == KeyChord{VirtualKey::kMenu, KeyModifiers::kNone});
  CHECK(*ParseKeyChord("LAlt") == KeyChord{VirtualKey::kLMenu, KeyModifiers::kNone});
  CHECK(*ParseKeyChord("RAlt") == KeyChord{VirtualKey::kRMenu, KeyModifiers::kNone});
  CHECK(*ParseKeyChord("Ctrl+Alt") == KeyChord{VirtualKey::kMenu, KeyModifiers::kCtrl});
  CHECK(*ParseKeyChord("Ctrl+LAlt") == KeyChord{VirtualKey::kLMenu, KeyModifiers::kCtrl});
  CHECK(*ParseKeyChord("Ctrl") == KeyChord{VirtualKey::kControl, KeyModifiers::kNone});
  CHECK(KeyChordToString({VirtualKey::kShift, KeyModifiers::kNone}) == "Shift");
  CHECK(KeyChordToString({VirtualKey::kLShift, KeyModifiers::kNone}) == "LShift");
  CHECK(KeyChordToString({VirtualKey::kRControl, KeyModifiers::kNone}) == "RCtrl");
  CHECK(KeyChordToString({VirtualKey::kLMenu, KeyModifiers::kCtrl}) == "Ctrl+LAlt");
}

REX_TEST_CASE("A modifier named as a prefix and as the key is an error", "[hid][key_chord]") {
  constexpr std::array<std::string_view, 10> kTwice = {
      "Shift+Shift", "Shift+LShift", "Shift+RShift", "Ctrl+Control", "Ctrl+Ctrl",
      "Ctrl+LCtrl",  "Ctrl+RCtrl",   "Alt+Alt",      "Alt+LAlt",     "Alt+RAlt"};
  for (const auto text : kTwice) {
    INFO(text);
    auto chord = ParseKeyChord(text);
    REQUIRE_FALSE(chord);
    CHECK(chord.error().category == rex::ErrorCategory::kConfig);
  }
}

REX_TEST_CASE("A modifier key does not count itself as held", "[hid][key_chord]") {
  CHECK(ChordModifiersMatch({VirtualKey::kShift, KeyModifiers::kNone}, KeyModifiers::kShift));
  CHECK(ChordModifiersMatch({VirtualKey::kLShift, KeyModifiers::kNone}, KeyModifiers::kShift));
  CHECK(ChordModifiersMatch({VirtualKey::kRShift, KeyModifiers::kNone}, KeyModifiers::kShift));
  CHECK(ChordModifiersMatch({VirtualKey::kMenu, KeyModifiers::kCtrl},
                            KeyModifiers::kCtrl | KeyModifiers::kAlt));
  CHECK(ChordModifiersMatch({VirtualKey::kLMenu, KeyModifiers::kCtrl},
                            KeyModifiers::kCtrl | KeyModifiers::kAlt));
  CHECK_FALSE(ChordModifiersMatch({VirtualKey::kShift, KeyModifiers::kNone},
                                  KeyModifiers::kShift | KeyModifiers::kCtrl));
  CHECK_FALSE(ChordModifiersMatch({VirtualKey::kLShift, KeyModifiers::kNone},
                                  KeyModifiers::kShift | KeyModifiers::kCtrl));
  CHECK_FALSE(ChordModifiersMatch({VirtualKey::kK, KeyModifiers::kNone}, KeyModifiers::kShift));
  CHECK(ChordModifiersMatch({VirtualKey::kK, KeyModifiers::kShift}, KeyModifiers::kShift));
}

REX_TEST_CASE("Chords format with modifiers in the order Shift, Ctrl, Alt", "[hid][key_chord]") {
  const KeyModifiers all = KeyModifiers::kAlt | KeyModifiers::kCtrl | KeyModifiers::kShift;
  CHECK(KeyChordToString({VirtualKey::kK, all}) == "Shift+Ctrl+Alt+K");
  CHECK(KeyChordToString({VirtualKey::kK, KeyModifiers::kAlt | KeyModifiers::kShift}) ==
        "Shift+Alt+K");
  CHECK(KeyChordToString({VirtualKey::kF4, KeyModifiers::kAlt}) == "Alt+F4");
}

REX_TEST_CASE("Chord text round trips", "[hid][key_chord]") {
  constexpr std::array<std::string_view, 12> kTexts = {
      "F3",       "Backtick", "Shift+Up",     "Ctrl+K", "Alt+F4", "LMB", "Shift+Ctrl+Alt+Z",
      "Ctrl+MMB", "PageDown", "NumpadPeriod", "LShift", "RAlt"};
  for (const auto text : kTexts) {
    INFO(text);
    auto chord = ParseKeyChord(text);
    REQUIRE(chord);
    CHECK(KeyChordToString(*chord) == text);
  }
}

REX_TEST_CASE("A chord whose key has no name formats as empty", "[hid][key_chord]") {
  CHECK(KeyChordToString({VirtualKey::kXInputPadA, KeyModifiers::kShift}).empty());
  CHECK(KeyChordToString({VirtualKey::kNone, KeyModifiers::kCtrl}).empty());
}

REX_TEST_CASE("Lists split on commas and trim spaces and tabs", "[hid][key_chord]") {
  auto list = ParseKeyChordList(" Shift+W , A\t,,Ctrl+X ,");
  REQUIRE(list);
  REQUIRE(list->size() == 3);
  CHECK((*list)[0] == KeyChord{VirtualKey::kW, KeyModifiers::kShift});
  CHECK((*list)[1] == KeyChord{VirtualKey::kA});
  CHECK((*list)[2] == KeyChord{VirtualKey::kX, KeyModifiers::kCtrl});

  auto crlf = ParseKeyChordList("Shift+W,\r\nA\r\n");
  REQUIRE(crlf);
  CHECK(*crlf == std::vector<KeyChord>{{VirtualKey::kW, KeyModifiers::kShift}, {VirtualKey::kA}});

  auto pair = ParseKeyChordList("Q,I");
  REQUIRE(pair);
  CHECK(*pair == std::vector<KeyChord>{{VirtualKey::kQ}, {VirtualKey::kI}});

  auto empty = ParseKeyChordList("");
  REQUIRE(empty);
  CHECK(empty->empty());
  auto blanks = ParseKeyChordList(" , \t,");
  REQUIRE(blanks);
  CHECK(blanks->empty());
}

REX_TEST_CASE("A bad list item fails the whole list", "[hid][key_chord]") {
  auto list = ParseKeyChordList("A,NoSuchKey,B");
  REQUIRE_FALSE(list);
  CHECK(list.error().category == rex::ErrorCategory::kConfig);
  CHECK(list.error().message.find("NoSuchKey") != std::string::npos);
  CHECK_FALSE(ParseKeyChordList("A,Shift+Shift"));
}
