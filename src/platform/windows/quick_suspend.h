/**
 * @file src/platform/windows/quick_suspend.h
 * @brief The Windows half of Quick Suspend: listing processes, suspending and resuming one by identity,
 *        the journal's lock and durable write, the watchdog helper and the recovery of a journal a host
 *        left behind.
 *
 * Shared by the host and by the watchdog helper (tools/quick_suspend_watchdog), so it needs nothing
 * beyond the Windows API and src/quick_suspend.*: no logging, no configuration.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// local includes
#include "src/quick_suspend.h"

namespace quick_suspend::windows {
  /// The file name of the watchdog helper, installed in `tools` next to the host's executable.
  inline constexpr const char *watchdog_executable = "scirocco_quick_suspend_watchdog.exe";

  /// A process's creation time (100 ns since 1601), 0 when it cannot be read.
  std::uint64_t creation_time(std::uint32_t pid);
  /// This process's identity: id and creation time.
  std::pair<std::uint32_t, std::uint64_t> self_identity();
  /// Whether a process runs under the identity (id, creation time).
  bool alive(std::uint32_t pid, std::uint64_t started);
  /// Every process on the PC, any session, with its creation time (0 when unreadable).
  std::vector<process_t> list_processes();

  enum class suspend_status_e {
    ok,
    gone,  ///< It exited, or its id now belongs to another process.
    protected_process,  ///< Windows refuses to open or suspend it.
    os_error,  ///< `error` says why.
  };

  struct suspend_result_t {
    suspend_status_e status = suspend_status_e::ok;
    std::string error;
  };

  /**
   * @brief Suspend the process `pid` created at `started`: every thread stops until resumed. The process is
   *        opened once and its creation time read through that handle, so an id Windows gave to another
   *        program since is never touched.
   */
  suspend_result_t suspend_process(std::uint32_t pid, std::uint64_t started);
  /// Resume the process once; one that exited or whose id was reused is left alone (`gone`).
  thaw_result_t resume_process(std::uint32_t pid, std::uint64_t started);

  /// Writes the file flushed to disk and puts it in place atomically (temporary file, FlushFileBuffers, MoveFileEx).
  bool write_file_durably(const std::filesystem::path &path, std::string_view bytes);

  /// Holds the named mutex that serialises every journal read and write between the host, its watchdog and
  /// the recovery at host start. Released when destroyed.
  class journal_lock_t {
  public:
    journal_lock_t(journal_lock_t &&other) noexcept;
    journal_lock_t &operator=(journal_lock_t &&other) noexcept;
    journal_lock_t(const journal_lock_t &) = delete;
    journal_lock_t &operator=(const journal_lock_t &) = delete;
    ~journal_lock_t();

    /// Waits up to `timeout` for the lock of the journal in `directory`.
    static std::optional<journal_lock_t> acquire(const std::filesystem::path &directory, std::chrono::milliseconds timeout = std::chrono::seconds(30));

  private:
    explicit journal_lock_t(void *handle):
        handle(handle) {}

    void *handle = nullptr;
  };

  /// Saves the journal under the lock, durably.
  bool save_journal_locked(const std::filesystem::path &directory, const journal_t &journal, std::string *error = nullptr);
  /// Removes the journal under the lock.
  bool remove_journal_locked(const std::filesystem::path &directory, std::string *error = nullptr);

  /**
   * @brief Start this host's watchdog helper for the journal in `directory`, unless it runs. It starts
   *        outside the host's job where Windows allows it, so a service stop that ends the host's job
   *        leaves it running. A suspend that cannot start it does not suspend.
   */
  bool start_watchdog(const std::filesystem::path &directory, std::string *error = nullptr);
  /// Tell the helper nothing is suspended any more and let it go: it gets 500 ms to exit, then is ended.
  void release_watchdog();

  /// What a recovery found in the journal.
  struct recovered_t {
    journal_t journal;
    recovery_t recovery;
  };

  /**
   * @brief The helper's work: wait for the host to exit or to say nothing is suspended, and in the first
   *        case resume what the journal names. Returns what it resumed, if anything.
   * @param error Set when the recovery could not run.
   */
  std::optional<recovered_t> watch_host(std::uint32_t host_pid, std::uint64_t host_started, const std::filesystem::path &directory, std::string *error = nullptr);

  /// What the recovery at host start found.
  struct start_recovery_t {
    std::optional<recovered_t> recovered;
    /// Set when the journal could not be read or the lock could not be taken; the journal was set aside (`.bad`) when unreadable.
    std::string error;
  };

  /**
   * @brief At a host's start: resume what a journal of a host that no longer runs names, and clear it. An
   *        unreadable journal is set aside (`.bad`) and reported, never guessed at.
   */
  start_recovery_t recover_at_start(const std::filesystem::path &directory);

  /// Recover the journal in `directory` when `owns` says it is this caller's; what resumed or exited leaves
  /// the journal, a process that failed to resume stays for the next try.
  std::optional<recovered_t> recover_owned(const std::filesystem::path &directory, const std::function<bool(const journal_t &)> &owns, std::string *error = nullptr);
}  // namespace quick_suspend::windows
