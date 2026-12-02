/**
 * @file src/launch_curtain.h
 * @brief Where the start of a game on the PC is, for a client that keeps its own screen over
 *        the stream until the game's window is in front (control message `0x5548`).
 *
 * While a game that a client launched with `rlLaunchCurtain=1` starts, the host looks at the PC
 * every `look_every` and tells the client where the start is: starting, waiting for the game's
 * window, focusing it, a launcher prompt or Windows' secure desktop, and ready once the game's
 * window was in front for two looks. The curtain always comes down: the app ending fails it, and
 * `timeout` after the launch it lifts with a reason. An unchanged state repeats every
 * `heartbeat`. The host only reads the PC; it never clicks or types.
 *
 * This is a negotiated extension: `launch_curtain` must be on, `/serverinfo` lists
 * `LaunchCurtainVersion`, the launch carries `rlLaunchCurtain=1` and DESCRIBE lists
 * `a=x-rl-control:0x5548`. Every other client sees exactly the traffic it saw before.
 *
 * Apart from `start_tracker()`, nothing here touches the operating system, so it is unit tested
 * on every platform. The tracker lives in `platform/windows/launch_curtain_monitor.cpp`.
 * The wire format is the one of the Rubylight and Nightjar pair, see docs/configuration.md.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "launcher_prompt.h"

namespace launch_curtain {

  /// Control stream message type, host to client.
  inline constexpr std::uint16_t packet_type = 0x5548;
  /// The `a=x-rl-control:` line DESCRIBE offers the message with.
  inline constexpr std::string_view sdp_attribute = "a=x-rl-control:0x5548";
  /// `/serverinfo` element value and `/launch` query parameter.
  inline constexpr int serverinfo_version = 1;
  inline constexpr std::string_view launch_parameter = "rlLaunchCurtain";

  inline constexpr std::uint8_t wire_version = 1;
  inline constexpr std::size_t header_size = 17;
  inline constexpr std::size_t max_launcher_bytes = 32;
  inline constexpr std::size_t max_title_bytes = 256;
  inline constexpr std::size_t max_reason_bytes = 256;
  inline constexpr std::size_t max_frame_size = header_size + max_launcher_bytes + max_title_bytes + max_reason_bytes;

  /// How long after the launch the curtain lifts, whatever the PC shows.
  inline constexpr std::chrono::seconds timeout {45};
  /// How often the host looks at the PC while a curtain is up.
  inline constexpr std::chrono::milliseconds look_every {250};
  /// How often an unchanged state is repeated, so a client that hears nothing for long knows the
  /// host stopped following the launch.
  inline constexpr std::chrono::seconds heartbeat {2};
  /// Looks in a row with the game's window in front before the curtain lifts.
  inline constexpr int ready_looks = 2;

  inline constexpr std::string_view windows_launcher = "windows";
  inline constexpr std::string_view reason_timed_out = "The game is still starting.";
  inline constexpr std::string_view reason_app_ended = "The game closed before its window opened.";

  enum class phase_t : std::uint8_t {
    preparing = 0,
    starting_app = 1,
    waiting_window = 2,
    focusing_window = 3,
    attention_needed = 4,
    ready = 5,
    dismissed = 6,
    timed_out = 7,
    failed = 8,
  };

  /// Phases 5 to 8 lift the curtain for good.
  constexpr bool lifts(phase_t phase) {
    return static_cast<std::uint8_t>(phase) >= static_cast<std::uint8_t>(phase_t::ready);
  }

  enum class prompt_kind_t : std::uint8_t {
    none = 0,
    update = 1,
    sign_in = 2,
    prompt = 3,
    uac = 4,
  };

  namespace flags {
    inline constexpr std::uint8_t no_game_window = 0x01;  ///< Nothing to wait for
    inline constexpr std::uint8_t game_window_seen = 0x02;
    inline constexpr std::uint8_t secure_desktop = 0x04;  ///< Windows shows its secure desktop
    inline constexpr std::uint8_t dismissible = 0x08;  ///< The player may lift the curtain from the client
  }  // namespace flags

  /// What a frame says.
  struct state_t {
    std::uint8_t version = wire_version;
    phase_t phase = phase_t::preparing;
    std::uint8_t flags = 0;
    prompt_kind_t prompt = prompt_kind_t::none;
    std::uint32_t sequence = 0;
    std::uint32_t elapsed_ms = 0;
    std::string launcher;
    std::string title;
    std::string reason;

    bool has(std::uint8_t flag) const {
      return (flags & flag) != 0;
    }

    bool operator==(const state_t &) const = default;
  };

  /// `text` cut to at most `max` bytes, on a UTF-8 character boundary.
  std::string_view clip(std::string_view text, std::size_t max);

  /**
   * @brief The frame's payload, little endian: 17 bytes and the three texts.
   * @details Texts are clipped to their bounds first. Nothing when a text is not valid UTF-8.
   */
  std::optional<std::vector<std::uint8_t>> encode(const state_t &state);

  /**
   * @brief Read a payload.
   * @details Drops (returns nothing) on version 0, a payload shorter than the header or than the
   *          three lengths say, a length over its bound and invalid UTF-8. A larger version is
   *          read as far as this layout goes and trailing bytes are ignored. An unknown phase
   *          reads as ready, an unknown prompt kind as another prompt.
   */
  std::optional<state_t> decode(const std::uint8_t *data, std::size_t size);

  /// Where the game's window is, from one look at the desktop.
  enum class game_window_t {
    missing,  ///< No window of the game is on the desktop
    front,  ///< The game's window is in front
    minimized,
    behind_client,  ///< A store client's window is in front of the game's
    behind_other,  ///< Another program's window is in front
  };

  /// One look at the PC.
  struct look_t {
    std::chrono::milliseconds elapsed {0};  ///< Since the launch started
    bool app_running = false;
    bool game_up = false;  ///< The game's own process or window has shown up
    game_window_t window = game_window_t::missing;
    std::optional<launcher_prompt::notice_t> launcher;
    bool secure_desktop = false;
    std::uint64_t now_unix_ms = 0;
  };

  /// One launch's curtain.
  class curtain_t {
  public:
    curtain_t();

    const state_t &state() const {
      return state_;
    }

    /// Whether the curtain is still up.
    bool active() const {
      return !lifts(state_.phase);
    }

    /**
     * @brief One look at the PC.
     * @return Whether the state changed or is due again (a new sequence); a lifted curtain never
     *         changes.
     */
    bool look(const look_t &look);

  private:
    bool commit(state_t next, std::chrono::milliseconds elapsed);

    state_t state_;
    std::chrono::milliseconds sent_at_ {0};
    int front_looks_ = 0;
  };

  /// A launcher notice's kind on the wire.
  prompt_kind_t prompt_kind(launcher_prompt::kind_t kind);

  /**
   * @brief The curtain of the one launch that has one, shared between the tracker thread that
   *        looks at the PC and the control threads that send the state.
   * @details The tracker only posts here; a control thread reads `revision()` and sends when it
   *          changed. A launch is one app at a time: a new launch replaces the previous curtain.
   */
  class hub_t {
  public:
    /// `launch_id`'s curtain begins, replacing any other.
    void begin(std::uint32_t launch_id);

    /// Hands `look` to `launch_id`'s curtain. Returns false when it no longer follows that launch
    /// or is lifted: the tracker then ends.
    bool apply(std::uint32_t launch_id, const look_t &look);

    /// Grows with every change.
    std::uint64_t revision() const;

    /// The state of `launch_id`'s curtain with the revision it was read at; nothing when no
    /// curtain follows that launch (a newer launch replaced it).
    std::optional<std::pair<std::uint64_t, state_t>> state_for(std::uint32_t launch_id) const;

  private:
    mutable std::mutex mutex_;
    std::optional<std::uint32_t> launch_id_;
    curtain_t curtain_;
    std::uint64_t revision_ = 0;
  };

  hub_t &hub();

  /// What the tracker needs to find the game's window.
  struct target_t {
    std::uint32_t launch_id = 0;
    std::string install_dir;  ///< UTF-8
    std::function<bool()> app_running;
  };

  /**
   * @brief Follow a launch: begin its curtain and look at the PC every `look_every` on a thread of
   *        its own until the curtain lifts.
   * @return False where the build can't follow windows (not Windows); nothing began then.
   */
  bool start_tracker(target_t target);

  /// Whether this build can follow windows.
  bool supported();

  /// Whether the option is on and the build can follow windows: `/serverinfo` lists the version.
  bool offered(bool option);

  /// A launch that asks, for an app with `install_dir` started by `command`, is followed only when
  /// there is a game window to wait for: a directory is known and the command isn't a launcher's
  /// own window.
  bool has_game_window_to_wait_for(std::string_view install_dir, std::string_view command);

}  // namespace launch_curtain
