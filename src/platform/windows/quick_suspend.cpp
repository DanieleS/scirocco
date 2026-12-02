/**
 * @file src/platform/windows/quick_suspend.cpp
 * @brief The Windows half of Quick Suspend. See quick_suspend.h.
 */
// this include
#include "quick_suspend.h"

// standard includes
#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <mutex>

// platform includes
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// windows.h first
#include <tlhelp32.h>

namespace quick_suspend::windows {
  namespace {
    using nt_call_t = LONG(NTAPI *)(HANDLE);

    constexpr LONG status_access_denied = static_cast<LONG>(0xC0000022);
    constexpr LONG status_process_is_terminating = static_cast<LONG>(0xC000010A);

    /// An owned handle.
    class handle_t {
    public:
      handle_t() = default;

      explicit handle_t(HANDLE handle):
          value(handle) {}

      handle_t(handle_t &&other) noexcept:
          value(std::exchange(other.value, nullptr)) {}

      handle_t &operator=(handle_t &&other) noexcept {
        if (this != &other) {
          reset();
          value = std::exchange(other.value, nullptr);
        }
        return *this;
      }

      handle_t(const handle_t &) = delete;
      handle_t &operator=(const handle_t &) = delete;

      ~handle_t() {
        reset();
      }

      void reset() {
        if (value && value != INVALID_HANDLE_VALUE) {
          CloseHandle(value);
        }
        value = nullptr;
      }

      HANDLE get() const {
        return value;
      }

      explicit operator bool() const {
        return value && value != INVALID_HANDLE_VALUE;
      }

    private:
      HANDLE value = nullptr;
    };

    std::uint64_t to_u64(const FILETIME &time) {
      return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    }

    /// The creation time of the process behind an open handle (0 when it cannot be read).
    std::uint64_t created_at(HANDLE process) {
      FILETIME created {}, exited {}, kernel {}, user {};
      if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) {
        return 0;
      }
      return to_u64(created);
    }

    std::string describe_error(const char *what, const DWORD code) {
      return std::string {what} + " failed (error " + std::to_string(code) + ")";
    }

    std::string to_utf8(const std::wstring_view text) {
      if (text.empty()) {
        return {};
      }
      const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
      std::string out(static_cast<std::size_t>(std::max(size, 0)), '\0');
      if (size > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
      }
      return out;
    }

    /// `NtSuspendProcess` and `NtResumeProcess`, resolved once; null where ntdll does not export them.
    struct nt_calls_t {
      nt_call_t suspend = nullptr;
      nt_call_t resume = nullptr;
    };

    const nt_calls_t &nt_calls() {
      static const nt_calls_t calls = [] {
        nt_calls_t found;
        if (const auto ntdll = GetModuleHandleW(L"ntdll.dll")) {
          found.suspend = reinterpret_cast<nt_call_t>(reinterpret_cast<void *>(GetProcAddress(ntdll, "NtSuspendProcess")));
          found.resume = reinterpret_cast<nt_call_t>(reinterpret_cast<void *>(GetProcAddress(ntdll, "NtResumeProcess")));
        }
        return found;
      }();
      return calls;
    }

    enum class open_status_e {
      opened,
      gone,
      protected_process,
    };

    /// The process `pid` opened for suspending, if it still runs as the process created at `started`.
    open_status_e open_for_suspend(const std::uint32_t pid, const std::uint64_t started, handle_t &out) {
      if (pid <= 4 || started == 0) {
        return open_status_e::gone;
      }
      handle_t process {OpenProcess(PROCESS_SUSPEND_RESUME | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
      if (!process) {
        if (GetLastError() == ERROR_ACCESS_DENIED) {
          // It may run under another identity we may not open either; only a process we can see as the
          // one recorded counts as protected.
          return creation_time(pid) == started ? open_status_e::protected_process : open_status_e::gone;
        }
        return open_status_e::gone;
      }
      if (created_at(process.get()) != started) {
        return open_status_e::gone;
      }
      out = std::move(process);
      return open_status_e::opened;
    }

    /// FNV-1a over the lowercased path: one lock per profile.
    std::uint64_t path_hash(const std::filesystem::path &directory) {
      std::wstring text = directory.native();
      std::ranges::transform(text, text.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
      });
      std::uint64_t hash = 0xcbf29ce484222325ULL;
      for (const auto byte : to_utf8(text)) {
        hash ^= static_cast<std::uint8_t>(byte);
        hash *= 0x100000001b3ULL;
      }
      return hash;
    }

    std::wstring hex(const std::uint64_t value) {
      constexpr auto digits = L"0123456789abcdef";
      std::wstring text;
      for (int shift = 60; shift >= 0; shift -= 4) {
        text += digits[(value >> shift) & 0xF];
      }
      return text;
    }

    std::wstring done_event_name(const std::uint32_t host_pid) {
      return L"Local\\Scirocco.QuickSuspendWatch." + std::to_wstring(host_pid);
    }

    /// This host's helper and the event that tells it nothing is suspended.
    struct watch_slot_t {
      handle_t process;
      handle_t done;
    };

    std::mutex &watch_mutex() {
      static std::mutex mutex;
      return mutex;
    }

    watch_slot_t &watch_slot() {
      static watch_slot_t slot;
      return slot;
    }

    std::filesystem::path watchdog_path() {
      wchar_t buffer[MAX_PATH * 4];
      const auto length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
      if (length == 0 || length >= std::size(buffer)) {
        return {};
      }
      const auto directory = std::filesystem::path {std::wstring {buffer, length}}.parent_path();
      std::error_code ec;
      for (const auto &candidate : {directory / "tools" / watchdog_executable, directory / watchdog_executable}) {
        if (std::filesystem::exists(candidate, ec)) {
          return candidate;
        }
      }
      return {};
    }

    std::wstring quote(const std::wstring &text) {
      return L"\"" + text + L"\"";
    }
  }  // namespace

