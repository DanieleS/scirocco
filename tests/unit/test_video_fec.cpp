#include "../tests_common.h"

#include "src/video_fec.h"

#include <cmath>
#include <cstdint>
#include <optional>

namespace {
  using namespace video_fec;

  // stream.cpp's block split on frame bytes, for checking layout() against it.
  struct stream_split_t {
    std::size_t blocks;
    std::size_t first_block_shards;
    bool skipped;
  };

  stream_split_t stream_split(std::size_t payload, std::size_t blocksize, unsigned percentage) {
    const std::size_t max_data_shards_per_fec_block = (255 * 100) / (100 + percentage);
    const auto max_data_per_fec_block = max_data_shards_per_fec_block * blocksize;
    auto blocks = (payload + max_data_per_fec_block - 1) / max_data_per_fec_block;
    bool skipped = false;
    if (blocks > 4) {
      blocks = 4;
      skipped = true;
    }
    const auto unaligned_size = payload / blocks;
    const auto aligned_size = ((unaligned_size + blocksize - 1) / blocksize) * blocksize;
    return {blocks, aligned_size / blocksize, skipped};
  }

  // Frames every 8 ms (120 fps) from @p from up to @p to, as the video send path notes them.
  void send_frames(controller_t &controller, std::int64_t from, std::int64_t to) {
    for (auto frame = from; frame < to; frame += 8) {
      controller.sent(frame);
    }
  }

  std::uint32_t next_sequence = 0;

  // A session with a full window of clean summaries and video flowing; returns the time of the last.
  std::int64_t clean_session(controller_t &controller) {
    std::int64_t now = 1000;
    next_sequence = 1;
    send_frames(controller, 0, now);
    EXPECT_TRUE(controller.report(next_sequence, 1000, 0, now));
    while (now < 1000 + loss_window_t::duration_ms) {
      send_frames(controller, now, now + 1000);
      now += 1000;
      EXPECT_TRUE(controller.report(++next_sequence, 1000, 0, now));
    }
    return now;
  }
}  // namespace

TEST(VideoFecTest, ParsesClientPreference) {
  EXPECT_EQ(parse_preference("-2"), host_preference);
  EXPECT_EQ(parse_preference("-1"), automatic_preference);
  EXPECT_EQ(parse_preference("0"), 0);
  EXPECT_EQ(parse_preference("100"), 100);
  EXPECT_FALSE(parse_preference(""));
  EXPECT_FALSE(parse_preference("-3"));
  EXPECT_FALSE(parse_preference("101"));
  EXPECT_FALSE(parse_preference("20%"));
  EXPECT_FALSE(parse_preference("auto"));
}

TEST(VideoFecTest, LayoutMatchesTheStreamSplit) {
  constexpr std::size_t blocksize = 1392 + 16;
  for (unsigned percentage : {0u, 1u, 5u, 20u, 50u, 100u}) {
    for (std::size_t payload = 1; payload < 1200 * blocksize; payload += 997) {
      const auto shards = (payload + blocksize - 1) / blocksize;
      const auto expected = stream_split(payload, blocksize, percentage);
      const auto actual = layout(shards, percentage, 2);
      ASSERT_EQ(actual.blocks, expected.blocks) << payload << " bytes at " << percentage << '%';
      ASSERT_EQ(actual.skipped, expected.skipped) << payload << " bytes at " << percentage << '%';
      // Rounding whole shards can only overestimate a block by one shard.
      ASSERT_GE(actual.data[0], expected.first_block_shards);
      ASSERT_LE(actual.data[0], expected.first_block_shards + 1);

      std::size_t total = 0;
      for (std::size_t i = 0; i < actual.blocks; ++i) {
        total += actual.data[i];
        if (!actual.skipped) {
          ASSERT_LE(actual.data[i] + actual.parity[i], 255u);
        }
      }
      ASSERT_EQ(total, shards);
    }
  }
}

