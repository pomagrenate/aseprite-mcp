// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include "src/mcp/aseprite_process.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#else
  #include <cerrno>
  #include <csignal>
  #include <cstring>
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <sys/types.h>
  #include <sys/wait.h>
  #include <unistd.h>
#endif

namespace aseprite_mcp {

namespace {

constexpr int kDefaultTimeoutMs = 60000;
constexpr int kPollIntervalMs = 10;

int ResolveTimeoutMs(int timeout_ms) {
  if (timeout_ms > 0)
    return timeout_ms;
  const char* env = std::getenv("ASEPRITE_TIMEOUT_SECONDS");
  if (env) {
    try {
      double seconds = std::stod(env);
      if (seconds > 0)
        return static_cast<int>(seconds * 1000.0);
    } catch (...) {
    }
  }
  return kDefaultTimeoutMs;
}

// Drains a pipe on a helper thread so the child can never block on a
// full stdout/stderr buffer while the parent waits for exit.
// `handle` is a HANDLE on Windows and an fd on POSIX.
void DrainPipe(intptr_t handle, std::string* sink) {
#ifdef _WIN32
  HANDLE h = reinterpret_cast<HANDLE>(handle);
  char buffer[8192];
  DWORD read = 0;
  while (ReadFile(h, buffer, sizeof(buffer), &read, nullptr) &&
         read > 0) {
    sink->append(buffer, read);
  }
#else
  char buffer[8192];
  ssize_t n;
  while ((n = read(static_cast<int>(handle), buffer, sizeof(buffer))) > 0)
    sink->append(buffer, static_cast<size_t>(n));
#endif
}

#ifdef _WIN32

std::wstring Utf8ToWide(const std::string& utf8) {
  if (utf8.empty())
    return {};
  int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                 static_cast<int>(utf8.size()), nullptr, 0);
  std::wstring wide(static_cast<size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                      static_cast<int>(utf8.size()), wide.data(), size);
  return wide;
}

std::string WideToUtf8(const wchar_t* wide, size_t len) {
  if (len == 0)
    return {};
  int size = WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(len),
                                 nullptr, 0, nullptr, nullptr);
  std::string utf8(static_cast<size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide, static_cast<int>(len), utf8.data(),
                      size, nullptr, nullptr);
  return utf8;
}

// Quotes one argument for the Windows command line: embedded quotes
// and the backslashes that precede them must be escaped.
std::wstring QuoteArg(const std::string& arg) {
  if (arg.find_first_of(" \t\n\"") == std::string::npos)
    return Utf8ToWide(arg);

  std::wstring out = L"\"";
  size_t backslashes = 0;
  for (char ch : arg) {
    if (ch == '\\') {
      ++backslashes;
      continue;
    }
    if (ch == '"') {
      out.append(backslashes * 2 + 1, L'\\');
      out += L'"';
    } else {
      out.append(backslashes, L'\\');
      out += static_cast<wchar_t>(static_cast<unsigned char>(ch));
    }
    backslashes = 0;
  }
  out.append(backslashes * 2, L'\\');
  out += L'"';
  return out;
}

