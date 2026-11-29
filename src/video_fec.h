/**
 * @file src/video_fec.h
 * @brief Dynamic Reed-Solomon video FEC driven by client loss summaries.
 *
 * Ported from AlkaidLab/foundation-sunshine (src/streaming/fec.cpp, GPLv3, commits 6470fbed
 * and 46525886) and adapted to this host's FEC block layout and runtime bitrate path.
 *
 * Nothing here runs unless the client negotiates it: the host advertises
 * `x-ss-video[0].fecControlVersion:1` in DESCRIBE, and only a client that answers with
 * `x-ml-video.fecSummaryVersion:1` and a `x-ml-video.fecPercentage` other than "host default"
 * gets a controller. Every other session keeps the fixed `fec_percentage` path unchanged.
 */
#pragma once

// standard includes
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string_view>

namespace video_fec {
  /// Wire values of `x-ml-video.fecPercentage`; 0-100 asks for a fixed percentage.
  constexpr int host_preference = -2;
  constexpr int automatic_preference = -1;
  constexpr unsigned max_client_percentage = 100;

  /// Highest percentage the automatic mode selects.
  constexpr unsigned automatic_maximum = 50;

  /// Client-to-host control message with the client's loss summary for the last second:
  /// three big-endian uint32 (sequence, data shards seen, data shards missing before recovery).
  constexpr std::uint16_t summary_packet_type = 0x5510;
  constexpr std::size_t summary_size = 12;

  /**
   * @brief Parse `x-ml-video.fecPercentage`.
   * @return The preference, or nothing when the text is not an integer in [-2, 100].
   */
  std::optional<int> parse_preference(std::string_view text) noexcept;

  /// Per-block layout of one frame, mirroring the split in stream.cpp's video send path.
  struct layout_t {
    std::size_t blocks = 0;
    std::array<std::size_t, 4> data {};
    std::array<std::size_t, 4> parity {};
    bool skipped = false;  ///< The frame needs more than four blocks, so it is sent without FEC.
  };

  /**
   * @brief Lay out @p data_shards packets at @p percentage the way stream.cpp does.
   * @param min_parity The client's minimum parity per block (applies only when percentage > 0).
   */
  layout_t layout(std::size_t data_shards, unsigned percentage, std::size_t min_parity);

  /// Probability that more than @p parity of @p shards are lost, each independently with @p loss.
  double block_failure(std::size_t shards, std::size_t parity, double loss);

  /**
   * @brief Lowest percentage, up to @p maximum, that keeps a frame's chance of losing any block
   *        under 0.1% when shards are lost independently with probability @p loss.
   *
   * Returns the highest representable percentage within @p maximum when none reaches the target.
   */
  unsigned select_percentage(double loss, std::size_t data_shards, std::size_t min_parity, unsigned maximum);

  /**
   * @brief Ten one-second buckets of client feedback. No observation is distinct from zero loss.
   */
  class loss_window_t {
  public:
    static constexpr std::int64_t duration_ms = 10000;

    void record(std::uint32_t data, std::uint32_t missing, std::int64_t now_ms);

    /// Highest packet-weighted one-second loss rate in the window, or nothing without observations.
    std::optional<double> estimate(std::int64_t now_ms) const;

  private:
    struct bucket_t {
      std::int64_t second = -1;
      std::uint64_t data = 0;
      std::uint64_t missing = 0;
    };

    std::array<bucket_t, duration_ms / 1000> buckets_ {};
  };

  /**
   * @brief Per-session FEC percentage: a client-chosen fixed value, or chosen from the client's
   *        loss summaries, falling back to the host's `fec_percentage` without fresh feedback.
   *
   * Silence from the client only means trouble while the host is sending video. The client sends
   * no summary for a second it received nothing in, so a still desktop, where the host sends no
   * frames at all, goes as quiet as a dead network. The controller therefore also notes when the
   * host sends, and silence that the host's own idleness explains keeps the last estimate instead
   * of falling back.
   */
  class controller_t {
  public:
    static constexpr std::int64_t feedback_timeout_ms = 3000;

    /// A pause in sending at least this long can leave the client a whole summary period with
    /// nothing received, and so no summary. Below the client's 1 s period, to allow for jitter.
    static constexpr std::int64_t idle_gap_ms = 750;

    /// Loss reported this soon after a release means the protection it removed was still needed.
    static constexpr std::int64_t premature_release_ms = 4000;

    /// Longest extra clean time demanded before a release after repeated premature ones.
    static constexpr std::int64_t release_backoff_maximum_ms = 160000;

