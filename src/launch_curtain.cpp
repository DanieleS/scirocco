/**
 * @file src/launch_curtain.cpp
 * @brief The launch curtain's state machine, frame codec and shared state, see launch_curtain.h.
 */
#include "launch_curtain.h"

// standard includes
#include <algorithm>
#include <cstring>

namespace launch_curtain {
  namespace {
    bool is_continuation(std::uint8_t byte) {
      return (byte & 0xC0) == 0x80;
    }

    /// Whether `text` is well-formed UTF-8: shortest forms, no surrogates, up to U+10FFFF.
    bool valid_utf8(const std::uint8_t *data, std::size_t size) {
      std::size_t i = 0;
      while (i < size) {
        const auto b0 = data[i];
        std::size_t length;
        std::uint32_t code;
        std::uint32_t minimum;
        if (b0 < 0x80) {
          ++i;
          continue;
        } else if ((b0 & 0xE0) == 0xC0) {
          length = 2;
          code = b0 & 0x1F;
          minimum = 0x80;
        } else if ((b0 & 0xF0) == 0xE0) {
          length = 3;
          code = b0 & 0x0F;
          minimum = 0x800;
        } else if ((b0 & 0xF8) == 0xF0) {
          length = 4;
          code = b0 & 0x07;
          minimum = 0x10000;
        } else {
          return false;
        }
        if (i + length > size) {
          return false;
        }
        for (std::size_t k = 1; k < length; ++k) {
          if (!is_continuation(data[i + k])) {
            return false;
          }
          code = (code << 6) | (data[i + k] & 0x3F);
        }
        if (code < minimum || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) {
          return false;
        }
        i += length;
      }
      return true;
    }

    bool valid_utf8(std::string_view text) {
      return valid_utf8(reinterpret_cast<const std::uint8_t *>(text.data()), text.size());
    }

    void put_u16(std::vector<std::uint8_t> &out, std::uint16_t value) {
      out.push_back(static_cast<std::uint8_t>(value));
      out.push_back(static_cast<std::uint8_t>(value >> 8));
    }

