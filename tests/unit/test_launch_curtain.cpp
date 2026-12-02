/**
 * @file tests/unit/test_launch_curtain.cpp
 * @brief Test src/launch_curtain.*.
 */
#include "../tests_common.h"
#include "src/launch_curtain.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

using namespace std::chrono_literals;
using namespace launch_curtain;

namespace {
  state_t steam_guard_state() {
    state_t state;
    state.phase = phase_t::attention_needed;
    state.flags = 0x0A;
    state.prompt = prompt_kind_t::sign_in;
    state.sequence = 7;
    state.elapsed_ms = 8420;
    state.launcher = "steam";
    state.title = "Steam Guard - Computer Authorization Required";
    return state;
  }

  std::optional<state_t> round_trip(const state_t &state) {
    const auto frame = encode(state);
    if (!frame) {
      return std::nullopt;
    }
    return decode(frame->data(), frame->size());
  }

  look_t at(double seconds) {
    look_t look;
    look.elapsed = std::chrono::milliseconds(static_cast<long long>(seconds * 1000));
    look.app_running = true;
    look.now_unix_ms = 1000 + static_cast<std::uint64_t>(seconds * 1000);
    return look;
  }

  launcher_prompt::notice_t notice(launcher_prompt::kind_t kind) {
    return {"steam", kind, "Steam Guard - Computer Authorization Required", 777};
  }
}  // namespace

TEST(LaunchCurtainWire, TheTestVectorEncodesToTheDocumentedBytes) {
  const auto frame = encode(steam_guard_state());
  ASSERT_TRUE(frame);
  // version, phase, flags, prompt | sequence | elapsed | launcher_len | title_len | reason_len
  const auto title_len = static_cast<std::uint8_t>(steam_guard_state().title.size());
  const std::vector<std::uint8_t> head {
    0x01,
    0x04,
    0x0A,
    0x02,
    0x07,
    0x00,
    0x00,
    0x00,
    0xE4,
    0x20,
    0x00,
    0x00,
    0x05,
    title_len,
    0x00,
    0x00,
    0x00,
  };
  ASSERT_GE(frame->size(), head.size());
  EXPECT_EQ(std::vector<std::uint8_t>(frame->begin(), frame->begin() + head.size()), head);
  const std::string texts(frame->begin() + head.size(), frame->end());
  EXPECT_EQ(texts, "steamSteam Guard - Computer Authorization Required");
}

TEST(LaunchCurtainWire, EveryPhaseAndPromptKindRoundTrips) {
  for (int phase = 0; phase <= 8; ++phase) {
    for (int prompt = 0; prompt <= 4; ++prompt) {
      auto state = steam_guard_state();
      state.phase = static_cast<phase_t>(phase);
      state.prompt = static_cast<prompt_kind_t>(prompt);
      state.reason = "why";
      EXPECT_EQ(round_trip(state), state) << phase << '/' << prompt;
    }
  }
}

TEST(LaunchCurtainWire, UnknownPhaseReadsAsReadyAndUnknownPromptAsPrompt) {
  auto frame = *encode(steam_guard_state());
  frame[1] = 0x63;
  frame[3] = 0x63;
  const auto state = decode(frame.data(), frame.size());
  ASSERT_TRUE(state);
  EXPECT_EQ(state->phase, phase_t::ready);
  EXPECT_TRUE(lifts(state->phase));
  EXPECT_EQ(state->prompt, prompt_kind_t::prompt);
}

TEST(LaunchCurtainWire, OnlyPhasesFiveToEightLift) {
  for (int phase = 0; phase <= 4; ++phase) {
    EXPECT_FALSE(lifts(static_cast<phase_t>(phase))) << phase;
  }
  for (int phase = 5; phase <= 8; ++phase) {
    EXPECT_TRUE(lifts(static_cast<phase_t>(phase))) << phase;
  }
}

TEST(LaunchCurtainWire, VersionZeroIsRefusedAndALargerOneReadAsFarAsItGoes) {
  auto frame = *encode(steam_guard_state());
  frame[0] = 0;
  EXPECT_FALSE(decode(frame.data(), frame.size()));
  frame[0] = 2;
  frame.push_back(0xFF);  // trailing bytes of a later layout are ignored
  const auto state = decode(frame.data(), frame.size());
  ASSERT_TRUE(state);
  EXPECT_EQ(state->title, steam_guard_state().title);
}

