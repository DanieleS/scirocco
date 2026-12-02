/**
 * @file src/launcher_prompt.cpp
 * @brief Which launcher shows a prompt or an update, see launcher_prompt.h.
 */
#include "launcher_prompt.h"

// standard includes
#include <algorithm>
#include <array>
#include <cctype>

namespace launcher_prompt {
  namespace {
    std::string lower(std::string_view text) {
      std::string out(text);
      std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      });
      return out;
    }

    std::string_view trim(std::string_view text) {
      constexpr std::string_view blanks = " \t\r\n";
      const auto first = text.find_first_not_of(blanks);
      if (first == std::string_view::npos) {
        return {};
      }
      return text.substr(first, text.find_last_not_of(blanks) - first + 1);
    }

    bool contains_any(const std::string &text, const auto &words) {
      return std::any_of(std::begin(words), std::end(words), [&](std::string_view word) {
        return text.find(word) != std::string::npos;
      });
    }

    /// The file name of a path with either separator.
    std::string_view file_name(std::string_view path) {
      const auto slash = path.find_last_of("\\/");
      return slash == std::string_view::npos ? path : path.substr(slash + 1);
    }

    /// Whether a command names a game to start, wherever it is written. `rungame` also covers
    /// GOG Galaxy's `/command=runGame`.
    bool starts_a_game(const std::string &lowered) {
      constexpr std::array words {std::string_view {"applaunch"}, std::string_view {"rungame"}, std::string_view {"launch"}, std::string_view {"steam://run/"}};
      return contains_any(lowered, words);
    }

    // Words that name a need, in English and a few languages a handheld user plays in.
    // Matched on the lowercased ASCII of the title.
    constexpr std::array sign_in_words {
      std::string_view {"sign in"},
      std::string_view {"sign-in"},
      std::string_view {"signin"},
      std::string_view {"log in"},
      std::string_view {"login"},
      std::string_view {"steam guard"},
      std::string_view {"verification"},
      std::string_view {"verify your"},
      std::string_view {"authenticat"},
      std::string_view {"two-factor"},
      std::string_view {"anmelden"},
      std::string_view {"einloggen"},
      std::string_view {"accedi"},
      std::string_view {"connexion"},
      std::string_view {"iniciar sesi"},
    };
    constexpr std::array update_words {
      std::string_view {"updat"},
      std::string_view {"download"},
      std::string_view {"installing"},
      std::string_view {"patch"},
      std::string_view {"verifying"},
      std::string_view {"aggiorn"},
      std::string_view {"scaric"},
      std::string_view {"aktualisier"},
      std::string_view {"herunterlad"},
      std::string_view {"actualiz"},
    };

    /// `text` cut to `max` characters, on a UTF-8 character boundary.
    std::string clip_chars(std::string_view text, std::size_t max) {
      std::size_t chars = 0;
      std::size_t end = 0;
      while (end < text.size()) {
        if ((static_cast<unsigned char>(text[end]) & 0xC0) != 0x80) {
          if (chars == max) {
            break;
          }
          ++chars;
        }
        ++end;
      }
      return std::string {text.substr(0, end)};
    }

    bool same_notice(const notice_t &a, const notice_t &b) {
      return a.launcher == b.launcher && a.kind == b.kind;
    }
  }  // namespace

  std::optional<std::string_view> launcher_of(std::string_view process) {
    const auto name = lower(file_name(trim(process)));
    struct entry_t {
      std::string_view program;
      std::string_view id;
    };
    static constexpr std::array table {
      entry_t {"steam.exe", "steam"},
      entry_t {"steamwebhelper.exe", "steam"},
      entry_t {"steamservice.exe", "steam"},
      entry_t {"epicgameslauncher.exe", "epic"},
      entry_t {"epicwebhelper.exe", "epic"},
      entry_t {"eadesktop.exe", "ea"},
      entry_t {"eaconnect_microsoft.exe", "ea"},
      entry_t {"eaclient.exe", "ea"},
      entry_t {"origin.exe", "ea"},
      entry_t {"upc.exe", "ubisoft"},
      entry_t {"ubisoftconnect.exe", "ubisoft"},
      entry_t {"uplayservice.exe", "ubisoft"},
      entry_t {"uplaywebcore.exe", "ubisoft"},
      entry_t {"xboxpcapp.exe", "xbox"},
      entry_t {"gamingservicesui.exe", "xbox"},
      entry_t {"battle.net.exe", "battlenet"},
      entry_t {"galaxyclient.exe", "gog"},
      entry_t {"riotclientux.exe", "riot"},
    };
    for (const auto &item : table) {
      if (name == item.program) {
        return item.id;
      }
    }
    return std::nullopt;
  }

  std::pair<std::string, std::string> split_program(std::string_view command) {
    command = trim(command);
    if (command.empty()) {
      return {};
    }
    if (command.front() == '"') {
      const auto close = command.find('"', 1);
      if (close == std::string_view::npos) {
        return {std::string {command.substr(1)}, {}};
      }
      return {std::string {command.substr(1, close - 1)}, std::string {trim(command.substr(close + 1))}};
    }
    const auto space = command.find_first_of(" \t");
    if (space == std::string_view::npos) {
      return {std::string {command}, {}};
    }
    return {std::string {command.substr(0, space)}, std::string {trim(command.substr(space + 1))}};
  }

  bool opens_launcher_itself(std::string_view command) {
    auto [program, rest] = split_program(command);
    if (program.empty()) {
      return false;
    }
    // An unquoted path may hold spaces ("C:\Program Files (x86)\Steam\steam.exe -bigpicture"):
    // the program then ends at the first ".exe".
    const auto trimmed = trim(command);
    if (trimmed.front() != '"' && !launcher_of(program)) {
      const auto lowered_command = lower(trimmed);
      const auto exe = lowered_command.find(".exe");
      if (exe != std::string::npos && exe + 4 > program.size()) {
        program = std::string {trimmed.substr(0, exe + 4)};
        rest = std::string {trim(trimmed.substr(exe + 4))};
      }
    }
    const auto target = lower(program);
    const auto arguments = lower(rest);

    if (target.find("://") != std::string::npos) {
      // A launcher's own address opens its window; one that names a game starts it.
      constexpr std::array schemes {
        std::string_view {"steam://"},
        std::string_view {"com.epicgames.launcher://"},
        std::string_view {"uplay://"},
        std::string_view {"origin2://"},
        std::string_view {"battlenet://"},
      };
      const bool launcher_address = std::any_of(schemes.begin(), schemes.end(), [&](std::string_view scheme) {
        return target.rfind(scheme, 0) == 0;
      });
      return launcher_address && !starts_a_game(target);
    }

    return launcher_of(program) && !starts_a_game(arguments);
  }

  std::optional<kind_t> kind_of_title(std::string_view title) {
    const auto text = lower(title);
    // A title that asks to sign in wins over one that updates.
    if (contains_any(text, sign_in_words)) {
      return kind_t::sign_in;
    }
    if (contains_any(text, update_words)) {
      return kind_t::update;
    }
    return std::nullopt;
  }

  std::optional<notice_t> classify(const std::vector<window_t> &windows, std::chrono::milliseconds since_launch) {
    std::optional<notice_t> best;
    for (const auto &window : windows) {
      const auto launcher = launcher_of(window.process);
      const auto title = trim(window.title);
      // Untitled windows and other programs say nothing.
      if (!launcher || title.empty()) {
        continue;
      }
      auto kind = kind_of_title(title);
      if (!kind && window.foreground && since_launch >= grace) {
        kind = kind_t::prompt;
      }
      if (!kind) {
        continue;
      }
      // Sign in is the most urgent, then an update, then any other prompt.
      const auto rank = [](kind_t k) {
        return k == kind_t::sign_in ? 2 : (k == kind_t::update ? 1 : 0);
      };
      if (best && rank(best->kind) >= rank(*kind)) {
        continue;
      }
      best = notice_t {std::string {*launcher}, *kind, clip_chars(title, max_title_chars), 0};
    }
    return best;
  }

  std::optional<notice_t> watch_t::look(const std::vector<window_t> &windows, std::chrono::milliseconds since_launch, bool game_up, std::uint64_t now_unix_ms) {
    if (game_up) {
      shown_.reset();
      pending_.reset();
      pending_looks_ = missed_looks_ = 0;
      return std::nullopt;
    }

    auto seen = classify(windows, since_launch);
    if (!seen) {
      pending_.reset();
      pending_looks_ = 0;
      if (shown_ && ++missed_looks_ >= debounce_looks) {
        shown_.reset();
        missed_looks_ = 0;
      }
      return shown_;
    }

    missed_looks_ = 0;
    if (shown_ && same_notice(*shown_, *seen)) {
      // The same notice goes on: only its title moves (percentages).
      shown_->window_title = seen->window_title;
      pending_.reset();
      pending_looks_ = 0;
      return shown_;
    }
    if (pending_ && same_notice(*pending_, *seen)) {
      ++pending_looks_;
    } else {
      pending_looks_ = 1;
    }
    pending_ = seen;
    if (pending_looks_ >= debounce_looks) {
      seen->since_unix_ms = now_unix_ms;
      shown_ = seen;
      pending_.reset();
      pending_looks_ = 0;
    }
    return shown_;
  }

}  // namespace launcher_prompt
