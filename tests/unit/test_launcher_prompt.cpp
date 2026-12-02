/**
 * @file tests/unit/test_launcher_prompt.cpp
 * @brief Test src/launcher_prompt.*.
 */
#include "../tests_common.h"
#include "src/launcher_prompt.h"

#include <chrono>
#include <string>

using namespace std::chrono_literals;
using namespace launcher_prompt;

namespace {
  constexpr auto early = 5000ms;
  constexpr auto late = 40000ms;

  window_t window(std::string process, std::string title, bool foreground = false) {
    return {std::move(process), std::move(title), foreground};
  }
}  // namespace

TEST(LauncherPromptIds, LaunchersAreKnownByTheirPrograms) {
  for (const auto &[program, id] : std::vector<std::pair<std::string, std::string>> {
         {"C:\\Program Files (x86)\\Steam\\steam.exe", "steam"},
         {"steamwebhelper.exe", "steam"},
         {"SteamService.exe", "steam"},
         {"EpicGamesLauncher.exe", "epic"},
         {"EpicWebHelper.exe", "epic"},
         {"EADesktop.exe", "ea"},
         {"EACONNECT_MICROSOFT.exe", "ea"},
         {"EAClient.exe", "ea"},
         {"Origin.exe", "ea"},
         {"upc.exe", "ubisoft"},
         {"UbisoftConnect.exe", "ubisoft"},
         {"UplayService.exe", "ubisoft"},
         {"UplayWebCore.exe", "ubisoft"},
         {"XboxPcApp.exe", "xbox"},
         {"GamingServicesUI.exe", "xbox"},
         {"Battle.net.exe", "battlenet"},
         {R"(C:\Program Files (x86)\GOG Galaxy\GalaxyClient.exe)", "gog"},
         {"RiotClientUx.exe", "riot"},
       }) {
    EXPECT_EQ(launcher_of(program), id) << program;
  }
}

TEST(LauncherPromptIds, OtherProgramsAreNotLaunchers) {
  for (const auto *program : {"game.exe", "notepad.exe", "", "steam", "steamer.exe", R"(C:\Games\steam.exe.bak)"}) {
    EXPECT_FALSE(launcher_of(program)) << program;
  }
}

TEST(LauncherPromptCommands, SplitProgram) {
  EXPECT_EQ(split_program(R"("C:\Program Files\Steam\steam.exe" -applaunch 570)"), (std::pair<std::string, std::string> {R"(C:\Program Files\Steam\steam.exe)", "-applaunch 570"}));
  EXPECT_EQ(split_program("steam.exe -bigpicture"), (std::pair<std::string, std::string> {"steam.exe", "-bigpicture"}));
  EXPECT_EQ(split_program("  game.exe  "), (std::pair<std::string, std::string> {"game.exe", ""}));
  EXPECT_EQ(split_program(""), (std::pair<std::string, std::string> {}));
}

TEST(LauncherPromptCommands, OpensALauncherItself) {
  for (const auto *command : {
         "steam://open/bigpicture",
         R"(C:\Epic\EpicGamesLauncher.exe)",
         R"(C:\Program Files (x86)\Steam\steam.exe)",
         R"(C:\Program Files (x86)\Steam\steam.exe -bigpicture)",
         R"(C:\Program Files (x86)\GOG Galaxy\GalaxyClient.exe)",
         "Battle.net.exe",
       }) {
    EXPECT_TRUE(opens_launcher_itself(command)) << command;
  }
}

TEST(LauncherPromptCommands, AGameStartIsWaitedFor) {
  for (const auto *command : {
         "steam://run/570",
         R"("C:\Program Files (x86)\Steam\steam.exe" -applaunch 570)",
         "com.epicgames.launcher://apps/Fortnite?action=launch&silent=true",
         R"("C:\Program Files (x86)\GOG Galaxy\GalaxyClient.exe" /command=runGame /gameId=1207658995)",
         R"("C:\Program Files (x86)\Battle.net\Battle.net.exe" --exec="launch WoW")",
         R"(C:\Games\game.exe)",
         "game.exe",
         "",
       }) {
    EXPECT_FALSE(opens_launcher_itself(command)) << command;
  }
}

TEST(LauncherPromptTitles, SignInUpdateAndNeither) {
  EXPECT_EQ(kind_of_title("Steam Guard - Computer Authorization Required"), kind_t::sign_in);
  EXPECT_EQ(kind_of_title("Sign in to Epic Games"), kind_t::sign_in);
  EXPECT_EQ(kind_of_title("Anmelden"), kind_t::sign_in);
  EXPECT_EQ(kind_of_title("Accedi a Steam"), kind_t::sign_in);
  EXPECT_EQ(kind_of_title("Verification code"), kind_t::sign_in);
  EXPECT_EQ(kind_of_title("Updating Steam - 42%"), kind_t::update);
  EXPECT_EQ(kind_of_title("Downloading patch"), kind_t::update);
  EXPECT_EQ(kind_of_title("Verifying files"), kind_t::update);
  EXPECT_EQ(kind_of_title("Aggiornamento in corso"), kind_t::update);
  EXPECT_FALSE(kind_of_title("Steam"));
  EXPECT_FALSE(kind_of_title(""));
}