TEST(VideoFecTest, LayoutAppliesTheMinimumParityOnlyWithFec) {
  EXPECT_EQ(layout(5, 1, 2).parity[0], 2u);
  EXPECT_EQ(layout(5, 0, 2).parity[0], 0u);
  EXPECT_EQ(layout(100, 20, 2).parity[0], 20u);
  const auto skipped = layout(2000, 20, 2);
  EXPECT_TRUE(skipped.skipped);
  EXPECT_EQ(skipped.parity[0], 0u);
}

TEST(VideoFecTest, BlockFailureMatchesTheBinomialTail) {
  EXPECT_EQ(block_failure(10, 2, 0), 0);
  EXPECT_EQ(block_failure(10, 10, 0.5), 0);
  EXPECT_NEAR(block_failure(10, 0, 0.1), 1 - std::pow(0.9, 10), 1e-12);
  EXPECT_NEAR(block_failure(3, 1, 0.5), 0.5, 1e-12);
  EXPECT_EQ(block_failure(10, 2, 1), 1);

  // Parity far below the expected losses: the answer is near 1, not an underflowed 0.
  EXPECT_GT(block_failure(255, 2, 0.99), 0.999);
  EXPECT_NEAR(block_failure(20, 3, 0.3), 0.8929131954962691, 1e-9);
  EXPECT_NEAR(block_failure(200, 30, 0.05) / 2.4782444268131164e-08, 1, 1e-6);
}

TEST(VideoFecTest, SelectsTheLowestSufficientPercentage) {
  EXPECT_EQ(select_percentage(0, 100, 2, automatic_maximum), 0u);
  EXPECT_EQ(select_percentage(0.01, 100, 2, 0), 0u);

  unsigned previous = 0;
  for (double loss : {0.0005, 0.002, 0.01, 0.03, 0.08}) {
    const auto selected = select_percentage(loss, 100, 2, automatic_maximum);
    EXPECT_GE(selected, previous) << loss;
    previous = selected;
    ASSERT_GT(selected, 0u);
    ASSERT_LT(selected, automatic_maximum);

    const auto frame = layout(100, selected, 2);
    EXPECT_LE(block_failure(frame.data[0] + frame.parity[0], frame.parity[0], loss), 0.001) << loss;
    if (selected > 1) {
      const auto lower = layout(100, selected - 1, 2);
      EXPECT_GT(block_failure(lower.data[0] + lower.parity[0], lower.parity[0], loss), 0.001) << loss;
    }
  }

  // Unreachable targets get the cap, never a percentage that skips FEC.
  EXPECT_EQ(select_percentage(0.4, 100, 2, automatic_maximum), automatic_maximum);
  EXPECT_FALSE(layout(800, select_percentage(0.4, 800, 2, automatic_maximum), 2).skipped);
}

TEST(VideoFecTest, LossWindowKeepsTheWorstSecondForTenSeconds) {
  loss_window_t window;
  EXPECT_FALSE(window.estimate(0));
  window.record(1000, 0, 0);
  EXPECT_EQ(window.estimate(0), 0.0);
  window.record(1000, 50, 1000);
  window.record(1000, 10, 2000);
  EXPECT_DOUBLE_EQ(*window.estimate(2000), 0.05);
  EXPECT_DOUBLE_EQ(*window.estimate(10999), 0.05);
  EXPECT_DOUBLE_EQ(*window.estimate(11000), 0.01);
  EXPECT_FALSE(window.estimate(12000));
}

TEST(VideoFecTest, FixedModeIgnoresFeedback) {
  controller_t controller {20, 10};
  EXPECT_FALSE(controller.automatic());
  EXPECT_EQ(controller.percentage(100, 2, 0), 10u);
  EXPECT_TRUE(controller.report(1, 1000, 500, 0));
  EXPECT_EQ(controller.percentage(100, 2, 0), 10u);
}