ProcessResult RunWindows(const std::wstring& exe,
                         const std::vector<std::string>& args,
                         int timeout_ms) {
  ProcessResult result;

  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE out_read = nullptr, out_write = nullptr;
  HANDLE err_read = nullptr, err_write = nullptr;
  if (!CreatePipe(&out_read, &out_write, &sa, 0) ||
      !CreatePipe(&err_read, &err_write, &sa, 0)) {
    result.error = "Failed to create stdout/stderr pipes";
    return result;
  }
  SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);

  // Child stdin comes from NUL so it can never consume the MCP pipe.
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ, &sa,
                           OPEN_EXISTING, 0, nullptr);

  // argv[0] must be the executable path: CreateProcess only uses
  // lpApplicationName to locate the image, argv parsing still reads
  // the first command-line token as argv[0].
  std::wstring cmd = L"\"" + exe + L"\"";
  for (const auto& arg : args) {
    cmd += L' ';
    cmd += QuoteArg(arg);
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput =
      nul != INVALID_HANDLE_VALUE ? nul : GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = out_write;
  si.hStdError = err_write;

  PROCESS_INFORMATION pi{};
  std::wstring mutable_cmd = cmd;
  BOOL created = CreateProcessW(exe.c_str(), mutable_cmd.data(), nullptr,
                                nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                nullptr, &si, &pi);

  CloseHandle(out_write);
  CloseHandle(err_write);
  if (nul != INVALID_HANDLE_VALUE)
    CloseHandle(nul);

  if (!created) {
    result.error =
        "CreateProcess failed (error " + std::to_string(GetLastError()) + ")";
    CloseHandle(out_read);
    CloseHandle(err_read);
    return result;
  }

  std::thread out_thread(DrainPipe, reinterpret_cast<intptr_t>(out_read),
                         &result.output);
  std::thread err_thread(DrainPipe, reinterpret_cast<intptr_t>(err_read),
                         &result.error);

  DWORD wait =
      WaitForSingleObject(pi.hProcess, static_cast<DWORD>(timeout_ms));
  if (wait == WAIT_TIMEOUT) {
    result.timed_out = true;
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 5000);
  }

  DWORD exit_code = 1;
  GetExitCodeProcess(pi.hProcess, &exit_code);
  result.success = !result.timed_out && exit_code == 0;
  if (result.timed_out)
    result.error += "Process timed out and was killed";

  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  CloseHandle(out_read);
  CloseHandle(err_read);
  out_thread.join();
  err_thread.join();
  return result;
}

#else  // POSIX

ProcessResult RunPosix(const std::string& exe,
                       const std::vector<std::string>& args,
                       int timeout_ms) {
  ProcessResult result;

  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
    result.error = "Failed to create pipes";
    return result;
  }

  pid_t pid = fork();
  if (pid < 0) {
    result.error = "fork() failed";
    close(out_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[0]);
    close(err_pipe[1]);
    return result;
  }

  if (pid == 0) {
    // Child: stdin from /dev/null, stdout/stderr to pipes.
    int devnull = open("/dev/null", O_RDONLY);
    dup2(devnull, STDIN_FILENO);
    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(err_pipe[1], STDERR_FILENO);
    close(out_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[0]);
    close(err_pipe[1]);
    close(devnull);

    std::vector<std::string> storage = args;
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(exe.c_str()));
    for (auto& arg : storage)
      argv.push_back(arg.data());
    argv.push_back(nullptr);
    execvp(exe.c_str(), argv.data());
    _exit(127);
  }

  close(out_pipe[1]);
  close(err_pipe[1]);

  std::thread out_thread(DrainPipe, out_pipe[0], &result.output);
  std::thread err_thread(DrainPipe, err_pipe[0], &result.error);

  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::milliseconds(timeout_ms);
  int status = 0;
  bool exited = false;
  while (std::chrono::steady_clock::now() < deadline) {
    pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid) {
      exited = true;
      break;
    }
    std::this_thread::sleep_for(
        std::chrono::milliseconds(kPollIntervalMs));
  }
  if (!exited) {
    result.timed_out = true;
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
  }

  result.success = exited && WIFEXITED(status) && WEXITSTATUS(status) == 0;
  if (result.timed_out)
    result.error += "Process timed out and was killed";

  out_thread.join();
  err_thread.join();
  close(out_pipe[0]);
  close(err_pipe[0]);
  return result;
}

#endif

}  // namespace

std::string AsepriteProcess::FindAsepritePath() {
#ifdef _WIN32
  const char* env_path = std::getenv("ASEPRITE_PATH");
  if (env_path && *env_path)
    return env_path;

  wchar_t module_path[MAX_PATH * 4] = {};
  DWORD len = GetModuleFileNameW(nullptr, module_path, MAX_PATH * 4);
  if (len > 0 && len < MAX_PATH * 4) {
    std::wstring dir(module_path, len);
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
      dir.resize(slash + 1);
      dir += L"aseprite.exe";
      if (GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES)
        return WideToUtf8(dir.data(), dir.size());
    }
  }

  wchar_t found[MAX_PATH * 4] = {};
  if (SearchPathW(nullptr, L"aseprite.exe", nullptr, MAX_PATH * 4, found,
                  nullptr) > 0)
    return WideToUtf8(found, wcslen(found));
  return {};
