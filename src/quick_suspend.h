/**
 * @file src/quick_suspend.h
 * @brief Quick Suspend, the platform-neutral half: the 0x554B control message, which processes of a
 *        game are paused, and the write-ahead journal that lets a crashed host's game run again.
 *
 * A client pauses the running game on the PC from the stream menu and resumes it later, also for games
 * that have no pause of their own. The host freezes the game's own process tree, refuses while any
 * anti-cheat runs on the PC, and keeps a journal on disk (and a watchdog helper beside it) so that a
 * host that dies cannot leave a game frozen for good.
 *
 * The wire format follows Rubylight's and Nightjar's (https://github.com/RamazanKara/Rubylight,
 * docs/control-messages.md, "0x554B Quick Suspend"), so a Scirocco host and a Zefiro client interoperate
 * with their Rust counterparts. Integers are little-endian. Everything here is pure: no sockets and no
 * Windows calls. The Windows half is in src/platform/windows/quick_suspend.*.
 */
#pragma once

// standard includes
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace quick_suspend {
  /// Control message id, both directions, reliable and inside the encrypted control envelope.
  inline constexpr std::uint16_t packet_type = 0x554B;
  /// The version of the frame this host reads and writes.
  inline constexpr std::uint8_t wire_version = 1;
  /// `QuickSuspendVersion` of /serverinfo, listed only while the option is on.
  inline constexpr int serverinfo_version = 1;

  inline constexpr std::size_t request_bytes = 9;
  inline constexpr std::size_t state_bytes = 20;

  /// The journal's file name in the host's profile directory.
  inline constexpr std::string_view journal_file = "quick-suspend.json";
  /// The journal's format; a host refuses to act on a newer one.
  inline constexpr int journal_version = 1;

  enum class kind_e : std::uint8_t {
    request = 1,  ///< Client to host.
    state = 2,  ///< Host to client.
  };

  enum class op_e : std::uint8_t {
    query_state = 1,
    suspend = 2,
    resume = 3,
  };

  enum class state_e : std::uint8_t {
    unavailable = 0,  ///< Off for this game, or nothing to pause: `reason` says why.
    ready = 1,  ///< Can be suspended.
    suspended = 2,
    resuming = 3,
    refused = 4,  ///< The request was refused and the game's state is unchanged: `reason` says why.
  };

  enum class reason_e : std::uint8_t {
    none = 0,
    disabled_for_app = 1,
    no_owned_process = 2,  ///< Nothing the host launched and tracks (Desktop), or only a launcher.
    anti_cheat_detected = 3,
    protected_process = 4,
    denylisted_process = 5,  ///< A system process or the host itself.
    guests_active = 6,
    coop_session = 7,  ///< Part of the wire format; this host has no co-op sessions.
    not_owner = 8,
    session_busy = 9,
    no_session = 10,
    io_or_os_error = 11,
  };

  /// A reason value the reader does not know reads as `io_or_os_error`.
  reason_e reason_from_u8(std::uint8_t value);
  /// The snake_case name of a reason, as the web UI and the native API of other hosts use it.
  const char *to_string(reason_e reason);
  const char *to_string(state_e state);

  /**
   * @brief A client's request (kind 1, 9 bytes).
   */
  struct request_t {
    op_e op = op_e::query_state;
    std::uint32_t request_id = 0;

    bool operator==(const request_t &) const = default;
  };

  /**
   * @brief Decode a client request. Bytes after offset 9 are ignored.
   * @return Nothing for a short frame, a version other than 1, a kind other than 1, an unknown op or a request_id of 0.
   */
  std::optional<request_t> decode_request(std::string_view payload);
  std::array<std::uint8_t, request_bytes> encode_request(const request_t &request);

  /**
   * @brief The host's state (kind 2, 20 bytes).
   */
  struct state_t {
    state_e state = state_e::unavailable;
    reason_e reason = reason_e::none;
    /// Processes frozen; 0 unless `state` is suspended.
    std::uint16_t suspended_count = 0;
    /// When the suspend started (Unix ms); 0 unless `state` is suspended.
    std::uint64_t suspended_since_unix_ms = 0;
    /// The id of the request this answers, 0 for a push no request caused.
    std::uint32_t request_id = 0;

    bool operator==(const state_t &) const = default;
  };

  std::array<std::uint8_t, state_bytes> encode_state(const state_t &state);
  /**
   * @brief Decode a host state, as a client reads it. Bytes after offset 20 are ignored.
   * @return Nothing for a short frame, a version other than 1, a kind other than 2 or an unknown state.
   */
  std::optional<state_t> decode_state(std::string_view payload);

  /**
   * @brief The RTSP DESCRIBE line that lists the extension ids the host offers: `a=x-rl-control:` and the
   *        ids as comma-separated 0x-prefixed hex. Every feature that offers an id goes through this, so
   *        there is one line to read.
   * @return The line without a line break, or an empty string when there are no ids.
   */
  std::string control_attribute(std::span<const std::uint16_t> ids);
  /**
   * @brief Whether a DESCRIBE body lists `id` in an `a=x-rl-control:` line at the start of a line, as a
   *        client reads it (tolerant: unknown tokens are skipped, ids are case-insensitive).
   */
  bool control_lists(std::string_view sdp, std::uint16_t id);

  // ---- Which processes are paused ----

  /// One running process, as the host lists them (`started` is the creation time in 100 ns since 1601, 0 if unknown).
  struct process_t {
    std::uint32_t pid = 0;
    std::uint32_t parent = 0;
    std::uint64_t started = 0;
    std::string name;
  };

  /// One process to suspend.
  struct target_t {
    std::uint32_t pid = 0;
    std::uint64_t started = 0;
    std::string name;

    bool operator==(const target_t &) const = default;
  };

  /// Why nothing is suspended, and the program that decided it.
  struct refusal_t {
    reason_e reason = reason_e::none;
    std::string program;
  };

  /// What a suspend would pause, and what it leaves running.
  struct plan_t {
    /// Children before their parents.
    std::vector<target_t> targets;
    /// Launchers and helpers in the tree that stay running.
    std::vector<std::string> left_running;
  };

  struct plan_result_t {
    bool ok = false;
    plan_t plan;
    refusal_t refusal;
  };

  /// The anti-cheat a process name belongs to (the name is compared without its extension, ignoring case).
  std::optional<std::string_view> anti_cheat(std::string_view name);
  /// Processes Windows needs to keep running and the host's own executables: a tree holding one is refused.
  bool is_denylisted(std::string_view name);
  /// Launchers, console hosts and helpers in a game's tree that are left running.
  bool is_left_running(std::string_view name);

  /**
   * @brief The processes to suspend for a game.
   *
   * The candidates are the game's verified processes (`owned`: pid to creation time, as the host tracks
   * them) and every process they started; nothing outside that tree. An anti-cheat anywhere on the PC
   * refuses the whole suspend, as does a system process, the host (`host_pid`) or one with pid 4 or less
   * in the tree. Launchers and console hosts in the tree stay running. The rest is ordered children first.
   *
   * @param owned The game's verified processes.
   * @param all Every process on the PC.
   * @param host_pid The host's own process id.
   */
  plan_result_t plan_processes(const std::map<std::uint32_t, std::uint64_t> &owned, std::span<const process_t> all, std::uint32_t host_pid);

  // ---- The write-ahead journal ----

  /// One process the host suspends, as it identifies it.
  struct record_t {
    std::uint32_t pid = 0;
    /// Creation time, 100 ns since 1601: the id alone may be reused.
    std::uint64_t started = 0;
    /// Its program name, for the log.
    std::string name;

    bool operator==(const record_t &) const = default;
  };

  /// The processes a host suspends, in the order it suspends them (children first).
  struct journal_t {
    int version = journal_version;
    /// The host that wrote it (id and creation time), so a watchdog acts only for its own host.
    std::uint32_t host_pid = 0;
    std::uint64_t host_started = 0;
    /// The suspended app's title, for the log.
    std::string app_title;
    /// When the suspend started (Unix ms).
    std::uint64_t since_unix_ms = 0;
    std::vector<record_t> processes;

    bool operator==(const journal_t &) const = default;
  };

  std::string serialize_journal(const journal_t &journal);

  enum class load_status_e {
    none,  ///< No file, or a blank one: nothing was suspended by it.
    ok,
    unreadable,  ///< Not a journal. Its processes cannot be identified: none is resumed by guess.
    newer,  ///< Of a newer version: refused rather than half understood.
  };

  struct load_result_t {
    load_status_e status = load_status_e::none;
    journal_t journal;
    std::string error;
  };

  /// Unknown fields from a later build are ignored; a blank text is `none`.
  load_result_t parse_journal(std::string_view text);

  std::filesystem::path journal_path(const std::filesystem::path &directory);

  /// Writes `bytes` to `path` so a crash cannot leave half of them there. Returns false on failure.
  using file_writer_t = std::function<bool(const std::filesystem::path &path, std::string_view bytes)>;
  /// Temporary file, flush, rename over the target. The Windows host passes a writer that also flushes the disk.
  bool write_file_atomically(const std::filesystem::path &path, std::string_view bytes);

  /// Writes the journal into `directory`; once it returns true, a crash cannot lose it.
  bool save_journal(const std::filesystem::path &directory, const journal_t &journal, const file_writer_t &writer = write_file_atomically);
  load_result_t load_journal(const std::filesystem::path &directory);
  /// Removes the journal; one that is already gone is fine.
  bool remove_journal(const std::filesystem::path &directory);
  /// Keeps an unreadable journal for a look by hand, out of the way of the next suspend: renamed with `.bad`.
  std::optional<std::filesystem::path> set_aside_journal(const std::filesystem::path &directory);

  // ---- Recovery ----

  struct thaw_result_t {
    enum kind_e {
      done,  ///< It ran under the recorded identity and was resumed.
      gone,  ///< It exited, or its id now belongs to another process: nothing was done.
      failed,  ///< `error` says why.
    };
    kind_e kind = done;
    std::string error;
  };

  /// Resumes one process, if it still runs under the identity (pid, creation time) the journal recorded.
  using thaw_fn = std::function<thaw_result_t(std::uint32_t pid, std::uint64_t started)>;

  /// What a recovery did, for its log line.
  struct recovery_t {
    /// The program names that were resumed.
    std::vector<std::string> resumed;
    /// How many recorded processes had already exited.
    std::size_t gone = 0;
    /// The processes that could not be resumed, with why.
    std::vector<std::pair<record_t, std::string>> failed;

    /// Whether every recorded process now runs or has exited.
    bool complete() const {
      return failed.empty();
    }
  };

  /**
   * @brief Resume every process the journal records, parents before their children (the reverse of the
   *        order they were suspended in). A process that exited or whose id was reused is left alone. A
   *        failure does not stop the rest.
   */
  recovery_t recover(const journal_t &journal, const thaw_fn &thaw);

  /// The journal left for the processes that failed to resume.
  journal_t remaining_after(const journal_t &journal, const recovery_t &recovery);

  /**
   * @brief Whether a host started with this profile must recover the journal it finds: always, unless it
   *        belongs to another host that still runs (`alive` tells whether a process runs under an
   *        identity). A host never recovers a journal it wrote itself (`me`).
   */
  bool stale(const journal_t &journal, std::pair<std::uint32_t, std::uint64_t> me, const std::function<bool(std::uint32_t, std::uint64_t)> &alive);

  /// What the watchdog helper does next.
  enum class watch_step_e {
    nothing_to_do,  ///< No journal, or one of another host: the helper exits.
    done,  ///< The host said nothing is suspended any more: the helper exits.
    wait,  ///< The host runs: the helper waits for it or for the done event.
    resume,  ///< The host is gone while the journal names processes: resume them.
  };

  watch_step_e watch_step(const std::optional<journal_t> &journal, std::uint32_t host_pid, bool host_running, bool done_signalled);
}  // namespace quick_suspend