TEST(VideoFecTest, AutomaticModeFollowsFreshFeedback) {
  controller_t controller {20, std::nullopt};
  EXPECT_TRUE(controller.automatic());
  EXPECT_EQ(controller.percentage(100, 2, 0), 20u);  // No feedback yet.

  ASSERT_TRUE(controller.report(1, 1000, 20, 1000));
  const auto lossy = controller.percentage(100, 2, 1000);
  EXPECT_EQ(lossy, select_percentage(0.02, 100, 2, automatic_maximum));
  EXPECT_GT(lossy, 0u);

  // Stale feedback falls back to the host's percentage.
  EXPECT_EQ(controller.percentage(100, 2, 1000 + controller_t::feedback_timeout_ms + 1), 20u);
}

TEST(VideoFecTest, CleanFeedbackAtSessionStartNeedsAFullWindow) {
  controller_t controller {20, std::nullopt};

  // One clean second is not enough to drop parity at the start of a session.
  ASSERT_TRUE(controller.report(1, 1000, 0, 1000));
  EXPECT_EQ(controller.percentage(100, 2, 1000), 20u);

  std::uint32_t sequence = 1;
  std::int64_t now = 1000;
  while (now + 1000 < 1000 + loss_window_t::duration_ms) {
    now += 1000;
    ASSERT_TRUE(controller.report(++sequence, 1000, 0, now));
    EXPECT_EQ(controller.percentage(100, 2, now), 20u) << now;
  }
  now += 1000;
  ASSERT_TRUE(controller.report(++sequence, 1000, 0, now));
  EXPECT_EQ(controller.percentage(100, 2, now), 0u);
}

TEST(VideoFecTest, LossAtSessionStartRaisesProtectionAtOnce) {
  controller_t controller {20, std::nullopt};
  ASSERT_TRUE(controller.report(1, 1000, 30, 1000));
  EXPECT_EQ(controller.percentage(100, 2, 1000), select_percentage(0.03, 100, 2, automatic_maximum));
}

TEST(VideoFecTest, RejectsInvalidAndOutOfOrderSummaries) {
  controller_t controller {20, std::nullopt};
  EXPECT_FALSE(controller.report(1, 0, 0, 0));
  EXPECT_FALSE(controller.report(1, 10, 11, 0));
  EXPECT_FALSE(controller.report(1, 2000000, 0, 0));
  EXPECT_FALSE(controller.report(1, 10, 0, -1));

  ASSERT_TRUE(controller.report(5, 1000, 0, 1000));
  EXPECT_FALSE(controller.report(5, 1000, 0, 2000));  // Duplicate.
  EXPECT_FALSE(controller.report(4, 1000, 0, 2000));  // Backwards.
  EXPECT_FALSE(controller.report(6, 1000, 0, 500));  // Time went backwards.

  controller_t wrapping {20, std::nullopt};
  ASSERT_TRUE(wrapping.report(0xFFFFFFFFu, 1000, 0, 1000));
  EXPECT_TRUE(wrapping.report(0, 1000, 0, 2000));
}

TEST(VideoFecTest, CleanFeedbackAfterASilentStretchNeedsAFullWindow) {
  controller_t controller {20, std::nullopt};
  ASSERT_TRUE(controller.report(1, 1000, 30, 1000));
  ASSERT_GT(controller.percentage(100, 2, 1000), 0u);

  // Video keeps flowing but no summary arrives for longer than the timeout: the old history is
  // dropped and a clean report is not trusted yet.
  const auto resumed = 1000 + controller_t::feedback_timeout_ms + 1000;
  send_frames(controller, 1000, resumed);
  ASSERT_TRUE(controller.report(2, 1000, 0, resumed));
  EXPECT_EQ(controller.percentage(100, 2, resumed), 20u);

  std::uint32_t sequence = 2;
  std::int64_t now = resumed;
  while (now < resumed + loss_window_t::duration_ms) {
    send_frames(controller, now, now + 1000);
    now += 1000;
    ASSERT_TRUE(controller.report(++sequence, 1000, 0, now));
  }
  EXPECT_EQ(controller.percentage(100, 2, now), 0u);

  // Loss reported after a skipped summary still raises protection immediately.
  send_frames(controller, now, now + 1000);
  ASSERT_TRUE(controller.report(sequence + 2, 1000, 30, now + 1000));
  EXPECT_GT(controller.percentage(100, 2, now + 1000), 0u);
}