    /**
     * @param fallback The host's fixed percentage, used while automatic mode lacks feedback.
     * @param fixed The client's fixed percentage, or nothing for automatic mode.
     */
    controller_t(unsigned fallback, std::optional<unsigned> fixed);

    bool automatic() const {
      return !fixed_;
    }

    /**
     * @brief Record one loss summary.
     * @return false when the summary is rejected (empty, inconsistent, duplicate or out of order).
     */
    bool report(std::uint32_t sequence, std::uint32_t data, std::uint32_t missing, std::int64_t now_ms);

    /// Note that the host is sending a frame now. Call it before percentage() for each frame.
    void sent(std::int64_t now_ms);

    /**
     * @brief The percentage to request for a frame of @p data_shards packets.
     *
     * While loss is reported it follows the loss estimate, never below the strongest of the
     * current protected period. The summary counts data shards only, so parity that absorbs the
     * loss reads as a clean link: once the history expires, protection is kept for the extra clean
     * time earlier premature releases earned (loss within premature_release_ms of a release
     * doubles it, a release that holds halves it), then released.
     */
    unsigned percentage(std::size_t data_shards, std::size_t min_parity, std::int64_t now_ms);

    /// The loss estimate automatic mode would use now, for logging.
    std::optional<double> estimate(std::int64_t now_ms) const;

  private:
    /// Whether the host paused sending since the last summary, which explains a quiet client.
    bool idle_since_report() const;

    mutable std::mutex mutex_;
    const unsigned fallback_;
    const std::optional<unsigned> fixed_;
    std::uint32_t last_sequence_ = 0;
    std::int64_t last_report_ms_ = -1;
    std::int64_t resume_since_ms_ = -1;
    loss_window_t loss_window_;
    /// The window's estimate as of the last summary, for when idleness has aged the window empty.
    std::optional<double> last_estimate_;
    std::int64_t last_sent_ms_ = -1;
    /// When the host last started sending again after a pause of at least idle_gap_ms.
    std::int64_t idle_resumed_ms_ = -1;
    std::int64_t clean_since_ms_ = -1;  ///< When the loss history first expired after a loss.
    std::int64_t released_ms_ = -1;  ///< Negative while protected, the release time afterwards.
    std::int64_t decay_at_ms_ = -1;  ///< A release that stays clean until then halves the extra wait.
    std::int64_t release_delay_ms_ = 0;  ///< Extra clean time demanded before the next release.
    double epoch_loss_ = 0;  ///< Highest estimate of the current protected period.
    double released_loss_ = 0;  ///< The estimate the released protection was selected for.
  };

  /**
   * @brief Splits the session's video budget between the encoder and FEC parity.
   *
   * The encoder runs at video * 100 / (100 + F), so data plus parity fit the budget. The
   * percentage the encoder is sized for is the allowance; frames never carry more FEC than it.
   * Each one-second window's peak request becomes a new encoder target. A raise must clear a step
   * (more than 5 points and a fifth of the allowance) so the encoder is not reconfigured, with a
   * keyframe on some, for jitter; arming protection from zero is adopted at once. Raising protection waits
   * until the encoder has lowered its bitrate; lowering it takes effect at once. A change the
   * encoder has not confirmed is requested again after a window.
   */
  class budget_t {
  public:
    static constexpr std::int64_t window_ms = 1000;

    struct change_t {
      unsigned percentage;  ///< The window's peak request.
      int encoder_kbps;  ///< Encoder bitrate that leaves room for it.
    };

    budget_t(int video_kbps, unsigned percentage);

    static int encoder_kbps_for(int video_kbps, unsigned percentage);

    /// Encoder bitrate for the current allowance.
    int encoder_kbps() const;

    /// Encoder bitrate for @p percentage within the current video budget, read when the encoder applies it.
    int encoder_kbps_at(unsigned percentage) const;

    unsigned allowance() const;

    int video_kbps() const;

    /**
     * @brief Feed the percentage requested for one frame.
     * @return The encoder change to request when a window closes with a different peak.
     */
    std::optional<change_t> observe(unsigned requested, std::int64_t now_ms);

    /// The encoder now runs at @p encoder_kbps: size the allowance to the room it leaves.
    void applied(int encoder_kbps);

    /**
     * @brief Replace the video budget (a runtime bitrate request).
     * @return The encoder bitrate for the new budget at the current allowance.
     */
    int set_video_kbps(int video_kbps);

  private:
    mutable std::mutex mutex_;
    int video_kbps_;
    unsigned allowance_;
    unsigned window_peak_ = 0;
    std::int64_t window_start_ms_ = -1;
    std::optional<int> requested_kbps_;
    std::int64_t requested_ms_ = -1;
  };
}  // namespace video_fec
