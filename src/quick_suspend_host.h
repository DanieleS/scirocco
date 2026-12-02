/**
 * @file src/quick_suspend_host.h
 * @brief Quick Suspend on the host: a device or the web UI pauses the running game's process tree and
 *        resumes it later. See quick_suspend.h for the wire format and the policy.
 *
 * One state belongs to the running app, not to a session: it is held here, with a revision counter the
 * control streams follow to push changes, so a client that drops and reconnects finds the game still
 * suspended, and a change made from the web UI reaches every client that asked.
 *
 * A suspend picks the processes (quick_suspend::plan_processes), writes the write-ahead journal and
 * starts the watchdog helper before the first process is suspended, and resumes what it suspended if
 * any process refuses. A resume undoes it from the journal; so do the end of the app, the next stream
 * of it and the host's shutdown (resume_for). Only Windows has it; elsewhere the option does nothing.
 */
#pragma once

// standard includes
#include <cstdint>
#include <string>
#include <string_view>

// local includes
#include "quick_suspend.h"

namespace quick_suspend_host {
  /// Who asks.
  struct requester_t {
    enum class kind_e {
      device,  ///< A paired device: the one that started the running app, or one with `server_cmd`.
      web_ui,  ///< The host's web UI administrator: the owner check does not apply.
    };

    kind_e kind = kind_e::device;
    std::string device_uuid;
    std::string name;
    bool has_server_cmd = false;
  };

  /// The game's state as a device or the web UI sees it.
  struct status_t {
    /// `request_id` is 0; the control stream sets it when it answers a request.
    quick_suspend::state_t state;
    /// The running app's title, empty when none.
    std::string app_title;
    /// For a refusal, the program that caused it (an anti-cheat's name, a process); logged, never sent.
    std::string program;
  };

  /// Whether the option is on and this host can do it (Windows).
  bool enabled();

  /// The state now. Suspended stays visible while the option is off, so the game can still be resumed.
  status_t status();

  /// Suspend the running game for `who`. A repeat while suspended answers the state; a refusal changes nothing and says why.
  status_t suspend(const requester_t &who);

  /// Resume the suspended game for `who`. With nothing suspended it answers the state.
  status_t resume(const requester_t &who);

  /// Resume the suspended game because `why` (the app ends, a stream of it starts, the host shuts down). Nothing when none is.
  void resume_for(std::string_view why);

  /// Moves on every change of the state, for the control streams to push it.
  std::uint64_t revision();

  /// Whether a game is suspended now.
  bool suspended();

  /// At the host's start: resume what a journal of a host that no longer runs names, and clear it.
  void recover_at_start();

  /// The state's wire frame for a request (`request_id` 0 for a push).
  quick_suspend::state_t wire(const status_t &status, std::uint32_t request_id);
}  // namespace quick_suspend_host
