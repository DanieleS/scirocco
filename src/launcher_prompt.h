/**
 * @file src/launcher_prompt.h
 * @brief Which launcher (Steam, Epic, ...) shows a prompt or an update in place of the game.
 *
 * While a launched game has not shown up, the host reads the visible windows and this module
 * decides what they mean, so a client that keeps its own screen over the stream (the launch
 * curtain, see launch_curtain.h) can say "Steam wants you to sign in" instead of showing the
 * launcher. It only looks: nothing here, or in the host, clicks or types into a launcher.
 *
 * Pure: the Windows window enumeration that feeds it lives in
 * `platform/windows/launch_curtain_monitor.cpp`, so it is unit tested on every platform.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace launcher_prompt {

  /// What a launcher's window asks for. The values are the wire values of the prompt kind.
  enum class kind_t : std::uint8_t {
    update = 1,  ///< An update, a download or an installation
    sign_in = 2,  ///< A sign in, a verification code
    prompt = 3,  ///< Anything else a launcher in front wants
  };

  /// How long after the launch a launcher in front that says neither is taken as a prompt.
  inline constexpr std::chrono::seconds grace {20};
  /// Looks in a row with the same notice before it is reported, and without one before it ends.
  inline constexpr int debounce_looks = 2;
  /// A notice's title is cut to this many characters.
  inline constexpr std::size_t max_title_chars = 120;

  /// A visible top-level window.
  struct window_t {
    std::string process;  ///< The program's file name or path
    std::string title;  ///< UTF-8
    bool foreground = false;
  };

  /// A launcher that wants something.
  struct notice_t {
    std::string launcher;  ///< `steam`, `epic`, `ea`, `ubisoft`, `xbox`, `battlenet`, `gog`, `riot`
    kind_t kind = kind_t::prompt;
    std::string window_title;
    std::uint64_t since_unix_ms = 0;

    bool operator==(const notice_t &) const = default;
  };

  /**
   * @brief The launcher id of a program, by its file name and case-insensitively.
   * @return Nothing for any other program.
   */
  std::optional<std::string_view> launcher_of(std::string_view process);

  /// A command line cut into its program (without quotes) and the rest.
  std::pair<std::string, std::string> split_program(std::string_view command);

  /**
   * @brief Whether a command only opens a launcher's own window.
   * @details `steam://open/bigpicture`, `steam.exe -bigpicture`, a launcher program without
   *          `applaunch`, `rungame`, `launch` or `steam://run/`. Such a launch has no game window
   *          to wait for.
   */
  bool opens_launcher_itself(std::string_view command);

  /// What one window's title asks for, by the words in it; nothing when it names no need.
  std::optional<kind_t> kind_of_title(std::string_view title);

  /**
   * @brief What the windows of one look show, before the debounce.
   * @param since_launch Time since the launch started, for the grace period of a front window.
   */
  std::optional<notice_t> classify(const std::vector<window_t> &windows, std::chrono::milliseconds since_launch);

  /// Two looks in a row make a notice, two looks without one end it.
  class watch_t {
  public:
    /**
     * @brief One look.
     * @param game_up The game's own process or window is up: any notice ends at once.
     * @return The notice standing after this look.
     */
    std::optional<notice_t> look(const std::vector<window_t> &windows, std::chrono::milliseconds since_launch, bool game_up, std::uint64_t now_unix_ms);

  private:
    std::optional<notice_t> shown_;
    std::optional<notice_t> pending_;
    int pending_looks_ = 0;
    int missed_looks_ = 0;
  };

}  // namespace launcher_prompt