TEST(LauncherPromptTitles, SignInBeatsUpdateInOneTitle) {
  EXPECT_EQ(kind_of_title("Sign in to continue the update"), kind_t::sign_in);
}

TEST(LauncherPromptClassify, ANamedNeedIsANoticeAtAnyTime) {
  const auto notice = classify({window("steam.exe", "Steam Guard - Computer Authorization Required")}, early);
  ASSERT_TRUE(notice);
  EXPECT_EQ(notice->launcher, "steam");
  EXPECT_EQ(notice->kind, kind_t::sign_in);
  EXPECT_EQ(notice->window_title, "Steam Guard - Computer Authorization Required");
}

TEST(LauncherPromptClassify, AFrontWindowThatSaysNeitherNeedsTheGracePeriod) {
  const std::vector<window_t> windows {window("EpicGamesLauncher.exe", "Epic Games Launcher", true)};
  EXPECT_FALSE(classify(windows, early));
  EXPECT_FALSE(classify(windows, 19s));
  const auto notice = classify(windows, 20s);
  ASSERT_TRUE(notice);
  EXPECT_EQ(notice->kind, kind_t::prompt);
  EXPECT_EQ(notice->launcher, "epic");
}

TEST(LauncherPromptClassify, ABackgroundLauncherThatSaysNeitherIsIgnored) {
  EXPECT_FALSE(classify({window("steam.exe", "Steam", false)}, late));
}

TEST(LauncherPromptClassify, UntitledWindowsAndOtherProgramsAreIgnored) {
  EXPECT_FALSE(classify({window("steam.exe", "", true), window("steam.exe", "   ", true)}, late));
  EXPECT_FALSE(classify({window("game.exe", "Sign in", true), window("notepad.exe", "Updating", true)}, late));
}

TEST(LauncherPromptClassify, SignInBeatsUpdateAcrossWindows) {
  const auto notice = classify({window("steam.exe", "Updating Steam"), window("steamwebhelper.exe", "Steam Guard")}, early);
  ASSERT_TRUE(notice);
  EXPECT_EQ(notice->kind, kind_t::sign_in);
}

TEST(LauncherPromptClassify, TitleIsClippedToCharactersOnABoundary) {
  const auto notice = classify({window("steam.exe", "Updating " + std::string(300, 'x'))}, early);
  ASSERT_TRUE(notice);
  EXPECT_EQ(notice->window_title.size(), max_title_chars);

  std::string wide = "Updating ";
  for (int i = 0; i < 300; ++i) {
    wide += "\xE8\xAA\x9E";  // U+8A9E
  }
  const auto clipped = classify({window("steam.exe", wide)}, early);
  ASSERT_TRUE(clipped);
  EXPECT_EQ(clipped->window_title.size(), 9 + (max_title_chars - 9) * 3);
}

TEST(LauncherPromptWatch, ANoticeNeedsTwoLooksInARow) {
  watch_t watch;
  const std::vector<window_t> windows {window("steam.exe", "Updating Steam - 10%")};
  EXPECT_FALSE(watch.look(windows, early, false, 1000));
  const auto notice = watch.look(windows, early, false, 1250);
  ASSERT_TRUE(notice);
  EXPECT_EQ(notice->kind, kind_t::update);
  EXPECT_EQ(notice->since_unix_ms, 1250u);
}

TEST(LauncherPromptWatch, AMissedLookRestartsTheCount) {
  watch_t watch;
  const std::vector<window_t> windows {window("steam.exe", "Updating Steam")};
  EXPECT_FALSE(watch.look(windows, early, false, 1000));
  EXPECT_FALSE(watch.look({}, early, false, 1250));
  EXPECT_FALSE(watch.look(windows, early, false, 1500));
  EXPECT_TRUE(watch.look(windows, early, false, 1750));
}

TEST(LauncherPromptWatch, ItEndsAfterTwoLooksWithoutOne) {
  watch_t watch;
  const std::vector<window_t> windows {window("steam.exe", "Updating Steam")};
  watch.look(windows, early, false, 1000);
  ASSERT_TRUE(watch.look(windows, early, false, 1250));
  EXPECT_TRUE(watch.look({}, early, false, 1500));
  EXPECT_FALSE(watch.look({}, early, false, 1750));
}

TEST(LauncherPromptWatch, TheSameNoticeOnlyUpdatesItsTitle) {
  watch_t watch;
  watch.look({window("steam.exe", "Updating Steam - 10%")}, early, false, 1000);
  ASSERT_TRUE(watch.look({window("steam.exe", "Updating Steam - 10%")}, early, false, 1250));
  const auto notice = watch.look({window("steam.exe", "Updating Steam - 55%")}, early, false, 1500);
  ASSERT_TRUE(notice);
  EXPECT_EQ(notice->window_title, "Updating Steam - 55%");
  EXPECT_EQ(notice->since_unix_ms, 1250u);
}

TEST(LauncherPromptWatch, TheGameBeingUpEndsItAtOnce) {
  watch_t watch;
  const std::vector<window_t> windows {window("steam.exe", "Updating Steam")};
  watch.look(windows, early, false, 1000);
  ASSERT_TRUE(watch.look(windows, early, false, 1250));
  EXPECT_FALSE(watch.look(windows, early, true, 1500));
}
