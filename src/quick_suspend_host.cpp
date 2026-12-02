/**
 * @file src/quick_suspend_host.cpp
 * @brief Quick Suspend on the host. See quick_suspend_host.h.
 */
// this include
#include "quick_suspend_host.h"

// standard includes
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

// local includes
#include "config.h"
#include "logging.h"
#ifdef _WIN32
  #include "nvhttp.h"
  #include "platform/common.h"
  #include "platform/windows/quick_suspend.h"
  #include "process.h"
  #include "stream.h"
#endif

using namespace std::literals;

namespace quick_suspend_host {
  using quick_suspend::reason_e;
  using quick_suspend::state_e;

  namespace {
    /// The suspended game: what was suspended, since when, and who did it.
    struct held_t {
      quick_suspend::journal_t journal;
      std::size_t count = 0;
      std::string by;
    };

    /// Guards `held`; never held across a call that can block.
    std::mutex state_mutex;
    std::optional<held_t> held;
    std::atomic<std::uint64_t> revision_counter {0};
    std::atomic_bool resuming_flag {false};
    /// One suspend or resume at a time (they list processes and write to disk).
    std::mutex op_mutex;

    status_t make_status(const state_e state, const reason_e reason, std::string title, std::string program = {}) {
      status_t status;
      status.state.state = state;
      status.state.reason = reason;
      status.app_title = std::move(title);
      status.program = std::move(program);
      return status;
    }

    status_t refused(const reason_e reason, std::string title, std::string program = {}) {
      return make_status(state_e::refused, reason, std::move(title), std::move(program));
    }

#ifdef _WIN32
    std::optional<held_t> held_snapshot() {
      std::lock_guard lock {state_mutex};
      return held;
    }

    void changed() {
      revision_counter.fetch_add(1, std::memory_order_acq_rel);
    }

    status_t suspended_status(const held_t &suspended, const bool resuming) {
      auto status = make_status(resuming ? state_e::resuming : state_e::suspended, reason_e::none, suspended.journal.app_title);
      status.state.suspended_count = static_cast<std::uint16_t>(std::min<std::size_t>(suspended.count, 0xFFFF));
      status.state.suspended_since_unix_ms = suspended.journal.since_unix_ms;
      return status;
    }

    std::uint64_t now_ms() {
      return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    }

    std::filesystem::path journal_directory() {
      return platf::appdata();
    }

    /// The running app, as far as Quick Suspend cares.
    struct game_t {
      bool active = false;
      /// It has processes the host launched and tracks (not Desktop, not input-only).
      bool trackable = false;
      std::string title;
    };

    game_t running_game() {
      const auto app = proc::proc.running_app_state();
      game_t game;
      game.active = app.has_active_app;
      game.title = app.name;
      game.trackable = app.has_active_app && app.trackable && proc::proc.current_app_id() != proc::input_only_app_id;
      return game;
    }

    bool iequals(std::string_view a, std::string_view b) {
      return std::ranges::equal(a, b, [](unsigned char x, unsigned char y) {
        return std::tolower(x) == std::tolower(y);
      });
    }

    /// Whether `who` may suspend or resume the app's game: the web UI's administrator, a device with
    /// `server_cmd`, or the device that started the running app.
    bool permitted(const requester_t &who, std::string &name) {
      if (who.kind == requester_t::kind_e::web_ui) {
        name = "the web UI";
        return true;
      }
      name = who.name;
      if (who.has_server_cmd) {
        return true;
      }
      const auto owner = proc::proc.active_session_guard().client_uuid;
      return !owner.empty() && iequals(owner, who.device_uuid);
    }

    /// Clear the journal and let the watchdog go: nothing is suspended.
    void forget() {
      std::string error;
      if (quick_suspend::windows::remove_journal_locked(journal_directory(), &error)) {
        quick_suspend::windows::release_watchdog();
      } else {
        BOOST_LOG(warning) << "Quick Suspend: "sv << error << "; the next start clears it"sv;
      }
    }

    /// Resume what a failed suspend did suspend, parents first.
    void undo(const std::vector<quick_suspend::record_t> &done) {
      for (auto record = done.rbegin(); record != done.rend(); ++record) {
        const auto result = quick_suspend::windows::resume_process(record->pid, record->started);
        if (result.kind == quick_suspend::thaw_result_t::failed) {
          BOOST_LOG(error) << "Quick Suspend: "sv << record->name << " (pid "sv << record->pid << ") could not be resumed ("sv << result.error << "); the watchdog and the next start try again"sv;
        }
      }
    }