TEST(LaunchCurtainWire, ATruncatedFrameIsDroppedAtEveryLength) {
  const auto frame = *encode(steam_guard_state());
  for (std::size_t length = 0; length < frame.size(); ++length) {
    EXPECT_FALSE(decode(frame.data(), length)) << length;
  }
  EXPECT_TRUE(decode(frame.data(), frame.size()));
}

TEST(LaunchCurtainWire, LengthsOverTheirBoundsAreDropped) {
  auto frame = *encode(steam_guard_state());
  frame.resize(max_frame_size + 64, 'a');
  auto over_launcher = frame;
  over_launcher[12] = static_cast<std::uint8_t>(max_launcher_bytes + 1);
  EXPECT_FALSE(decode(over_launcher.data(), over_launcher.size()));
  auto over_title = frame;
  over_title[13] = static_cast<std::uint8_t>((max_title_bytes + 1) & 0xFF);
  over_title[14] = static_cast<std::uint8_t>((max_title_bytes + 1) >> 8);
  EXPECT_FALSE(decode(over_title.data(), over_title.size()));
  auto over_reason = frame;
  over_reason[15] = static_cast<std::uint8_t>((max_reason_bytes + 1) & 0xFF);
  over_reason[16] = static_cast<std::uint8_t>((max_reason_bytes + 1) >> 8);
  EXPECT_FALSE(decode(over_reason.data(), over_reason.size()));
}

TEST(LaunchCurtainWire, InvalidUtf8IsDropped) {
  state_t state;
  state.title = "abc";
  auto frame = *encode(state);
  frame[header_size + 1] = 0xFF;
  EXPECT_FALSE(decode(frame.data(), frame.size()));

  state_t bad;
  bad.title = "\xC3";  // a cut character
  EXPECT_FALSE(encode(bad));
}

TEST(LaunchCurtainWire, TextsAreClippedOnACharacterBoundary) {
  state_t state;
  state.launcher = std::string(100, 'l');
  for (int i = 0; i < 200; ++i) {
    state.title += "\xE8\xAA\x9E";
  }
  state.reason = std::string(1000, 'r');
  const auto frame = encode(state);
  ASSERT_TRUE(frame);
  EXPECT_LE(frame->size(), max_frame_size);
  const auto read = decode(frame->data(), frame->size());
  ASSERT_TRUE(read);
  EXPECT_EQ(read->launcher.size(), max_launcher_bytes);
  EXPECT_EQ(read->title.size(), 255u);  // 85 whole characters of 3 bytes
  EXPECT_EQ(read->reason.size(), max_reason_bytes);

  EXPECT_EQ(clip("a\xE8\xAA\x9E", 3), "a");
  EXPECT_EQ(clip("abc", 10), "abc");
}

TEST(LaunchCurtainState, ItStartsAsStartingAppWithTheSequenceAtOne) {
  curtain_t curtain;
  EXPECT_EQ(curtain.state().phase, phase_t::starting_app);
  EXPECT_EQ(curtain.state().sequence, 1u);
  EXPECT_TRUE(curtain.state().has(flags::dismissible));
  EXPECT_TRUE(curtain.active());
}

TEST(LaunchCurtainState, ItLiftsAfterTwoLooksWithTheGameInFront) {
  curtain_t curtain;
  auto look = at(1.0);
  look.game_up = true;
  EXPECT_TRUE(curtain.look(look));
  EXPECT_EQ(curtain.state().phase, phase_t::waiting_window);

  look = at(2.0);
  look.game_up = true;
  look.window = game_window_t::behind_client;
  EXPECT_TRUE(curtain.look(look));
  EXPECT_EQ(curtain.state().phase, phase_t::focusing_window);
  EXPECT_TRUE(curtain.state().has(flags::game_window_seen));

  look = at(2.25);
  look.game_up = true;
  look.window = game_window_t::front;
  curtain.look(look);
  EXPECT_TRUE(curtain.active()) << "one look in front is not enough";

  // A launcher taking the front again starts the count over.
  look.window = game_window_t::behind_client;
  look.elapsed = 2500ms;
  curtain.look(look);
  look.window = game_window_t::front;
  look.elapsed = 2750ms;
  curtain.look(look);
  EXPECT_TRUE(curtain.active());
  look.elapsed = 3000ms;
  EXPECT_TRUE(curtain.look(look));
  EXPECT_EQ(curtain.state().phase, phase_t::ready);
  EXPECT_FALSE(curtain.active());
  EXPECT_FALSE(curtain.state().has(flags::dismissible));
  EXPECT_TRUE(curtain.state().has(flags::game_window_seen));
}

