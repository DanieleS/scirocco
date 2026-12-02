/**
 * @file src/platform/windows/launch_curtain_monitor.cpp
 * @brief Looks at the PC while a launched game starts, for the launch curtain (launch_curtain.h).
 *
 * One thread per followed launch, off the stream and encode threads. Every look reads the
 * game's windows, the window in front, the visible windows of launchers and whether Windows shows
 * its secure desktop, and hands them to the state machine. It only reads: it never brings a window
 * forward, clicks or types, and never holds a lock across window enumeration. Bringing a minimised
 * game forward is the job of the app focus helpers that already run for the launch.
 */
// platform includes
#include <winsock2.h>
#include <windows.h>

// standard includes
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// local includes
#include "src/launch_curtain.h"
#include "src/logging.h"
#include "tools/playnite_launcher/focus_utils.h"

using namespace std::literals;

namespace launch_curtain {
  namespace {

    std::wstring widen(const std::string &text) {
      if (text.empty()) {
        return {};
      }
      const auto size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
      std::wstring out(size > 0 ? size : 0, L'\0');
      if (size > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
      }
      return out;
    }

    std::string narrow(const std::wstring &text) {
      if (text.empty()) {
        return {};
      }
      const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
      std::string out(size > 0 ? size : 0, '\0');
      if (size > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
      }
      return out;
    }

    /// The program of a window, as a UTF-8 path; empty when it can't be read.
    std::string process_of(HWND window) {
      DWORD pid = 0;
      GetWindowThreadProcessId(window, &pid);
      std::wstring path;
      if (!pid || !playnite_launcher::focus::get_process_image_path(pid, path)) {
        return {};
      }
      return narrow(path);
    }

    bool is_store_client(HWND window) {
      return window && launcher_prompt::launcher_of(process_of(window));
    }

    /// Whether Windows shows its secure desktop (a UAC prompt, the lock screen) instead of the
    /// user's desktop. Not told when the input desktop can't be opened.
    bool secure_desktop_shown() {
      HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
      if (!input) {
        return false;
      }
      WCHAR name[128] = {};
      DWORD needed = 0;
      const bool named = GetUserObjectInformationW(input, UOI_NAME, name, sizeof(name), &needed) != FALSE;
      CloseDesktop(input);
      return named && _wcsicmp(name, L"Default") != 0;
    }

    struct enumeration_t {
      std::vector<launcher_prompt::window_t> windows;
      HWND foreground = nullptr;
    };

    BOOL CALLBACK collect_window(HWND window, LPARAM param) {
      auto &found = *reinterpret_cast<enumeration_t *>(param);
      if (!IsWindowVisible(window)) {
        return TRUE;
      }
      WCHAR title[256] = {};
      const auto length = GetWindowTextW(window, title, static_cast<int>(std::size(title)));
      if (length <= 0) {
        return TRUE;
      }
      auto process = process_of(window);
      // Only a launcher's windows matter to the prompt watch.
      if (!launcher_prompt::launcher_of(process)) {
        return TRUE;
      }
      found.windows.push_back({std::move(process), narrow(std::wstring {title, static_cast<std::size_t>(length)}), window == found.foreground});
      return TRUE;
    }

    std::vector<launcher_prompt::window_t> launcher_windows() {
      enumeration_t found;
      found.foreground = GetForegroundWindow();
      EnumWindows(collect_window, reinterpret_cast<LPARAM>(&found));
      return std::move(found.windows);
    }

    /// Where the game's window is, from the windows found under its install directory.
    game_window_t where_is(const std::vector<HWND> &windows) {
      if (windows.empty()) {
        return game_window_t::missing;
      }
      if (playnite_launcher::focus::find_foreground_game_window(windows)) {
        return game_window_t::front;
      }
      for (auto window : windows) {
        if (IsIconic(window)) {
          return game_window_t::minimized;
        }
      }
      return is_store_client(GetForegroundWindow()) ? game_window_t::behind_client : game_window_t::behind_other;
    }

    std::uint64_t now_unix_ms() {
      return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    }

    /// The thread of the launch being followed; a new launch ends the previous one's.
    class tracker_t {
    public:
      ~tracker_t() {
        stop();
      }

      void start(target_t target) {
        std::lock_guard lock {mutex_};
        stop_locked();
        stop_requested_ = false;
        thread_ = std::thread {[this, target = std::move(target)]() mutable {
          follow(std::move(target));
        }};
      }

      void stop() {
        std::lock_guard lock {mutex_};
        stop_locked();
      }

    private:
      void stop_locked() {
        stop_requested_ = true;
        if (thread_.joinable()) {
          thread_.join();
        }
      }

      void follow(target_t target) {
        const auto started = std::chrono::steady_clock::now();
        const auto install_dir = widen(target.install_dir);
        launcher_prompt::watch_t watch;
        BOOST_LOG(info) << "Launch curtain begins for launch "sv << target.launch_id;

        while (!stop_requested_) {
          std::this_thread::sleep_for(look_every);
          if (stop_requested_) {
            break;
          }

          look_t look;
          look.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
          look.now_unix_ms = now_unix_ms();
          look.app_running = target.app_running ? target.app_running() : true;
          if (look.app_running) {
            const auto windows = playnite_launcher::focus::discover_game_windows(install_dir);
            look.window = where_is(windows);
            look.game_up = !windows.empty() || !playnite_launcher::focus::find_pids_under_install_dir_sorted(install_dir, false).empty();
            look.secure_desktop = secure_desktop_shown();
            look.launcher = watch.look(launcher_windows(), look.elapsed, look.game_up, look.now_unix_ms);
          }

          const auto before = hub().state_for(target.launch_id);
          const bool up = hub().apply(target.launch_id, look);
          if (const auto after = hub().state_for(target.launch_id); after && (!before || before->second.phase != after->second.phase)) {
            BOOST_LOG(info) << "Launch curtain: phase "sv << static_cast<int>(after->second.phase) << " after "sv << after->second.elapsed_ms << " ms"sv;
          }
          if (!up) {
            break;
          }
        }
      }

      std::mutex mutex_;
      std::thread thread_;
      std::atomic_bool stop_requested_ {false};
    };

    tracker_t &tracker() {
      static tracker_t instance;
      return instance;
    }
  }  // namespace

  bool start_tracker(target_t target) {
    hub().begin(target.launch_id);
    tracker().start(std::move(target));
    return true;
  }

}  // namespace launch_curtain
