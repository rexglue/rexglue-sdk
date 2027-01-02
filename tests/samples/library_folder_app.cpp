/**
 * @file        tests/samples/library_folder_app.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdio>
#include <filesystem>
#include <system_error>

#include <rex/app/app.h>
#include <rex/platform/dynlib.h>
#include <rex/platform/file.h>

// Defined by the sample module that is compiled into this program.
bool IsSampleModuleStarted();

class LibraryFolderTool : public rex::app::App {
 public:
  LibraryFolderTool() : App("library_folder") {}

 protected:
  void OnRun() override {}
};

int LibraryFolderMain(LibraryFolderTool& tool, const rex::CLIArgList& args) {
  const std::filesystem::path expected = rex::platform::GetExecutableFolder() / "lib";
  const std::filesystem::path actual = rex::platform::GetLibraryFolder();
  std::error_code ec;
  if (!std::filesystem::equivalent(expected, actual, ec)) {
    std::fprintf(stderr, "The libraries came from %s, not from %s\n", actual.string().c_str(),
                 expected.string().c_str());
    return 1;
  }
  for (const char* file : {SDL3_DRIVER_FILE, SAMPLE_MODULE_FILE}) {
    rex::platform::DynamicLibrary library;
    if (!library.Load(expected / file)) {
      std::fprintf(stderr, "%s did not load: %s\n", file, library.GetLastError().c_str());
      return 1;
    }
  }
  if (tool.Init(args)) {
    if (!IsSampleModuleStarted()) {
      std::fprintf(stderr, "The compiled in module did not start\n");
      tool.Shutdown();
      return 1;
    }
    tool.Run();
  }
  return tool.Shutdown();
}

REX_CONSOLE_APP_MAIN(LibraryFolderTool, LibraryFolderMain)