TEST(LaunchCurtainState, TheAppEndingFailsIt) {
  curtain_t curtain;
  auto look = at(3.0);
  look.app_running = false;
  EXPECT_TRUE(curtain.look(look));
  EXPECT_EQ(curtain.state().phase, phase_t::failed);
  EXPECT_EQ(curtain.state().reason, reason_app_ended);
  EXPECT_FALSE(curtain.active());
}

TEST(LaunchCurtainState, ItTimesOutInEveryPhaseWithAReason) {
  std::vector<look_t> stuck(6);
  stuck[1].game_up = true;
  stuck[2].window = game_window_t::behind_other;
  stuck[3].window = game_window_t::minimized;
  stuck[4].launcher = notice(launcher_prompt::kind_t::update);
  stuck[5].secure_desktop = true;

  for (const auto &seen : stuck) {
    curtain_t curtain;
    for (double t = 0; t < 44.9; t += 0.25) {
      auto look = seen;
      look.elapsed = at(t).elapsed;
      look.app_running = true;
      curtain.look(look);
      ASSERT_TRUE(curtain.active()) << "lifted at " << t;
    }
    auto look = seen;
    look.elapsed = 45s;
    look.app_running = true;
    EXPECT_TRUE(curtain.look(look));
    EXPECT_EQ(curtain.state().phase, phase_t::timed_out);
    EXPECT_EQ(curtain.state().reason, reason_timed_out);
    EXPECT_FALSE(curtain.state().has(flags::dismissible));
    // Lifted for good: nothing brings it back.
    look.elapsed = 46s;
    EXPECT_FALSE(curtain.look(look));
    EXPECT_EQ(curtain.state().phase, phase_t::timed_out);
  }
}

TEST(LaunchCurtainState, ALauncherPromptAsksForThePlayerAndClears) {
  curtain_t curtain;
  auto look = at(4.0);
  look.launcher = notice(launcher_prompt::kind_t::sign_in);
  EXPECT_TRUE(curtain.look(look));
  EXPECT_EQ(curtain.state().phase, phase_t::attention_needed);
  EXPECT_EQ(curtain.state().prompt, prompt_kind_t::sign_in);
  EXPECT_EQ(curtain.state().launcher, "steam");
  EXPECT_EQ(curtain.state().title, "Steam Guard - Computer Authorization Required");
  EXPECT_TRUE(curtain.state().has(flags::dismissible));
  EXPECT_EQ(curtain.state().prompt, prompt_kind(launcher_prompt::kind_t::sign_in));

  look = at(5.0);
  look.game_up = true;
  EXPECT_TRUE(curtain.look(look));
  EXPECT_EQ(curtain.state().phase, phase_t::waiting_window);
  EXPECT_EQ(curtain.state().prompt, prompt_kind_t::none);
  EXPECT_TRUE(curtain.state().title.empty());
}

TEST(LaunchCurtainState, TheGameInFrontBeatsALauncherPrompt) {
  curtain_t curtain;
  auto look = at(4.0);
  look.window = game_window_t::front;
  look.launcher = notice(launcher_prompt::kind_t::update);
  curtain.look(look);
  EXPECT_EQ(curtain.state().phase, phase_t::waiting_window);
}

TEST(LaunchCurtainState, TheSecureDesktopAsksAtOnceAndHoldsTheLift) {
  curtain_t curtain;
  auto look = at(0.25);
  look.secure_desktop = true;
  look.window = game_window_t::front;
  EXPECT_TRUE(curtain.look(look));
  EXPECT_EQ(curtain.state().phase, phase_t::attention_needed);
  EXPECT_EQ(curtain.state().prompt, prompt_kind_t::uac);
  EXPECT_EQ(curtain.state().launcher, windows_launcher);
  EXPECT_TRUE(curtain.state().has(flags::secure_desktop));

  look = at(0.5);
  look.secure_desktop = true;
  look.window = game_window_t::front;
  curtain.look(look);
  EXPECT_EQ(curtain.state().phase, phase_t::attention_needed) << "UAC holds";

  look = at(0.75);
  look.window = game_window_t::front;
  curtain.look(look);
  EXPECT_FALSE(curtain.state().has(flags::secure_desktop));
  EXPECT_TRUE(curtain.active());
  look = at(1.0);
  look.window = game_window_t::front;
  curtain.look(look);
  EXPECT_EQ(curtain.state().phase, phase_t::ready);
}