    void put_u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
      for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>(value >> shift));
      }
    }

    std::uint32_t get_u32(const std::uint8_t *p) {
      return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 | static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
    }

    std::uint16_t get_u16(const std::uint8_t *p) {
      return static_cast<std::uint16_t>(p[0] | p[1] << 8);
    }
  }  // namespace

  std::string_view clip(std::string_view text, std::size_t max) {
    if (text.size() <= max) {
      return text;
    }
    auto end = max;
    while (end > 0 && is_continuation(static_cast<std::uint8_t>(text[end]))) {
      --end;
    }
    return text.substr(0, end);
  }

  std::optional<std::vector<std::uint8_t>> encode(const state_t &state) {
    const auto launcher = clip(state.launcher, max_launcher_bytes);
    const auto title = clip(state.title, max_title_bytes);
    const auto reason = clip(state.reason, max_reason_bytes);
    if (!valid_utf8(launcher) || !valid_utf8(title) || !valid_utf8(reason)) {
      return std::nullopt;
    }

    std::vector<std::uint8_t> out;
    out.reserve(header_size + launcher.size() + title.size() + reason.size());
    out.push_back(wire_version);
    out.push_back(static_cast<std::uint8_t>(state.phase));
    out.push_back(state.flags);
    out.push_back(static_cast<std::uint8_t>(state.prompt));
    put_u32(out, state.sequence);
    put_u32(out, state.elapsed_ms);
    out.push_back(static_cast<std::uint8_t>(launcher.size()));
    put_u16(out, static_cast<std::uint16_t>(title.size()));
    put_u16(out, static_cast<std::uint16_t>(reason.size()));
    for (const auto text : {launcher, title, reason}) {
      out.insert(out.end(), text.begin(), text.end());
    }
    return out;
  }

  std::optional<state_t> decode(const std::uint8_t *data, std::size_t size) {
    if (size < header_size || data[0] == 0) {
      return std::nullopt;
    }
    const std::size_t launcher_len = data[12];
    const std::size_t title_len = get_u16(data + 13);
    const std::size_t reason_len = get_u16(data + 15);
    if (launcher_len > max_launcher_bytes || title_len > max_title_bytes || reason_len > max_reason_bytes) {
      return std::nullopt;
    }
    if (size < header_size + launcher_len + title_len + reason_len) {
      return std::nullopt;
    }

    const auto *texts = data + header_size;
    if (!valid_utf8(texts, launcher_len) || !valid_utf8(texts + launcher_len, title_len) || !valid_utf8(texts + launcher_len + title_len, reason_len)) {
      return std::nullopt;
    }

    state_t state;
    state.version = data[0];
    // An unknown phase never keeps a player behind the curtain.
    state.phase = data[1] > static_cast<std::uint8_t>(phase_t::failed) ? phase_t::ready : static_cast<phase_t>(data[1]);
    state.flags = data[2];
    state.prompt = data[3] > static_cast<std::uint8_t>(prompt_kind_t::uac) ? prompt_kind_t::prompt : static_cast<prompt_kind_t>(data[3]);
    state.sequence = get_u32(data + 4);
    state.elapsed_ms = get_u32(data + 8);
    state.launcher.assign(reinterpret_cast<const char *>(texts), launcher_len);
    state.title.assign(reinterpret_cast<const char *>(texts) + launcher_len, title_len);
    state.reason.assign(reinterpret_cast<const char *>(texts) + launcher_len + title_len, reason_len);
    return state;
  }

  prompt_kind_t prompt_kind(launcher_prompt::kind_t kind) {
    switch (kind) {
      case launcher_prompt::kind_t::update:
        return prompt_kind_t::update;
      case launcher_prompt::kind_t::sign_in:
        return prompt_kind_t::sign_in;
      case launcher_prompt::kind_t::prompt:
        break;
    }
    return prompt_kind_t::prompt;
  }

  curtain_t::curtain_t() {
    state_.phase = phase_t::starting_app;
    state_.flags = flags::dismissible;
    state_.sequence = 1;
  }

  bool curtain_t::look(const look_t &look) {
    if (!active()) {
      return false;
    }

    state_t next;
    next.flags = state_.flags & (flags::game_window_seen | flags::dismissible);
    if (look.window != game_window_t::missing) {
      next.flags |= flags::game_window_seen;
    }
    front_looks_ = look.window == game_window_t::front && !look.secure_desktop ? std::min(front_looks_ + 1, 255) : 0;

    if (!look.app_running) {
      next.phase = phase_t::failed;
      next.reason = reason_app_ended;
    } else if (look.elapsed >= timeout) {
      next.phase = phase_t::timed_out;
      next.reason = reason_timed_out;
    } else if (look.secure_desktop) {
      next.phase = phase_t::attention_needed;
      next.prompt = prompt_kind_t::uac;
      next.flags |= flags::secure_desktop;
      next.launcher = windows_launcher;
    } else if (front_looks_ >= ready_looks) {
      next.phase = phase_t::ready;
    } else if (look.window == game_window_t::front) {
      // In front, not yet for long enough: one look more.
      next.phase = state_.phase == phase_t::focusing_window ? phase_t::focusing_window : phase_t::waiting_window;
    } else if (look.launcher) {
      next.phase = phase_t::attention_needed;
      next.prompt = prompt_kind(look.launcher->kind);
      next.launcher = clip(look.launcher->launcher, max_launcher_bytes);
      next.title = clip(look.launcher->window_title, max_title_bytes);
    } else if (look.window == game_window_t::minimized || look.window == game_window_t::behind_client) {
      next.phase = phase_t::focusing_window;
    } else if (look.game_up || look.window != game_window_t::missing) {
      next.phase = phase_t::waiting_window;
    } else {
      next.phase = phase_t::starting_app;
    }
    if (lifts(next.phase)) {
      next.flags &= static_cast<std::uint8_t>(~flags::dismissible);
    }
    return commit(std::move(next), look.elapsed);
  }

  bool curtain_t::commit(state_t next, std::chrono::milliseconds elapsed) {
    next.reason = clip(next.reason, max_reason_bytes);
    next.sequence = state_.sequence;
    next.elapsed_ms = state_.elapsed_ms;
    const bool changed = !(next == state_);
    if (!changed && elapsed - sent_at_ < heartbeat) {
      return false;
    }
    next.sequence = state_.sequence + 1 == 0 ? 1 : state_.sequence + 1;
    next.elapsed_ms = static_cast<std::uint32_t>(std::min<std::int64_t>(elapsed.count(), UINT32_MAX));
    state_ = std::move(next);
    sent_at_ = elapsed;
    return true;
  }

  void hub_t::begin(std::uint32_t launch_id) {
    std::lock_guard lock {mutex_};
    launch_id_ = launch_id;
    curtain_ = curtain_t {};
    ++revision_;
  }

  bool hub_t::apply(std::uint32_t launch_id, const look_t &look) {
    std::lock_guard lock {mutex_};
    if (!launch_id_ || *launch_id_ != launch_id) {
      return false;
    }
    if (curtain_.look(look)) {
      ++revision_;
    }
    return curtain_.active();
  }

  std::uint64_t hub_t::revision() const {
    std::lock_guard lock {mutex_};
    return revision_;
  }

  std::optional<std::pair<std::uint64_t, state_t>> hub_t::state_for(std::uint32_t launch_id) const {
    std::lock_guard lock {mutex_};
    if (!launch_id_ || *launch_id_ != launch_id) {
      return std::nullopt;
    }
    return std::pair {revision_, curtain_.state()};
  }

  hub_t &hub() {
    static hub_t instance;
    return instance;
  }

  // Following windows is Windows only (platform/windows/launch_curtain_monitor.cpp).
  bool supported() {
#ifdef _WIN32
    return true;
#else
    return false;
#endif
  }

#ifndef _WIN32
  bool start_tracker(target_t) {
    return false;
  }
#endif

  bool offered(bool option) {
    return option && supported();
  }

  bool has_game_window_to_wait_for(std::string_view install_dir, std::string_view command) {
    return !install_dir.empty() && !launcher_prompt::opens_launcher_itself(command);
  }

}  // namespace launch_curtain