TEST(VideoFecTest, SkippedSummaryKeepsTheLossHistory) {
  controller_t controller {20, std::nullopt};
  ASSERT_TRUE(controller.report(1, 1000, 11, 1000));
  const auto protection = controller.percentage(100, 2, 1000);
  ASSERT_GT(protection, 0u);
  ASSERT_LT(protection, 20u);

  // Summary 2 was lost on the way. The loss seen a second earlier still counts: no fallback, which
  // would ask for more than the loss calls for and forget why.
  send_frames(controller, 1000, 3000);
  ASSERT_TRUE(controller.report(3, 1000, 0, 3000));
  EXPECT_EQ(controller.percentage(100, 2, 3000), protection);
}

TEST(VideoFecTest, SkippedSummaryOnACleanLinkKeepsProtectionOff) {
  controller_t controller {20, std::nullopt};
  const auto now = clean_session(controller);
  ASSERT_EQ(controller.percentage(100, 2, now), 0u);

  send_frames(controller, now, now + 2000);
  ASSERT_TRUE(controller.report(next_sequence + 2, 1000, 0, now + 2000));  // One lost on the way.
  EXPECT_EQ(controller.percentage(100, 2, now + 2000), 0u);
}

TEST(VideoFecTest, IdleHostKeepsTheLastEstimate) {
  for (const std::int64_t pause : {5000, 30000}) {
    controller_t controller {20, std::nullopt};
    auto now = clean_session(controller);
    ASSERT_EQ(controller.percentage(100, 2, now), 0u);

    // A still desktop: no frames, so the client has nothing to summarize and goes quiet.
    now += pause;
    for (std::int64_t frame = now; frame < now + 2500; frame += 8) {
      controller.sent(frame);
      EXPECT_EQ(controller.percentage(100, 2, frame), 0u) << pause << " " << frame;
    }
    // Its next summary skips the sequence numbers of the quiet seconds.
    ASSERT_TRUE(controller.report(next_sequence + pause / 1000, 1000, 0, now + 1000));
    EXPECT_EQ(controller.percentage(100, 2, now + 2500), 0u) << pause;
  }
}

TEST(VideoFecTest, SilenceAfterIdleWhileSendingFallsBack) {
  controller_t controller {20, std::nullopt};
  auto now = clean_session(controller);

  // Sending resumes after a pause, but no summary ever follows: past the timeout the silence is
  // no longer explained by the pause.
  now += 5000;
  send_frames(controller, now, now + controller_t::feedback_timeout_ms + 100);
  EXPECT_EQ(controller.percentage(100, 2, now + controller_t::feedback_timeout_ms + 100), 20u);
}

TEST(VideoFecTest, BudgetSizesTheEncoderForTheAllowance) {
  budget_t budget {24000, 20};
  EXPECT_EQ(budget.allowance(), 20u);
  EXPECT_EQ(budget.encoder_kbps(), 20000);
  EXPECT_EQ(budget_t::encoder_kbps_for(24000, 0), 24000);
}

TEST(VideoFecTest, BudgetRequestsOncePerWindow) {
  budget_t budget {24000, 20};
  EXPECT_FALSE(budget.observe(5, 0));
  EXPECT_FALSE(budget.observe(3, 500));
  EXPECT_FALSE(budget.observe(5, 999));

  // The window's peak, 5%, becomes the new encoder target.
  const auto request = budget.observe(4, 1000);
  ASSERT_TRUE(request);
  EXPECT_EQ(request->percentage, 5u);
  EXPECT_EQ(request->encoder_kbps, budget_t::encoder_kbps_for(24000, 5));

  // Lowering protection does not wait for the encoder, but the allowance does.
  EXPECT_EQ(budget.allowance(), 20u);
  EXPECT_FALSE(budget.observe(5, 1500));  // Same change, still within the window.
  budget.applied(request->encoder_kbps);
  EXPECT_EQ(budget.allowance(), 5u);
  EXPECT_FALSE(budget.observe(5, 2000));
}