TEST(LaunchCurtainState, AnUnchangedStateRepeatsEveryTwoSecondsWithANewSequence) {
  curtain_t curtain;
  struct sent_t {
    double at;
    std::uint32_t sequence;
    std::uint32_t elapsed_ms;
  };
  std::vector<sent_t> sent;
  for (double t = 0; t < 10.0; t += 0.25) {
    if (curtain.look(at(t))) {
      sent.push_back({t, curtain.state().sequence, curtain.state().elapsed_ms});
    }
  }
  ASSERT_EQ(sent.size(), 4u);
  EXPECT_EQ(sent[0].at, 2.0);
  for (std::size_t i = 1; i < sent.size(); ++i) {
    EXPECT_GT(sent[i].sequence, sent[i - 1].sequence);
    EXPECT_GE(sent[i].elapsed_ms, sent[i - 1].elapsed_ms + 2000);
  }
  EXPECT_EQ(curtain.state().phase, phase_t::starting_app);
}

TEST(LaunchCurtainState, LongPromptTextsStillEncode) {
  curtain_t curtain;
  auto look = at(1.0);
  look.launcher = launcher_prompt::notice_t {"a-launcher-with-a-very-long-identifier-indeed", launcher_prompt::kind_t::prompt, {}, 1};
  for (int i = 0; i < 300; ++i) {
    look.launcher->window_title += "\xE8\xAA\x9E";
  }
  curtain.look(look);
  const auto wire = encode(curtain.state());
  ASSERT_TRUE(wire);
  EXPECT_TRUE(decode(wire->data(), wire->size()));
}

TEST(LaunchCurtainHub, ItFollowsOneLaunchAndReportsEveryChange) {
  hub_t hub;
  EXPECT_FALSE(hub.state_for(1));
  const auto start = hub.revision();
  hub.begin(1);
  EXPECT_GT(hub.revision(), start);
  const auto began = hub.state_for(1);
  ASSERT_TRUE(began);
  EXPECT_EQ(began->second.phase, phase_t::starting_app);

  auto look = at(1.0);
  look.game_up = true;
  EXPECT_TRUE(hub.apply(1, look));
  EXPECT_GT(hub.state_for(1)->first, began->first);
  EXPECT_EQ(hub.state_for(1)->second.phase, phase_t::waiting_window);

  // An unchanged look neither changes the revision nor ends the follow.
  const auto steady = hub.revision();
  look.elapsed = 1250ms;
  EXPECT_TRUE(hub.apply(1, look));
  EXPECT_EQ(hub.revision(), steady);
}

TEST(LaunchCurtainHub, ALiftingStateEndsTheTrackerAndANewLaunchReplacesTheCurtain) {
  hub_t hub;
  hub.begin(1);
  auto look = at(1.0);
  look.app_running = false;
  EXPECT_FALSE(hub.apply(1, look));
  EXPECT_EQ(hub.state_for(1)->second.phase, phase_t::failed);

  hub.begin(2);
  EXPECT_FALSE(hub.state_for(1));
  EXPECT_TRUE(hub.state_for(2));
  EXPECT_FALSE(hub.apply(1, at(2.0))) << "the tracker of the replaced launch ends";
}

TEST(LaunchCurtainOffer, TheOptionAndTheBuildGateTheServerinfoElement) {
  EXPECT_FALSE(offered(false));
  EXPECT_EQ(offered(true), supported());
  EXPECT_EQ(serverinfo_version, 1);
  EXPECT_EQ(sdp_attribute, "a=x-rl-control:0x5548");
  EXPECT_EQ(packet_type, 0x5548);
}

TEST(LaunchCurtainOffer, ALaunchNeedsAGameWindowToWaitFor) {
  EXPECT_TRUE(has_game_window_to_wait_for(R"(C:\Games\Game)", R"(C:\Games\Game\game.exe)"));
  EXPECT_FALSE(has_game_window_to_wait_for("", "game.exe")) << "no folder known";
  EXPECT_FALSE(has_game_window_to_wait_for(R"(C:\Program Files (x86)\Steam)", "steam://open/bigpicture"));
  EXPECT_TRUE(has_game_window_to_wait_for(R"(C:\Program Files (x86)\Steam)", "steam://run/570"));
}
