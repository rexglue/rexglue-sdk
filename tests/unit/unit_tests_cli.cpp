/**
 * @file        tests/unit/unit_tests_cli.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// The unit_tests executable on Android, for runs from adb shell. The tests are in the shared
// library an app loads, see android_main.cpp.
extern "C" int SDL_main(int argc, char** argv);

int main(int argc, char** argv) {
  return SDL_main(argc, argv);
}
