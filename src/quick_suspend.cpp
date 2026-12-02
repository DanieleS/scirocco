/**
 * @file src/quick_suspend.cpp
 * @brief Quick Suspend, the platform-neutral half. See quick_suspend.h.
 */
// this include
#include "quick_suspend.h"

// standard includes
#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <system_error>

// lib includes
#include <nlohmann/json.hpp>

using namespace std::literals;

namespace quick_suspend {
  namespace {
    std::string lower(std::string_view text) {
      std::string out(text);
      std::ranges::transform(out, out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      });
      return out;
    }

    /// A process name without its directory-free extension (`.exe`, `.sys`, `.des`), lowercase.
    std::string stem(std::string_view name) {
      auto out = lower(name);
      for (const auto extension : {".exe"sv, ".sys"sv, ".des"sv}) {
        if (out.size() > extension.size() && out.ends_with(extension)) {
          out.resize(out.size() - extension.size());
          break;
        }
      }
      return out;
    }

    bool listed(std::span<const std::string_view> list, std::string_view name) {
      const auto lowered = lower(name);
      return std::ranges::find(list, lowered) != list.end();
    }

    void put_u16(std::uint8_t *out, std::uint16_t value) {
      out[0] = static_cast<std::uint8_t>(value);
      out[1] = static_cast<std::uint8_t>(value >> 8);
    }

    void put_u32(std::uint8_t *out, std::uint32_t value) {
      for (int i = 0; i < 4; ++i) {
        out[i] = static_cast<std::uint8_t>(value >> (8 * i));
      }
    }

    void put_u64(std::uint8_t *out, std::uint64_t value) {
      for (int i = 0; i < 8; ++i) {
        out[i] = static_cast<std::uint8_t>(value >> (8 * i));
      }
    }

    std::uint32_t get_u32(const std::uint8_t *in) {
      std::uint32_t value = 0;
      for (int i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(in[i]) << (8 * i);
      }
      return value;
    }