TEST(VideoFecTest, BudgetRetriesARefusedChangeOncePerWindow) {
  budget_t budget {24000, 0};
  const auto first = budget.observe(30, 0);
  ASSERT_TRUE(first);

  // The encoder never confirmed it: protection must not stay frozen at 0%.
  EXPECT_FALSE(budget.observe(30, 999));
  const auto retry = budget.observe(30, 1000);
  ASSERT_TRUE(retry);
  EXPECT_EQ(retry->encoder_kbps, first->encoder_kbps);
  EXPECT_EQ(budget.allowance(), 0u);

  budget.applied(retry->encoder_kbps);
  EXPECT_EQ(budget.allowance(), 30u);
}

TEST(VideoFecTest, BudgetRaisesProtectionOnlyAfterTheEncoderMakesRoom) {
  budget_t budget {24000, 0};
  const auto request = budget.observe(30, 0);
  ASSERT_TRUE(request);
  EXPECT_EQ(budget.allowance(), 0u);
  budget.applied(request->encoder_kbps);
  EXPECT_EQ(budget.allowance(), 30u);
}

TEST(VideoFecTest, BudgetArmsProtectionFromZeroWithoutWaitingForTheWindow) {
  budget_t budget {24000, 0};
  EXPECT_FALSE(budget.observe(0, 0));
  const auto request = budget.observe(1, 100);
  ASSERT_TRUE(request);
  EXPECT_EQ(request->percentage, 1u);
}

TEST(VideoFecTest, BudgetRaisesNeedAClearStepWhileDropsStayImmediate) {
  budget_t budget {24000, 20};
  // 20 to 25 is five points: jitter. Six clears the bar.
  budget.observe(25, 0);
  EXPECT_FALSE(budget.observe(25, 1000));
  budget.observe(26, 1000);
  const auto raise = budget.observe(26, 2000);
  ASSERT_TRUE(raise);
  EXPECT_EQ(raise->percentage, 26u);

  // The relative floor rounds up: at 29% a raise needs six points, so 29 to 34 is jitter.
  budget_t mid {10000, 29};
  mid.observe(34, 0);
  EXPECT_FALSE(mid.observe(34, 1000));
  mid.observe(35, 1000);
  EXPECT_TRUE(mid.observe(35, 2000));

  // A drop of two points is still taken.
  budget_t drop {24000, 20};
  drop.observe(18, 0);
  EXPECT_TRUE(drop.observe(18, 1000));
}

TEST(VideoFecTest, BudgetIgnoresOnePointWobbleButNotZero) {
  budget_t budget {24000, 10};
  budget.observe(11, 0);
  EXPECT_FALSE(budget.observe(11, 1000));

  budget_t from_zero {24000, 0};
  EXPECT_TRUE(from_zero.observe(1, 0));

  budget_t to_zero {24000, 1};
  to_zero.observe(0, 0);
  EXPECT_TRUE(to_zero.observe(0, 1000));
}

TEST(VideoFecTest, BudgetFollowsRuntimeBitrateChanges) {
  budget_t budget {24000, 20};
  const auto encoder = budget.set_video_kbps(12000);
  EXPECT_EQ(encoder, 10000);
  EXPECT_EQ(budget.video_kbps(), 12000);
  budget.applied(encoder);
  EXPECT_EQ(budget.allowance(), 20u);
}

TEST(VideoFecTest, EncoderTargetIsSizedFromTheBudgetWhenApplied) {
  // A change requested under the old budget lands after a runtime bitrate request:
  // the encoder sizes it from the new budget, never the old one.
  budget_t budget {24000, 20};
  budget.observe(0, 0);
  const auto change = budget.observe(0, 1000);
  ASSERT_TRUE(change);
  EXPECT_EQ(change->encoder_kbps, 24000);

  budget.applied(budget.set_video_kbps(12000));
  const auto applied = budget.encoder_kbps_at(change->percentage);
  EXPECT_EQ(applied, 12000);
  budget.applied(applied);
  EXPECT_EQ(budget.allowance(), 0u);
  EXPECT_EQ(budget.encoder_kbps(), 12000);
}