  std::uint64_t creation_time(const std::uint32_t pid) {
    if (pid == 0) {
      return 0;
    }
    handle_t process {OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
    return process ? created_at(process.get()) : 0;
  }

  std::pair<std::uint32_t, std::uint64_t> self_identity() {
    const auto pid = GetCurrentProcessId();
    return {pid, created_at(GetCurrentProcess())};
  }

  bool alive(const std::uint32_t pid, const std::uint64_t started) {
    return started != 0 && creation_time(pid) == started;
  }

  std::vector<process_t> list_processes() {
    std::vector<process_t> processes;
    handle_t snapshot {CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)};
    if (!snapshot) {
      return processes;
    }
    PROCESSENTRY32W entry {};
    entry.dwSize = sizeof(entry);
    for (bool more = Process32FirstW(snapshot.get(), &entry); more; more = Process32NextW(snapshot.get(), &entry)) {
      process_t process;
      process.pid = entry.th32ProcessID;
      process.parent = entry.th32ParentProcessID;
      process.started = creation_time(entry.th32ProcessID);
      process.name = to_utf8(entry.szExeFile);
      processes.push_back(std::move(process));
    }
    return processes;
  }

  suspend_result_t suspend_process(const std::uint32_t pid, const std::uint64_t started) {
    handle_t process;
    switch (open_for_suspend(pid, started, process)) {
      case open_status_e::gone:
        return {suspend_status_e::gone, {}};
      case open_status_e::protected_process:
        return {suspend_status_e::protected_process, {}};
      case open_status_e::opened:
        break;
    }
    const auto call = nt_calls().suspend;
    if (!call) {
      return {suspend_status_e::os_error, "Windows offers no process suspend in ntdll.dll"};
    }
    const auto status = call(process.get());
    if (status >= 0) {
      return {};
    }
    if (status == status_access_denied) {
      return {suspend_status_e::protected_process, {}};
    }
    if (status == status_process_is_terminating) {
      return {suspend_status_e::gone, {}};
    }
    char text[64];
    snprintf(text, sizeof(text), "NtSuspendProcess failed (0x%08lx)", static_cast<unsigned long>(status));
    return {suspend_status_e::os_error, text};
  }

  thaw_result_t resume_process(const std::uint32_t pid, const std::uint64_t started) {
    handle_t process;
    switch (open_for_suspend(pid, started, process)) {
      case open_status_e::gone:
        return {thaw_result_t::gone, {}};
      case open_status_e::protected_process:
        return {thaw_result_t::failed, "Windows protects the process"};
      case open_status_e::opened:
        break;
    }
    const auto call = nt_calls().resume;
    if (!call) {
      return {thaw_result_t::failed, "Windows offers no process resume in ntdll.dll"};
    }
    const auto status = call(process.get());
    if (status >= 0) {
      return {thaw_result_t::done, {}};
    }
    if (status == status_process_is_terminating) {
      return {thaw_result_t::gone, {}};
    }
    char text[64];
    snprintf(text, sizeof(text), "NtResumeProcess failed (0x%08lx)", static_cast<unsigned long>(status));
    return {thaw_result_t::failed, text};
  }