    /// Pick, journal and suspend the game's processes. What was suspended is resumed again when a later process refuses.
    status_t freeze(const std::string &by, const game_t &game) {
      namespace win = quick_suspend::windows;

      if (!game.active) {
        return refused(reason_e::no_session, game.title);
      }
      if (!game.trackable) {
        return refused(reason_e::no_owned_process, game.title);
      }

      const auto all = win::list_processes();
      std::map<std::uint32_t, std::uint64_t> owned;
      for (const auto pid : proc::proc.running_app_pids()) {
        const auto process = std::ranges::find_if(all, [&](const quick_suspend::process_t &p) {
          return p.pid == pid && p.started != 0;
        });
        if (process != all.end()) {
          owned.emplace(pid, process->started);
        }
      }

      const auto host = win::self_identity();
      const auto plan = quick_suspend::plan_processes(owned, all, host.first);
      if (!plan.ok) {
        return refused(plan.refusal.reason, game.title, plan.refusal.program);
      }

      quick_suspend::journal_t journal;
      journal.host_pid = host.first;
      journal.host_started = host.second;
      journal.app_title = game.title;
      journal.since_unix_ms = now_ms();
      for (const auto &target : plan.plan.targets) {
        journal.processes.push_back({target.pid, target.started, target.name});
      }

      // Write-ahead: on disk, and the watchdog running, before the first process is suspended.
      std::string error;
      if (!win::save_journal_locked(journal_directory(), journal, &error)) {
        BOOST_LOG(warning) << "Quick Suspend failed: "sv << error;
        return refused(reason_e::io_or_os_error, game.title);
      }
      if (!win::start_watchdog(journal_directory(), &error)) {
        BOOST_LOG(warning) << "Quick Suspend failed: "sv << error;
        forget();
        return refused(reason_e::io_or_os_error, game.title);
      }

      std::vector<quick_suspend::record_t> done;
      for (const auto &record : journal.processes) {
        const auto result = win::suspend_process(record.pid, record.started);
        if (result.status == win::suspend_status_e::ok) {
          done.push_back(record);
        } else if (result.status != win::suspend_status_e::gone) {
          // It exited since the list is no refusal; anything else is, and the rest is resumed.
          BOOST_LOG(warning) << "Quick Suspend: "sv << record.name << " (pid "sv << record.pid << ") refused ("sv
                             << (result.status == win::suspend_status_e::protected_process ? "protected"s : result.error) << "); resuming the rest"sv;
          undo(done);
          forget();
          return refused(result.status == win::suspend_status_e::protected_process ? reason_e::protected_process : reason_e::io_or_os_error, game.title, record.name);
        }
      }
      if (done.empty()) {
        forget();
        return refused(reason_e::no_owned_process, game.title);
      }

      BOOST_LOG(info) << "Quick Suspend: "sv << game.title << " is suspended ("sv << done.size() << " process(es), by "sv << by << ", left running: "sv
                      << (plan.plan.left_running.empty() ? "nothing"s : std::to_string(plan.plan.left_running.size()) + " launcher/helper process(es)"s) << ')';

      held_t suspended;
      suspended.journal = std::move(journal);
      suspended.count = done.size();
      suspended.by = by;
      {
        std::lock_guard lock {state_mutex};
        held = suspended;
      }
      changed();
      return suspended_status(suspended, false);
    }

    /// Resume the held game from its journal. The caller holds op_mutex.
    void thaw_locked(const std::string_view why) {
      const auto current = held_snapshot();
      if (!current) {
        return;
      }

      resuming_flag.store(true, std::memory_order_release);
      const auto recovery = quick_suspend::recover(current->journal, [](std::uint32_t pid, std::uint64_t started) {
        return quick_suspend::windows::resume_process(pid, started);
      });
      if (recovery.complete()) {
        forget();
        BOOST_LOG(info) << "Quick Suspend: "sv << current->journal.app_title << " runs again ("sv << recovery.resumed.size() << " process(es) resumed, "sv << why << ')';
      } else {
        // What failed stays in the journal for the watchdog and the next start.
        for (const auto &[record, failure] : recovery.failed) {
          BOOST_LOG(error) << "Quick Suspend: "sv << record.name << " (pid "sv << record.pid << ") could not be resumed ("sv << failure << ", "sv << why << ')';
        }
        std::string save_error;
        if (!quick_suspend::windows::save_journal_locked(journal_directory(), quick_suspend::remaining_after(current->journal, recovery), &save_error)) {
          BOOST_LOG(error) << "Quick Suspend: "sv << save_error;
        }
      }
      {
        std::lock_guard lock {state_mutex};
        held.reset();
      }
      resuming_flag.store(false, std::memory_order_release);
      changed();
    }