// ---- release backoff: parity that absorbs loss must not read as a recovered link ----

namespace {
  // Clean one-second summaries for @p from..@p to inclusive, 1 s apart.
  void clean_reports(controller_t &control, std::uint32_t &seq, std::int64_t from, std::int64_t to) {
    for (auto t = from; t <= to; t += 1000) {
      ASSERT_TRUE(control.report(seq++, 10000, 0, t));
    }
  }

  // A loss at 0 ms, a clean stretch until the release at 10 s, then a premature loss at 12 s
  // that makes the next release wait 20 s. Returns the controller at 12 s with `seq` advanced.
  void premature_release(controller_t &control, std::uint32_t &seq) {
    ASSERT_TRUE(control.report(seq++, 10000, 3000, 0));
    EXPECT_GT(control.percentage(100, 2, 1000), 0u);  // arms the epoch the frame thread would query
    clean_reports(control, seq, 1000, 10000);
    EXPECT_EQ(control.percentage(100, 2, 10000), 0u);  // released
    ASSERT_TRUE(control.report(seq++, 10000, 2000, 12000));
    EXPECT_GT(control.percentage(100, 2, 12000), 0u);
  }
}  // namespace

TEST(VideoFecTest, ProtectionHoldsTheStrongestLossOfItsEpochWhileLossContinues) {
  controller_t control {20, std::nullopt};
  ASSERT_TRUE(control.report(1, 10000, 3000, 0));
  const auto strong = control.percentage(100, 2, 1000);
  EXPECT_GT(strong, 0u);
  for (unsigned second = 2; second <= 10; ++second) {
    ASSERT_TRUE(control.report(second, 10000, 30, second * 1000 - 1000));  // 0.3% once the parity landed
  }
  ASSERT_TRUE(control.report(11, 10000, 30, 10000));
  EXPECT_EQ(control.percentage(100, 2, 10000), strong);
}

TEST(VideoFecTest, PrematureReleaseDemandsMoreCleanTimeBeforeTheNextRelease) {
  controller_t control {20, std::nullopt};
  std::uint32_t seq = 1;
  premature_release(control, seq);
  clean_reports(control, seq, 13000, 21000);
  EXPECT_GT(control.percentage(100, 2, 21000), 0u);  // the fresh loss is still inside the window
  clean_reports(control, seq, 22000, 22000);
  EXPECT_GT(control.percentage(100, 2, 22000), 0u);  // clean read: the doubled wait starts
  clean_reports(control, seq, 23000, 31000);
  EXPECT_GT(control.percentage(100, 2, 31000), 0u);  // nine clean seconds do not release
  clean_reports(control, seq, 32000, 32000);
  EXPECT_EQ(control.percentage(100, 2, 32000), 0u);  // ten do
}

TEST(VideoFecTest, LossDuringTheWaitRestartsTheCleanClock) {
  controller_t control {20, std::nullopt};
  std::uint32_t seq = 1;
  premature_release(control, seq);
  clean_reports(control, seq, 13000, 22000);
  EXPECT_GT(control.percentage(100, 2, 22000), 0u);  // the wait starts
  clean_reports(control, seq, 23000, 29000);
  EXPECT_GT(control.percentage(100, 2, 29000), 0u);  // seven clean seconds so far
  ASSERT_TRUE(control.report(seq++, 10000, 100, 29500));  // a fresh loss resets the clock
  EXPECT_GT(control.percentage(100, 2, 29500), 0u);
  clean_reports(control, seq, 30500, 49500);
  EXPECT_GT(control.percentage(100, 2, 49500), 0u);  // the fresh clean clock just started
  clean_reports(control, seq, 50500, 59000);
  EXPECT_GT(control.percentage(100, 2, 59000), 0u);  // 9.5 s clean since the reset
  clean_reports(control, seq, 59500, 59500);
  EXPECT_EQ(control.percentage(100, 2, 59500), 0u);  // 10 s clean since the reset, not since 22 s
}

