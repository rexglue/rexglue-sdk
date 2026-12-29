/**
 * @file        shadergen/run_process.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "run_process.h"

#include <array>
#include <format>

#ifdef _WIN32
#include <windows.h>

#include <thread>

#include <rex/platform/process.h>
#else
#include <cerrno>
#include <csignal>
#include <cstring>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
extern char** environ;
#endif
#endif

namespace rexglue::cli {

#ifdef _WIN32

namespace {

/** Closes a handle when it goes out of scope. */
class Handle {
 public:
  Handle() = default;
  explicit Handle(HANDLE handle) : handle_(handle) {}
  ~Handle() { Close(); }

  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;

  HANDLE Get() const { return handle_; }
  HANDLE* Put() { return &handle_; }

  void Close() {
    if (handle_ && handle_ != INVALID_HANDLE_VALUE) {
      CloseHandle(handle_);
    }
    handle_ = nullptr;
  }

 private:
  HANDLE handle_ = nullptr;
};

std::string DescribeLastError(const char* what) {
  return std::format("{} failed with error {}", what, GetLastError());
}

}  // namespace

ProcessResult RunProcess(const std::filesystem::path& executable,
                         const std::vector<std::string>& arguments,
                         std::chrono::milliseconds timeout) {
  ProcessResult result;
  SECURITY_ATTRIBUTES inheritable = {sizeof(inheritable), nullptr, TRUE};
  Handle read_end;
  Handle write_end;
  if (!CreatePipe(read_end.Put(), write_end.Put(), &inheritable, 0)) {
    result.error = DescribeLastError("CreatePipe");
    return result;
  }
  SetHandleInformation(read_end.Get(), HANDLE_FLAG_INHERIT, 0);
  Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (input.Get() == INVALID_HANDLE_VALUE) {
    result.error = DescribeLastError("opening NUL");
    return result;
  }

  // Only the two handles below are inherited, so a process started on another thread at the same
  // time does not keep this pipe open.
  SIZE_T list_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &list_size);
  std::vector<char> list_storage(list_size);
  auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list_storage.data());
  if (!InitializeProcThreadAttributeList(list, 1, 0, &list_size)) {
    result.error = DescribeLastError("InitializeProcThreadAttributeList");
    return result;
  }
  std::array<HANDLE, 2> inherited = {input.Get(), write_end.Get()};
  const bool listed = UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                static_cast<void*>(inherited.data()),
                                                sizeof(inherited), nullptr, nullptr);
  if (!listed) {
    result.error = DescribeLastError("UpdateProcThreadAttribute");
    DeleteProcThreadAttributeList(list);
    return result;
  }

  STARTUPINFOEXW startup = {};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = input.Get();
  startup.StartupInfo.hStdOutput = write_end.Get();
  startup.StartupInfo.hStdError = write_end.Get();
  startup.lpAttributeList = list;

  std::wstring command = rex::platform::detail::BuildCommandLine(executable.native(), arguments);
  PROCESS_INFORMATION info = {};
  const BOOL created = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                                      EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr,
                                      nullptr, &startup.StartupInfo, &info);
  DeleteProcThreadAttributeList(list);
  if (!created) {
    result.error = DescribeLastError("CreateProcess");
    return result;
  }
  result.started = true;
  Handle process(info.hProcess);
  Handle thread(info.hThread);
  write_end.Close();
  input.Close();

  std::thread reader([&] {
    std::array<char, 4096> buffer;
    DWORD got = 0;
    while (
        ReadFile(read_end.Get(), buffer.data(), static_cast<DWORD>(buffer.size()), &got, nullptr) &&
        got > 0) {
      result.output.append(buffer.data(), got);
    }
  });
  if (WaitForSingleObject(process.Get(), static_cast<DWORD>(timeout.count())) == WAIT_TIMEOUT) {
    TerminateProcess(process.Get(), 1);
    result.timed_out = true;
    WaitForSingleObject(process.Get(), INFINITE);
  }
  reader.join();

  DWORD code = 0;
  GetExitCodeProcess(process.Get(), &code);
  result.crashed = !result.timed_out && (code & 0xC0000000u) == 0xC0000000u;
  result.status = static_cast<long>(code);
  return result;
}

#else

ProcessResult RunProcess(const std::filesystem::path& executable,
                         const std::vector<std::string>& arguments,
                         std::chrono::milliseconds timeout) {
  ProcessResult result;
  std::array<int, 2> pipe_ends = {-1, -1};
  if (pipe(pipe_ends.data()) != 0) {
    result.error = std::format("pipe failed ({})", std::strerror(errno));
    return result;
  }
  // Close on exec, so a process started on another thread at the same time does not keep the pipe
  // open. The duplicates below are not affected.
  fcntl(pipe_ends[0], F_SETFD, FD_CLOEXEC);
  fcntl(pipe_ends[1], F_SETFD, FD_CLOEXEC);

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, pipe_ends[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&actions, pipe_ends[1], STDERR_FILENO);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);

  std::vector<std::string> storage;
  storage.reserve(arguments.size() + 1);
  storage.push_back(executable.string());
  storage.insert(storage.end(), arguments.begin(), arguments.end());
  std::vector<char*> argv;
  argv.reserve(storage.size() + 1);
  for (std::string& argument : storage) {
    argv.push_back(argument.data());
  }
  argv.push_back(nullptr);

  pid_t pid = 0;
  const int spawned =
      posix_spawn(&pid, executable.c_str(), &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  close(pipe_ends[1]);
  if (spawned != 0) {
    close(pipe_ends[0]);
    result.error =
        std::format("{} cannot be started ({})", executable.string(), std::strerror(spawned));
    return result;
  }
  result.started = true;

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::array<char, 4096> buffer;
  for (;;) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) {
      kill(pid, SIGKILL);
      result.timed_out = true;
      break;
    }
    pollfd wait = {pipe_ends[0], POLLIN, 0};
    const int ready = poll(&wait, 1, static_cast<int>(left.count()));
    if (ready < 0 && errno == EINTR) {
      continue;
    }
    if (ready == 0) {
      continue;
    }
    if (ready < 0) {
      break;
    }
    const ssize_t got = read(pipe_ends[0], buffer.data(), buffer.size());
    if (got > 0) {
      result.output.append(buffer.data(), static_cast<size_t>(got));
    } else if (got == 0 || errno != EINTR) {
      break;
    }
  }
  close(pipe_ends[0]);

  int wait_status = 0;
  while (waitpid(pid, &wait_status, 0) < 0 && errno == EINTR) {}
  if (WIFSIGNALED(wait_status)) {
    result.crashed = !result.timed_out;
    result.status = WTERMSIG(wait_status);
  } else if (WIFEXITED(wait_status)) {
    result.status = WEXITSTATUS(wait_status);
  }
  return result;
}

#endif

std::string DescribeFailure(std::string_view name, const ProcessResult& run,
                            std::chrono::milliseconds timeout) {
  if (!run.started) {
    return run.error;
  }
  if (run.timed_out) {
    return std::format("{} did not finish within {} seconds and was stopped\n{}", name,
                       std::chrono::duration_cast<std::chrono::seconds>(timeout).count(),
                       run.output);
  }
  if (run.crashed) {
    return std::format("{} crashed with status {}\n{}", name, run.status, run.output);
  }
  if (run.status != 0) {
    return run.output.empty()
               ? std::format("{} exited with status {} and printed nothing", name, run.status)
               : run.output;
  }
  return {};
}

}  // namespace rexglue::cli