    std::uint64_t get_u64(const std::uint8_t *in) {
      std::uint64_t value = 0;
      for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(in[i]) << (8 * i);
      }
      return value;
    }

    const std::uint8_t *bytes_of(std::string_view payload) {
      return reinterpret_cast<const std::uint8_t *>(payload.data());
    }

    /// The system processes Windows needs, and the executables of this host. Lowercase.
    constexpr std::array denylist {
      "csrss.exe"sv,
      "smss.exe"sv,
      "wininit.exe"sv,
      "winlogon.exe"sv,
      "services.exe"sv,
      "lsass.exe"sv,
      "svchost.exe"sv,
      "dwm.exe"sv,
      "explorer.exe"sv,
      "fontdrvhost.exe"sv,
      "sihost.exe"sv,
      "taskhostw.exe"sv,
      "runtimebroker.exe"sv,
      "audiodg.exe"sv,
      "sunshine.exe"sv,
      "sunshinesvc.exe"sv,
      "apollo.exe"sv,
      "apollosvc.exe"sv,
      "sunshine_wgc_capture.exe"sv,
      "sunshine_display_helper.exe"sv,
      "sunshine_end_stream_hotkey.exe"sv,
      "vibepollo_dualsense_haptics.exe"sv,
      "scirocco_quick_suspend_watchdog.exe"sv,
    };

    /// Launchers, console hosts and helpers that stay running: suspending a console host would freeze its
    /// window, a crash reporter or a store helper belongs to no game, and a launcher's own browser and
    /// helper processes hang its window without them. Lowercase.
    constexpr std::array left_running_list {
      "conhost.exe"sv,
      "openconsole.exe"sv,
      "werfault.exe"sv,
      "steam.exe"sv,
      "steamwebhelper.exe"sv,
      "steamservice.exe"sv,
      "steamerrorreporter.exe"sv,
      "steamerrorreporter64.exe"sv,
      "gameoverlayui.exe"sv,
      "gameoverlayui64.exe"sv,
      "epicgameslauncher.exe"sv,
      "epicwebhelper.exe"sv,
      "socialclubhelper.exe"sv,
      "unrealcefsubprocess.exe"sv,
      "qtwebengineprocess.exe"sv,
      "galaxyclient.exe"sv,
      "galaxyclient helper.exe"sv,
      "battle.net.exe"sv,
      "battle.net helper.exe"sv,
      "uplaywebcore.exe"sv,
      "upc.exe"sv,
      "ubisoftconnect.exe"sv,
      "eadesktop.exe"sv,
      "playnite.desktopapp.exe"sv,
      "playnite.fullscreenapp.exe"sv,
      "playnite-launcher.exe"sv,
    };

    constexpr std::array<std::string_view, 3> riot_names {"vgc"sv, "vgtray"sv, "vgk"sv};
    constexpr std::array<std::string_view, 3> battleye_names {"bedaisy"sv, "beservice"sv, "beclient"sv};
    constexpr std::array<std::string_view, 3> hoyo_names {"hoyokprotect"sv, "mhyprot2"sv, "mhyprot3"sv};
    constexpr std::array<std::string_view, 3> punkbuster_names {"pnkbstra"sv, "pnkbstrb"sv, "pnkbstrk"sv};

    template<std::size_t N>
    bool one_of(const std::array<std::string_view, N> &names, std::string_view value) {
      return std::ranges::find(names, value) != names.end();
    }
  }  // namespace

  reason_e reason_from_u8(const std::uint8_t value) {
    if (value <= static_cast<std::uint8_t>(reason_e::io_or_os_error)) {
      return static_cast<reason_e>(value);
    }
    return reason_e::io_or_os_error;
  }

  const char *to_string(const reason_e reason) {
    switch (reason) {
      case reason_e::none:
        return "none";
      case reason_e::disabled_for_app:
        return "disabled_for_app";
      case reason_e::no_owned_process:
        return "no_owned_process";
      case reason_e::anti_cheat_detected:
        return "anti_cheat_detected";
      case reason_e::protected_process:
        return "protected_process";
      case reason_e::denylisted_process:
        return "denylisted_process";
      case reason_e::guests_active:
        return "guests_active";
      case reason_e::coop_session:
        return "coop_session";
      case reason_e::not_owner:
        return "not_owner";
      case reason_e::session_busy:
        return "session_busy";
      case reason_e::no_session:
        return "no_session";
      case reason_e::io_or_os_error:
        return "io_or_os_error";
    }
    return "io_or_os_error";
  }

  const char *to_string(const state_e state) {
    switch (state) {
      case state_e::unavailable:
        return "unavailable";
      case state_e::ready:
        return "ready";
      case state_e::suspended:
        return "suspended";
      case state_e::resuming:
        return "resuming";
      case state_e::refused:
        return "refused";
    }
    return "unavailable";
  }

  std::optional<request_t> decode_request(const std::string_view payload) {
    if (payload.size() < request_bytes) {
      return std::nullopt;
    }
    const auto *in = bytes_of(payload);
    if (in[0] != wire_version || in[1] != static_cast<std::uint8_t>(kind_e::request)) {
      return std::nullopt;
    }
    // Bytes 2-3 are flags: reserved, ignored on receive.
    const auto request_id = get_u32(in + 4);
    if (request_id == 0) {
      return std::nullopt;
    }
    if (in[8] < static_cast<std::uint8_t>(op_e::query_state) || in[8] > static_cast<std::uint8_t>(op_e::resume)) {
      return std::nullopt;
    }
    return request_t {static_cast<op_e>(in[8]), request_id};
  }

  std::array<std::uint8_t, request_bytes> encode_request(const request_t &request) {
    std::array<std::uint8_t, request_bytes> out {};
    out[0] = wire_version;
    out[1] = static_cast<std::uint8_t>(kind_e::request);
    put_u32(out.data() + 4, request.request_id);
    out[8] = static_cast<std::uint8_t>(request.op);
    return out;
  }

  std::array<std::uint8_t, state_bytes> encode_state(const state_t &state) {
    std::array<std::uint8_t, state_bytes> out {};
    out[0] = wire_version;
    out[1] = static_cast<std::uint8_t>(kind_e::state);
    put_u32(out.data() + 4, state.request_id);
    out[8] = static_cast<std::uint8_t>(state.state);
    out[9] = static_cast<std::uint8_t>(state.reason);
    put_u16(out.data() + 10, state.suspended_count);
    put_u64(out.data() + 12, state.suspended_since_unix_ms);
    return out;
  }

  std::optional<state_t> decode_state(const std::string_view payload) {
    if (payload.size() < state_bytes) {
      return std::nullopt;
    }
    const auto *in = bytes_of(payload);
    if (in[0] != wire_version || in[1] != static_cast<std::uint8_t>(kind_e::state)) {
      return std::nullopt;
    }
    if (in[8] > static_cast<std::uint8_t>(state_e::refused)) {
      return std::nullopt;
    }
    state_t state;
    state.request_id = get_u32(in + 4);
    state.state = static_cast<state_e>(in[8]);
    state.reason = reason_from_u8(in[9]);
    state.suspended_count = static_cast<std::uint16_t>(in[10] | (in[11] << 8));
    state.suspended_since_unix_ms = get_u64(in + 12);
    return state;
  }

  std::string control_attribute(const std::span<const std::uint16_t> ids) {
    if (ids.empty()) {
      return {};
    }
    constexpr auto digits = "0123456789ABCDEF";
    std::string line = "a=x-rl-control:";
    bool first = true;
    for (const auto id : ids) {
      if (!first) {
        line += ',';
      }
      first = false;
      line += "0x";
      for (int shift = 12; shift >= 0; shift -= 4) {
        line += digits[(id >> shift) & 0xF];
      }
    }
    return line;
  }

  bool control_lists(const std::string_view sdp, const std::uint16_t id) {
    constexpr auto prefix = "a=x-rl-control:"sv;
    std::size_t line_start = 0;
    while (line_start < sdp.size()) {
      auto line_end = sdp.find('\n', line_start);
      if (line_end == std::string_view::npos) {
        line_end = sdp.size();
      }
      auto line = sdp.substr(line_start, line_end - line_start);
      line_start = line_end + 1;

      if (!line.starts_with(prefix)) {
        continue;
      }
      line.remove_prefix(prefix.size());

      std::size_t token_start = 0;
      while (token_start <= line.size()) {
        auto token_end = line.find(',', token_start);
        if (token_end == std::string_view::npos) {
          token_end = line.size();
        }
        auto token = line.substr(token_start, token_end - token_start);
        token_start = token_end + 1;

        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front()))) {
          token.remove_prefix(1);
        }
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back()))) {
          token.remove_suffix(1);
        }
        if (token.size() < 3 || token[0] != '0' || (token[1] != 'x' && token[1] != 'X')) {
          continue;
        }
        token.remove_prefix(2);

        std::uint64_t value = 0;
        bool valid = true;
        for (const char c : token) {
          int digit;
          if (c >= '0' && c <= '9') {
            digit = c - '0';
          } else if (c >= 'a' && c <= 'f') {
            digit = c - 'a' + 10;
          } else if (c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
          } else {
            valid = false;
            break;
          }
          value = value * 16 + static_cast<std::uint64_t>(digit);
          if (value > 0xFFFF) {
            // Overflowing hex is ignored.
            valid = false;
            break;
          }
        }
        if (valid && value == id) {
          return true;
        }
      }
    }
    return false;
  }

  std::optional<std::string_view> anti_cheat(const std::string_view name) {
    const auto s = stem(name);
    if (one_of(riot_names, s)) {
      return "Riot Vanguard"sv;
    }
    if (one_of(battleye_names, s)) {
      return "BattlEye"sv;
    }
    if (s.starts_with("easyanticheat")) {
      return "Easy Anti-Cheat"sv;
    }
    if (s.starts_with("gamemon") || s.starts_with("gameguard")) {
      return "nProtect GameGuard"sv;
    }
    if (s == "atvi-brynhildr") {
      return "Ricochet"sv;
    }
    if (one_of(hoyo_names, s)) {
      return "HoYoKProtect"sv;
    }
    if (s.starts_with("eaanticheat")) {
      return "EA Javelin"sv;
    }
    if (s.starts_with("faceit")) {
      return "FACEIT"sv;
    }
    if (one_of(punkbuster_names, s)) {
      return "PunkBuster"sv;
    }
    if (s.starts_with("xigncode")) {
      return "XIGNCODE3"sv;
    }
    return std::nullopt;
  }

  bool is_denylisted(const std::string_view name) {
    return listed(denylist, name);
  }

  bool is_left_running(const std::string_view name) {
    return listed(left_running_list, name);
  }

  plan_result_t plan_processes(const std::map<std::uint32_t, std::uint64_t> &owned, const std::span<const process_t> all, const std::uint32_t host_pid) {
    const auto refuse = [](const reason_e reason, std::string program = {}) {
      plan_result_t result;
      result.refusal = {reason, std::move(program)};
      return result;
    };

    // The tree, each process with its depth below its root.
    std::vector<std::pair<std::size_t, const process_t *>> tree;
    std::set<std::uint32_t> in_tree;
    for (const auto &[pid, started] : owned) {
      const auto root = std::ranges::find_if(all, [&](const process_t &p) {
        return p.pid == pid && p.started == started;
      });
      if (root == all.end() || !in_tree.insert(root->pid).second) {
        continue;
      }
      auto at = tree.size();
      tree.emplace_back(0, &*root);
      while (at < tree.size()) {
        const auto [depth, parent] = tree[at];
        ++at;
        for (const auto &child : all) {
          // A child older than its "parent" is another process under a reused id.
          if (child.parent == parent->pid && child.pid != parent->pid && child.started != 0 && child.started >= parent->started && in_tree.insert(child.pid).second) {
            tree.emplace_back(depth + 1, &child);
          }
        }
      }
    }
    if (tree.empty()) {
      return refuse(reason_e::no_owned_process);
    }

    for (const auto &entry : tree) {
      const auto &process = *entry.second;
      if (const auto name = anti_cheat(process.name)) {
        return refuse(reason_e::anti_cheat_detected, std::string {*name});
      }
      if (process.pid <= 4 || process.pid == host_pid || is_denylisted(process.name)) {
        return refuse(reason_e::denylisted_process, process.name);
      }
    }

    // An anti-cheat anywhere on the PC, whenever it started: a service runs in another session and descends
    // from no game, and a launcher or the PC's start may have started it long before the game it watches.
    for (const auto &process : all) {
      if (const auto name = anti_cheat(process.name)) {
        return refuse(reason_e::anti_cheat_detected, std::string {*name});
      }
    }

    std::vector<std::pair<std::size_t, const process_t *>> targets;
    plan_result_t result;
    for (const auto &entry : tree) {
      if (is_left_running(entry.second->name)) {
        result.plan.left_running.push_back(entry.second->name);
      } else {
        targets.push_back(entry);
      }
    }
    if (targets.empty()) {
      return refuse(reason_e::no_owned_process, result.plan.left_running.empty() ? std::string {} : result.plan.left_running.front());
    }

    // Deepest first; a stable sort keeps siblings in the order found.
    std::ranges::stable_sort(targets, [](const auto &a, const auto &b) {
      return a.first > b.first;
    });
    for (const auto &entry : targets) {
      result.plan.targets.push_back({entry.second->pid, entry.second->started, entry.second->name});
    }
    result.ok = true;
    return result;
  }

  std::string serialize_journal(const journal_t &journal) {
    nlohmann::json processes = nlohmann::json::array();
    for (const auto &record : journal.processes) {
      processes.push_back({{"pid", record.pid}, {"started", record.started}, {"name", record.name}});
    }
    nlohmann::json out = {
      {"version", journal.version},
      {"host_pid", journal.host_pid},
      {"host_started", journal.host_started},
      {"app_title", journal.app_title},
      {"since_unix_ms", journal.since_unix_ms},
      {"processes", std::move(processes)},
    };
    return out.dump(2);
  }

  load_result_t parse_journal(const std::string_view text) {
    load_result_t result;
    if (std::ranges::all_of(text, [](unsigned char c) {
          return std::isspace(c) != 0;
        })) {
      // A blank file: written by nothing that suspended a process.
      return result;
    }

    const auto unreadable = [&](std::string error) {
      result.status = load_status_e::unreadable;
      result.error = std::move(error);
      return result;
    };

    try {
      const auto json = nlohmann::json::parse(text);
      if (!json.is_object() || !json.contains("version") || !json["version"].is_number_integer()) {
        return unreadable("not a Quick Suspend journal"s);
      }
      const int version = json["version"].get<int>();
      if (version > journal_version) {
        result.status = load_status_e::newer;
        result.error = "the Quick Suspend journal is of a newer version ("s + std::to_string(version) + ")";
        return result;
      }

      journal_t journal;
      journal.version = version;
      journal.host_pid = json.at("host_pid").get<std::uint32_t>();
      journal.host_started = json.at("host_started").get<std::uint64_t>();
      journal.app_title = json.value("app_title", std::string {});
      journal.since_unix_ms = json.value("since_unix_ms", std::uint64_t {0});
      for (const auto &item : json.at("processes")) {
        record_t record;
        record.pid = item.at("pid").get<std::uint32_t>();
        record.started = item.at("started").get<std::uint64_t>();
        record.name = item.value("name", std::string {});
        journal.processes.push_back(std::move(record));
      }
      result.status = load_status_e::ok;
      result.journal = std::move(journal);
    } catch (const std::exception &e) {
      return unreadable("invalid Quick Suspend journal: "s + e.what());
    }
    return result;
  }

  std::filesystem::path journal_path(const std::filesystem::path &directory) {
    return directory / std::string {journal_file};
  }

  bool write_file_atomically(const std::filesystem::path &path, const std::string_view bytes) {
    auto temporary = path;
    temporary += ".tmp";
    {
      std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
      if (!out) {
        return false;
      }
      out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      out.flush();
      if (!out) {
        return false;
      }
    }
    std::error_code ec;
    std::filesystem::rename(temporary, path, ec);
    if (ec) {
      std::filesystem::remove(temporary, ec);
      return false;
    }
    return true;
  }

  bool save_journal(const std::filesystem::path &directory, const journal_t &journal, const file_writer_t &writer) {
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    return writer(journal_path(directory), serialize_journal(journal));
  }

  load_result_t load_journal(const std::filesystem::path &directory) {
    const auto path = journal_path(directory);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
      return {};
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      load_result_t result;
      result.status = load_status_e::unreadable;
      result.error = "cannot read "s + path.string();
      return result;
    }
    const std::string text {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    return parse_journal(text);
  }

  bool remove_journal(const std::filesystem::path &directory) {
    std::error_code ec;
    std::filesystem::remove(journal_path(directory), ec);
    return !ec;
  }

  std::optional<std::filesystem::path> set_aside_journal(const std::filesystem::path &directory) {
    auto aside = journal_path(directory);
    aside += ".bad";
    std::error_code ec;
    std::filesystem::rename(journal_path(directory), aside, ec);
    if (ec) {
      return std::nullopt;
    }
    return aside;
  }

  recovery_t recover(const journal_t &journal, const thaw_fn &thaw) {
    recovery_t recovery;
    for (auto record = journal.processes.rbegin(); record != journal.processes.rend(); ++record) {
      const auto result = thaw(record->pid, record->started);
      switch (result.kind) {
        case thaw_result_t::done:
          recovery.resumed.push_back(record->name);
          break;
        case thaw_result_t::gone:
          ++recovery.gone;
          break;
        case thaw_result_t::failed:
          recovery.failed.emplace_back(*record, result.error);
          break;
      }
    }
    return recovery;
  }

  journal_t remaining_after(const journal_t &journal, const recovery_t &recovery) {
    auto left = journal;
    left.processes.clear();
    // Keep the order the processes were suspended in.
    for (const auto &record : journal.processes) {
      const bool failed = std::ranges::any_of(recovery.failed, [&](const auto &entry) {
        return entry.first == record;
      });
      if (failed) {
        left.processes.push_back(record);
      }
    }
    return left;
  }

  bool stale(const journal_t &journal, const std::pair<std::uint32_t, std::uint64_t> me, const std::function<bool(std::uint32_t, std::uint64_t)> &alive) {
    const std::pair<std::uint32_t, std::uint64_t> owner {journal.host_pid, journal.host_started};
    return owner != me && !(owner.second != 0 && alive(owner.first, owner.second));
  }

  watch_step_e watch_step(const std::optional<journal_t> &journal, const std::uint32_t host_pid, const bool host_running, const bool done_signalled) {
    if (!journal) {
      return watch_step_e::nothing_to_do;
    }
    if (journal->host_pid != host_pid) {
      return watch_step_e::nothing_to_do;
    }
    if (done_signalled) {
      return watch_step_e::done;
    }
    return host_running ? watch_step_e::wait : watch_step_e::resume;
  }
}  // namespace quick_suspend