TEST(VideoFecTest, SafeReleasesHalveTheExtraWait) {
  controller_t control {20, std::nullopt};
  std::uint32_t seq = 1;
  premature_release(control, seq);  // the next release waits 20 s
  clean_reports(control, seq, 13000, 22000);
  EXPECT_GT(control.percentage(100, 2, 22000), 0u);  // clean read: the doubled wait starts
  clean_reports(control, seq, 23000, 31000);
  EXPECT_GT(control.percentage(100, 2, 31000), 0u);
  clean_reports(control, seq, 32000, 32000);
  EXPECT_EQ(control.percentage(100, 2, 32000), 0u);  // released after 20 clean seconds
  clean_reports(control, seq, 33000, 62000);
  EXPECT_EQ(control.percentage(100, 2, 62000), 0u);  // still clean past the decay point: the extra wait halves to 5 s
  clean_reports(control, seq, 63000, 64000);
  ASSERT_TRUE(control.report(seq++, 10000, 3000, 64500));  // loss much later is a fresh episode, not premature
  EXPECT_GT(control.percentage(100, 2, 64500), 0u);
  clean_reports(control, seq, 65500, 74500);
  EXPECT_GT(control.percentage(100, 2, 74500), 0u);  // the loss expired: the halved wait (10 s to 5 s) starts
  clean_reports(control, seq, 75500, 78500);
  EXPECT_GT(control.percentage(100, 2, 78500), 0u);  // four clean seconds
  clean_reports(control, seq, 79500, 79500);
  EXPECT_EQ(control.percentage(100, 2, 79500), 0u);  // released after 5 clean seconds, not 10
}

TEST(VideoFecTest, FeedbackGapRestartsTheCleanWait) {
  controller_t control {20, std::nullopt};
  std::uint32_t seq = 1;
  premature_release(control, seq);
  clean_reports(control, seq, 13000, 22000);
  EXPECT_GT(control.percentage(100, 2, 22000), 0u);  // clean read: the wait starts
  send_frames(control, 22000, 30500);
  ASSERT_TRUE(control.report(seq++, 10000, 0, 30500));  // feedback dies for 8.5 s: unknown, not clean
  EXPECT_EQ(control.percentage(100, 2, 30500), 20u);  // the resume window holds the fallback
  clean_reports(control, seq, 31500, 40500);
  EXPECT_GT(control.percentage(100, 2, 40500), 0u);  // the wait restarts, not credited from 22 s
  clean_reports(control, seq, 41500, 49500);
  EXPECT_GT(control.percentage(100, 2, 49500), 0u);  // nine clean seconds since the restart
  clean_reports(control, seq, 50500, 50500);
  EXPECT_EQ(control.percentage(100, 2, 50500), 0u);  // released ten seconds after the restart
}

TEST(VideoFecTest, StartupZeroIsNotARelease) {
  controller_t control {0, std::nullopt};
  ASSERT_TRUE(control.report(1, 10000, 0, 0));
  EXPECT_EQ(control.percentage(100, 2, 0), 0u);
  ASSERT_TRUE(control.report(2, 10000, 2000, 1000));  // the first loss
  EXPECT_GT(control.percentage(100, 2, 1000), 0u);  // arms without any penalty
  for (std::int64_t t = 2000; t <= 10000; t += 1000) {
    ASSERT_TRUE(control.report(static_cast<unsigned>(t / 1000 + 1), 10000, 0, t));
    if (t == 5000) {
      EXPECT_GT(control.percentage(100, 2, t), 0u);  // still protected mid-window
    }
  }
  ASSERT_TRUE(control.report(12, 10000, 0, 11000));
  EXPECT_EQ(control.percentage(100, 2, 11000), 0u);  // released after the plain window, not 20 s
}
