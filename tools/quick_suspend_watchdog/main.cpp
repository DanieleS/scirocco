/**
 * @file tools/quick_suspend_watchdog/main.cpp
 * @brief The Quick Suspend watchdog: a small helper the host starts before it suspends a game.
 *
 * It waits for the host to exit. If the host goes while the journal it wrote still names processes, it
 * resumes them (parents first, only a process that still runs under the recorded id and creation time),
 * deletes the journal and exits, so a host that crashed or was stopped cannot leave a game frozen for
 * good. When the host resumes everything itself it sets the named event `Local\Scirocco.QuickSuspendWatch.<host pid>`
 * and the helper exits without doing anything.
 *
 * Usage: scirocco_quick_suspend_watchdog.exe --host-pid N --host-started T --journal-dir DIR
 *
 * `T` is the host's creation time (100 ns since 1601), so a host id Windows gave to another program is
 * not mistaken for the host. The helper keeps a short log in DIR (quick-suspend-watch.log).
 */
// standard includes
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

// platform includes
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// windows.h first
#include <shellapi.h>

// local includes
#include "src/platform/windows/quick_suspend.h"

namespace {
  struct arguments_t {
    std::uint32_t host_pid = 0;
    std::uint64_t host_started = 0;
    std::filesystem::path journal_dir;
  };

  std::optional<std::uint64_t> parse_number(const std::wstring &text) {
    if (text.empty()) {
      return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const auto c : text) {
      if (c < L'0' || c > L'9' || value > (UINT64_MAX - 9) / 10) {
        return std::nullopt;
      }
      value = value * 10 + static_cast<std::uint64_t>(c - L'0');
    }
    return value;
  }

  std::optional<arguments_t> parse_arguments() {
    int count = 0;
    auto *argv = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!argv) {
      return std::nullopt;
    }
    arguments_t arguments;
    bool have_pid = false, have_started = false, have_dir = false;
    for (int i = 1; i + 1 < count; i += 2) {
      const std::wstring name = argv[i];
      const std::wstring value = argv[i + 1];
      if (name == L"--host-pid") {
        const auto number = parse_number(value);
        if (number && *number <= UINT32_MAX) {
          arguments.host_pid = static_cast<std::uint32_t>(*number);
          have_pid = true;
        }
      } else if (name == L"--host-started") {
        if (const auto number = parse_number(value)) {
          arguments.host_started = *number;
          have_started = true;
        }
      } else if (name == L"--journal-dir") {
        arguments.journal_dir = value;
        have_dir = !value.empty();
      }
    }
    LocalFree(argv);
    if (!have_pid || !have_started || !have_dir || arguments.host_pid == 0) {
      return std::nullopt;
    }
    return arguments;
  }

  void log_line(const std::filesystem::path &directory, const std::string &text) {
    SYSTEMTIME now;
    GetLocalTime(&now);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%04u-%02u-%02u %02u:%02u:%02u ", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
    std::ofstream out(directory / "quick-suspend-watch.log", std::ios::app);
    out << stamp << text << '\n';
  }
}  // namespace

int main() {
  const auto arguments = parse_arguments();
  if (!arguments) {
    return 2;
  }

  std::string error;
  const auto recovered = quick_suspend::windows::watch_host(arguments->host_pid, arguments->host_started, arguments->journal_dir, &error);
  if (recovered) {
    log_line(
      arguments->journal_dir,
      "the host (pid " + std::to_string(arguments->host_pid) + ") is gone: resumed " + std::to_string(recovered->recovery.resumed.size()) + " process(es) of \"" + recovered->journal.app_title + "\", " + std::to_string(recovered->recovery.gone) + " had already exited, " + std::to_string(recovered->recovery.failed.size()) + " could not be resumed"
    );
    for (const auto &[record, why] : recovered->recovery.failed) {
      log_line(arguments->journal_dir, "could not resume " + record.name + " (pid " + std::to_string(record.pid) + "): " + why);
    }
  }
  if (!error.empty()) {
    log_line(arguments->journal_dir, error);
    return 1;
  }
  return 0;
}