  bool write_file_durably(const std::filesystem::path &path, const std::string_view bytes) {
    auto temporary = path;
    temporary += L".tmp";
    {
      handle_t file {CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
      if (!file) {
        return false;
      }
      std::size_t written = 0;
      while (written < bytes.size()) {
        DWORD done = 0;
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - written, 1U << 20));
        if (!WriteFile(file.get(), bytes.data() + written, chunk, &done, nullptr) || done == 0) {
          file.reset();
          DeleteFileW(temporary.c_str());
          return false;
        }
        written += done;
      }
      if (!FlushFileBuffers(file.get())) {
        file.reset();
        DeleteFileW(temporary.c_str());
        return false;
      }
    }
    if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      DeleteFileW(temporary.c_str());
      return false;
    }
    return true;
  }

  journal_lock_t::journal_lock_t(journal_lock_t &&other) noexcept:
      handle(std::exchange(other.handle, nullptr)) {}

  journal_lock_t &journal_lock_t::operator=(journal_lock_t &&other) noexcept {
    if (this != &other) {
      this->~journal_lock_t();
      handle = std::exchange(other.handle, nullptr);
    }
    return *this;
  }

  journal_lock_t::~journal_lock_t() {
    if (handle) {
      ReleaseMutex(handle);
      CloseHandle(handle);
      handle = nullptr;
    }
  }

  std::optional<journal_lock_t> journal_lock_t::acquire(const std::filesystem::path &directory, const std::chrono::milliseconds timeout) {
    const auto name = L"Local\\Scirocco.QuickSuspendJournal." + hex(path_hash(directory));
    HANDLE mutex = CreateMutexW(nullptr, FALSE, name.c_str());
    if (!mutex) {
      return std::nullopt;
    }
    const auto waited = WaitForSingleObject(mutex, static_cast<DWORD>(timeout.count()));
    if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) {
      CloseHandle(mutex);
      return std::nullopt;
    }
    return journal_lock_t {mutex};
  }

  bool save_journal_locked(const std::filesystem::path &directory, const journal_t &journal, std::string *error) {
    const auto lock = journal_lock_t::acquire(directory);
    if (!lock) {
      if (error) {
        *error = "the Quick Suspend journal is busy";
      }
      return false;
    }
    if (!save_journal(directory, journal, write_file_durably)) {
      if (error) {
        *error = "the Quick Suspend journal could not be written to " + journal_path(directory).string();
      }
      return false;
    }
    return true;
  }

  bool remove_journal_locked(const std::filesystem::path &directory, std::string *error) {
    const auto lock = journal_lock_t::acquire(directory);
    if (!lock) {
      if (error) {
        *error = "the Quick Suspend journal is busy";
      }
      return false;
    }
    if (!remove_journal(directory)) {
      if (error) {
        *error = "the Quick Suspend journal could not be removed from " + journal_path(directory).string();
      }
      return false;
    }
    return true;
  }

  bool start_watchdog(const std::filesystem::path &directory, std::string *error) {
    const auto fail = [&](std::string message) {
      if (error) {
        *error = std::move(message);
      }
      return false;
    };

    std::lock_guard lock {watch_mutex()};
    auto &slot = watch_slot();
    if (slot.process && WaitForSingleObject(slot.process.get(), 0) == WAIT_TIMEOUT) {
      return true;
    }
    slot.process.reset();

    const auto executable = watchdog_path();
    if (executable.empty()) {
      return fail("the Quick Suspend watchdog is not installed next to the host");
    }

    const auto host = self_identity();
    handle_t done {CreateEventW(nullptr, TRUE, FALSE, done_event_name(host.first).c_str())};
    if (!done) {
      return fail(describe_error("creating the watchdog's event", GetLastError()));
    }
    // A helper that ran before has exited; its signal must not end the next one.
    ResetEvent(done.get());

    const auto command = quote(executable.native()) + L" --host-pid " + std::to_wstring(host.first) + L" --host-started " + std::to_wstring(host.second) + L" --journal-dir " + quote(directory.native());

    const auto spawn = [&](const DWORD flags, PROCESS_INFORMATION &info) {
      STARTUPINFOW startup {};
      startup.cb = sizeof(startup);
      std::wstring mutable_command = command;
      return CreateProcessW(executable.c_str(), mutable_command.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &startup, &info) != FALSE;
    };

    // Out of the host's job, so a service stop does not end it with the host. A job that forbids that (a
    // terminal, a launcher) refuses with access denied; the helper then stays in it and still covers a crash.
    PROCESS_INFORMATION info {};
    if (!spawn(CREATE_BREAKAWAY_FROM_JOB | CREATE_NO_WINDOW, info) && !spawn(CREATE_NO_WINDOW, info)) {
      return fail(describe_error("starting the Quick Suspend watchdog", GetLastError()));
    }
    CloseHandle(info.hThread);
    slot.process = handle_t {info.hProcess};
    slot.done = std::move(done);
    return true;
  }

  void release_watchdog() {
    std::lock_guard lock {watch_mutex()};
    auto &slot = watch_slot();
    if (!slot.process) {
      slot.done.reset();
      return;
    }
    if (slot.done) {
      SetEvent(slot.done.get());
    }
    // Hold the event until the helper saw it, so a new one cannot reset it first.
    if (WaitForSingleObject(slot.process.get(), 500) == WAIT_TIMEOUT) {
      TerminateProcess(slot.process.get(), 0);
      WaitForSingleObject(slot.process.get(), 500);
    }
    slot.process.reset();
    slot.done.reset();
  }

  std::optional<recovered_t> recover_owned(const std::filesystem::path &directory, const std::function<bool(const journal_t &)> &owns, std::string *error) {
    const auto lock = journal_lock_t::acquire(directory);
    if (!lock) {
      if (error) {
        *error = "the Quick Suspend journal is busy";
      }
      return std::nullopt;
    }
    auto loaded = load_journal(directory);
    if (loaded.status == load_status_e::unreadable || loaded.status == load_status_e::newer) {
      if (error) {
        *error = loaded.error;
      }
      return std::nullopt;
    }
    if (loaded.status == load_status_e::none || !owns(loaded.journal)) {
      return std::nullopt;
    }

    recovered_t recovered;
    recovered.recovery = recover(loaded.journal, [](std::uint32_t pid, std::uint64_t started) {
      return resume_process(pid, started);
    });
    if (recovered.recovery.complete()) {
      if (!remove_journal(directory) && error) {
        *error = "the Quick Suspend journal could not be removed from " + journal_path(directory).string();
      }
    } else if (!save_journal(directory, remaining_after(loaded.journal, recovered.recovery), write_file_durably) && error) {
      *error = "the Quick Suspend journal could not be updated in " + journal_path(directory).string();
    }
    recovered.journal = std::move(loaded.journal);
    return recovered;
  }

  start_recovery_t recover_at_start(const std::filesystem::path &directory) {
    start_recovery_t result;
    const auto me = self_identity();
    {
      const auto lock = journal_lock_t::acquire(directory);
      if (!lock) {
        result.error = "the Quick Suspend journal is busy";
        return result;
      }
      const auto loaded = load_journal(directory);
      if (loaded.status == load_status_e::unreadable || loaded.status == load_status_e::newer) {
        const auto aside = set_aside_journal(directory);
        result.error = loaded.error + (aside ? "; it was set aside as " + aside->string() : "; it could not be set aside");
        return result;
      }
    }
    result.recovered = recover_owned(
      directory,
      [&](const journal_t &journal) {
        return stale(journal, me, alive);
      },
      &result.error
    );
    return result;
  }

  std::optional<recovered_t> watch_host(const std::uint32_t host_pid, const std::uint64_t host_started, const std::filesystem::path &directory, std::string *error) {
    handle_t done {CreateEventW(nullptr, TRUE, FALSE, done_event_name(host_pid).c_str())};
    if (!done) {
      if (error) {
        *error = describe_error("opening the watchdog's event", GetLastError());
      }
      return std::nullopt;
    }

    const auto loaded = load_journal(directory);
    std::optional<journal_t> journal;
    if (loaded.status == load_status_e::ok) {
      journal = loaded.journal;
    } else if (loaded.status != load_status_e::none) {
      if (error) {
        *error = loaded.error;
      }
      return std::nullopt;
    }

    handle_t host {OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, host_pid)};
    const bool host_running = host && created_at(host.get()) == host_started;
    const auto signalled = [&] {
      return WaitForSingleObject(done.get(), 0) == WAIT_OBJECT_0;
    };

    auto step = watch_step(journal, host_pid, host_running, signalled());
    if (step == watch_step_e::wait) {
      const HANDLE handles[] {host.get(), done.get()};
      const auto waited = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
      if (waited != WAIT_OBJECT_0 && waited != WAIT_OBJECT_0 + 1) {
        if (error) {
          *error = "waiting for the host failed";
        }
        return std::nullopt;
      }
      // The host sets the event before it exits; a signalled event means nothing is suspended any more.
      step = signalled() ? watch_step_e::done : watch_step_e::resume;
    }
    if (step != watch_step_e::resume) {
      return std::nullopt;
    }

    return recover_owned(
      directory,
      [&](const journal_t &owner) {
        return owner.host_pid == host_pid && owner.host_started == host_started;
      },
      error
    );
  }
}  // namespace quick_suspend::windows