    /// A suspended game whose processes all ended (closed from the task manager, or the PC's session ended) is suspended no more.
    void clear_if_ended() {
      std::unique_lock op {op_mutex, std::try_to_lock};
      if (!op) {
        return;
      }
      const auto current = held_snapshot();
      if (!current) {
        return;
      }
      const bool any_alive = std::ranges::any_of(current->journal.processes, [](const quick_suspend::record_t &record) {
        return quick_suspend::windows::alive(record.pid, record.started);
      });
      if (any_alive) {
        return;
      }
      {
        std::lock_guard lock {state_mutex};
        held.reset();
      }
      forget();
      changed();
      BOOST_LOG(info) << "Quick Suspend: the suspended game ended"sv;
    }
#endif
  }  // namespace

  bool enabled() {
#ifdef _WIN32
    return config::stream.quick_suspend;
#else
    return false;
#endif
  }

  std::uint64_t revision() {
    return revision_counter.load(std::memory_order_acquire);
  }

  bool suspended() {
    std::lock_guard lock {state_mutex};
    return held.has_value();
  }

  quick_suspend::state_t wire(const status_t &status, const std::uint32_t request_id) {
    auto state = status.state;
    state.request_id = request_id;
    return state;
  }

  status_t status() {
#ifdef _WIN32
    if (held_snapshot()) {
      clear_if_ended();
    }
    if (const auto current = held_snapshot()) {
      return suspended_status(*current, resuming_flag.load(std::memory_order_acquire));
    }

    const auto game = running_game();
    if (!enabled()) {
      return make_status(state_e::unavailable, reason_e::disabled_for_app, game.title);
    }
    if (!game.active) {
      return make_status(state_e::unavailable, reason_e::no_session, {});
    }
    if (!game.trackable) {
      return make_status(state_e::unavailable, reason_e::no_owned_process, game.title);
    }
    return make_status(state_e::ready, reason_e::none, game.title);
#else
    return make_status(state_e::unavailable, reason_e::disabled_for_app, {});
#endif
  }

  status_t suspend(const requester_t &who) {
#ifdef _WIN32
    const auto game = running_game();
    status_t result;
    const auto refuse = [&](const reason_e reason, std::string program = {}) {
      BOOST_LOG(info) << "Quick Suspend refused: "sv << quick_suspend::to_string(reason) << (program.empty() ? ""s : " ("s + program + ")"s);
      return refused(reason, game.title, std::move(program));
    };

    if (!enabled()) {
      return refuse(reason_e::disabled_for_app);
    }
    std::string by;
    if (!permitted(who, by)) {
      return refuse(reason_e::not_owner);
    }
    // A launch or a session end must not run beside it. They hold the lifecycle mutex, so try it rather than wait.
    std::unique_lock lifecycle {nvhttp::stream_lifecycle_mutex(), std::try_to_lock};
    if (!lifecycle.owns_lock()) {
      return refuse(reason_e::session_busy);
    }
    if (stream::has_guest_sessions()) {
      return refuse(reason_e::guests_active);
    }

    std::lock_guard op {op_mutex};
    if (const auto current = held_snapshot()) {
      return suspended_status(*current, false);
    }
    result = freeze(by, game);
    if (result.state.state == state_e::refused) {
      BOOST_LOG(info) << "Quick Suspend refused: "sv << quick_suspend::to_string(result.state.reason) << (result.program.empty() ? ""s : " ("s + result.program + ")"s);
    }
    return result;
#else
    (void) who;
    return refused(reason_e::disabled_for_app, {});
#endif
  }

  status_t resume(const requester_t &who) {
#ifdef _WIN32
    std::string by;
    if (suspended() && !permitted(who, by)) {
      BOOST_LOG(info) << "Quick Suspend refused: "sv << quick_suspend::to_string(reason_e::not_owner);
      return refused(reason_e::not_owner, running_game().title);
    }
    {
      std::lock_guard op {op_mutex};
      thaw_locked("resumed"sv);
    }
    return status();
#else
    (void) who;
    return status();
#endif
  }

  void resume_for(const std::string_view why) {
#ifdef _WIN32
    if (!suspended()) {
      return;
    }
    std::lock_guard op {op_mutex};
    thaw_locked(why);
#else
    (void) why;
#endif
  }

  void recover_at_start() {
#ifdef _WIN32
    const auto result = quick_suspend::windows::recover_at_start(journal_directory());
    if (!result.error.empty()) {
      BOOST_LOG(warning) << "Quick Suspend: "sv << result.error;
    }
    if (!result.recovered) {
      return;
    }
    const auto &recovered = *result.recovered;
    BOOST_LOG(info) << "Quick Suspend: resumed "sv << recovered.recovery.resumed.size() << " process(es) of "sv << recovered.journal.app_title
                    << " that a host left suspended ("sv << recovered.recovery.gone << " had already exited)"sv;
    for (const auto &[record, failure] : recovered.recovery.failed) {
      BOOST_LOG(error) << "Quick Suspend: "sv << record.name << " (pid "sv << record.pid << ") could not be resumed ("sv << failure << "); the next start tries again"sv;
    }
#endif
  }
}  // namespace quick_suspend_host