#else
  const char* env_path = std::getenv("ASEPRITE_PATH");
  if (env_path && *env_path)
    return env_path;

  char self[4096];
  ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
  if (n > 0) {
    self[n] = '\0';
    std::string dir(self);
    size_t slash = dir.find_last_of('/');
    if (slash != std::string::npos) {
      std::string candidate = dir.substr(0, slash + 1) + "aseprite";
      if (access(candidate.c_str(), X_OK) == 0)
        return candidate;
    }
  }

  const char* path_env = std::getenv("PATH");
  if (path_env) {
    std::string path_env_str(path_env);
    size_t start = 0;
    while (start <= path_env_str.size()) {
      size_t colon = path_env_str.find(':', start);
      std::string dir = path_env_str.substr(
          start, colon == std::string::npos ? std::string::npos
                                            : colon - start);
      if (!dir.empty()) {
        std::string candidate = dir + "/aseprite";
        if (access(candidate.c_str(), X_OK) == 0)
          return candidate;
      }
      if (colon == std::string::npos)
        break;
      start = colon + 1;
    }
  }
  return {};
#endif
}

namespace {

long CurrentPid() {
#ifdef _WIN32
  return static_cast<long>(GetCurrentProcessId());
#else
  return static_cast<long>(getpid());
#endif
}

}  // namespace

ProcessResult AsepriteProcess::Run(const std::vector<std::string>& args,
                                  int timeout_ms) {
  std::string exe = FindAsepritePath();
  ProcessResult result;
  if (exe.empty()) {
    result.error =
        "aseprite executable not found (set ASEPRITE_PATH or install "
        "aseprite next to aseprite-mcp)";
    return result;
  }

#ifdef _WIN32
  return RunWindows(Utf8ToWide(exe), args, ResolveTimeoutMs(timeout_ms));
#else
  return RunPosix(exe, args, ResolveTimeoutMs(timeout_ms));
#endif
}

ProcessResult AsepriteProcess::RunLuaScript(const std::string& script,
                                            const std::string& filename,
                                            int timeout_ms) {
  static std::atomic<int> counter{0};
  std::filesystem::path tmp =
      std::filesystem::temp_directory_path() /
      ("aseprite_mcp_" + std::to_string(CurrentPid()) + "_" +
       std::to_string(counter.fetch_add(1)) + ".lua");

  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) {
      ProcessResult result;
      result.error = "Failed to write temp Lua script: " + tmp.string();
      return result;
    }
    out << script;
  }

  std::vector<std::string> args = {"--batch"};
  if (!filename.empty())
    args.push_back(filename);
  args.push_back("--script");
  args.push_back(tmp.string());

  ProcessResult result = Run(args, timeout_ms);
  if (!std::getenv("ASEPRITE_MCP_KEEP_LUA"))
    std::filesystem::remove(tmp);
  return result;
}

ProcessResult AsepriteProcess::RunLuaScriptChecked(
    const std::string& script,
    const std::string& filename,
    int timeout_ms) {
  ProcessResult result = RunLuaScript(script, filename, timeout_ms);
  if (!result.success)
    return result;

  // Scan stdout for the "ERROR:<message>" protocol line.
  size_t pos = 0;
  while (pos <= result.output.size()) {
    size_t eol = result.output.find('\n', pos);
    std::string line = result.output.substr(
        pos, eol == std::string::npos ? std::string::npos : eol - pos);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.rfind("ERROR:", 0) == 0) {
      ProcessResult failed;
      failed.error = line.substr(6);
      return failed;
    }
    if (eol == std::string::npos)
      break;
    pos = eol + 1;
  }
  return result;
}

}  // namespace aseprite_mcp
