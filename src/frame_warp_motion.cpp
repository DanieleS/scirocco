/**
 * @file src/frame_warp_motion.cpp
 * @brief Motion estimate between two luma thumbnails (see frame_warp_motion.h).
 */
#include "frame_warp_motion.h"

// standard includes
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace frame_warp {
  namespace {
    constexpr std::size_t min_edge = 32;
    constexpr float quiet_nan = std::numeric_limits<float>::quiet_NaN();
    /// Edges left out: vignettes, letterboxing and edge HUD.
    constexpr float margin_fraction = 0.04f;
    /// Largest shift searched, as a fraction of the profile's length.
    constexpr float search_fraction = 0.2f;
    /// Correlation a cell needs to count.
    constexpr float min_correlation = 0.6f;
    /// How much a cell's best shift must beat any other more than 2 pixels away.
    constexpr float min_uniqueness = 0.04f;
    /// Profile variance below this is a flat cell (sky, a wall in shadow).
    constexpr float min_variance = 0.5f;
    /// Cells within this many pixels of the median agree with it.
    constexpr float agree_pixels = 1.5f;
    /// A pixel this far from its right and its lower neighbour (in luma codes) is texture: it
    /// changes whichever way it moves (an edge along the move would not).
    constexpr std::uint8_t texture_step = 8;
    /// A cell whose texture is this much unchanged stands still.
    constexpr float still_share = 0.9f;
    /// A cell needs this many texture pixels to tell whether it stands still.
    constexpr std::size_t min_texture = 16;
    /// A pixel that stays within this many luma codes of what it was has not changed: a HUD's
    /// pixel in the thumbnail is the mean of many, so a game's dither over it comes to less.
    constexpr int still_change = 2;
    /// A move that should have changed a pixel by at least this much tells whether the pixel
    /// moved along; less is within still_change and the capture's noise.
    constexpr float still_step = 3.0f;
    /// A pixel stands still once the moves since it last changed should have changed it by this
    /// many luma codes in all, of which one move counts for a quarter at most: where the
    /// measured shift is wrong for once (a thin pole that passes over a pixel of sky), it is not
    /// four times.
    constexpr float still_total = 24.0f;
    /// Moves shorter than this (thumbnail pixels) say nothing about what stands still.
    constexpr float still_min_move = 1.0f;

    /// The thumbnail pixels a hud mask leaves out.
    struct scene_t {
      const std::uint8_t *hud;
      std::size_t width;

      bool operator()(std::size_t x, std::size_t y) const {
        return hud == nullptr || hud[y * width + x] == 0;
      }
    };

    std::array<std::size_t, grid_edge + 1> edges(std::size_t len) {
      const auto margin = static_cast<std::size_t>(static_cast<float>(len) * margin_fraction);
      const auto inner = len - 2 * margin;
      std::array<std::size_t, grid_edge + 1> out {};
      for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = margin + inner * i / grid_edge;
      }
      return out;
    }

    float median(std::vector<float> values) {
      std::sort(values.begin(), values.end());
      const auto mid = values.size() / 2;
      return values.size() % 2 == 1 ? values[mid] : 0.5f * (values[mid - 1] + values[mid]);
    }

    /// What a profile is built in.
    struct lines_t {
      std::vector<float> line;
      /// Per sample of the profile: its pixels' sum, their count and the sum of their places across the profile.
      struct sum_t {
        float sum = 0;
        std::uint32_t n = 0;
        float across = 0;
      };
      std::vector<sum_t> sums;
      std::vector<float> prefix;
      std::vector<std::uint32_t> count;
    };

    /// A line of the picture, in place, less its moving average over 13 samples: lighting and
    /// slow gradients out, edges and texture kept. NaN samples (HUD) stay NaN, and so does a
    /// sample with one among those 13: its average would lean to the side away from the HUD, and
    /// what a slow gradient leaves of itself there stands where the HUD stands in every capture,
    /// holding the measured shift back as the HUD itself would. (At the picture's own edge the
    /// average leans too; the cells keep a margin from it.)
    void detrend(std::vector<float> &profile, std::vector<float> &prefix, std::vector<std::uint32_t> &count) {
      constexpr std::size_t radius = 6;
      const auto n = profile.size();
      prefix.assign(n + 1, 0.0f);
      count.assign(n + 1, 0u);
      for (std::size_t i = 0; i < n; ++i) {
        const bool known = !std::isnan(profile[i]);
        prefix[i + 1] = prefix[i] + (known ? profile[i] : 0.0f);
        count[i + 1] = count[i] + (known ? 1u : 0u);
      }
      for (std::size_t i = 0; i < n; ++i) {
        const auto a = i > radius ? i - radius : 0;
        const auto b = std::min(i + radius + 1, n);
        const auto known = count[b] - count[a];
        if (known == b - a) {
          profile[i] -= (prefix[b] - prefix[a]) / static_cast<float>(known);
        } else {
          profile[i] = quiet_nan;
        }
      }
    }

    /// Adds a detrended line's known samples to the profile's sums; `at` is the line's place across the profile, from the thumbnail's centre.
    void gather(const std::vector<float> &line, float at, std::vector<lines_t::sum_t> &sums) {
      for (std::size_t i = 0; i < line.size(); ++i) {
        if (!std::isnan(line[i])) {
          sums[i].sum += line[i];
          sums[i].n += 1;
          sums[i].across += at;
        }
      }
    }

    void means(const std::vector<lines_t::sum_t> &sums, std::vector<float> &out) {
      out.resize(sums.size());
      for (std::size_t i = 0; i < sums.size(); ++i) {
        out[i] = sums[i].n == 0 ? quiet_nan : sums[i].sum / static_cast<float>(sums[i].n);
      }
    }

    /// Where across the profile built last each sample's pixels lie on average, from the thumbnail's centre; NaN for a sample of HUD only.
    void across_of(const lines_t &lines, std::vector<float> &out) {
      out.resize(lines.sums.size());
      for (std::size_t i = 0; i < lines.sums.size(); ++i) {
        const auto &s = lines.sums[i];
        out[i] = s.n == 0 ? quiet_nan : s.across / static_cast<float>(s.n);
      }
    }

    /// Each row's profile over columns x0..x1, the columns taken `shift` to the right (clamped at
    /// the edges): the mean of its pixels where `scene` (not the HUD), each less its own column's
    /// moving average; NaN for a row of HUD only. Taking the average out column by column leaves
    /// the profile of a whole picture as taking it out of the rows' means would, and keeps a HUD
    /// from marking it: rows that a HUD covers half of are the mean of other columns than their
    /// neighbours, at another level, and that step, standing where the HUD stands in every
    /// capture, would hold the measured shift back.
    void profile_rows(const thumbnail_t &t, std::size_t x0, std::size_t x1, std::ptrdiff_t shift, const scene_t &scene, lines_t &lines, std::vector<float> &out) {
      const auto last = static_cast<std::ptrdiff_t>(t.width) - 1;
      lines.sums.assign(t.height, {});
      for (std::size_t column = x0; column < x1; ++column) {
        const auto x = static_cast<std::size_t>(std::clamp(static_cast<std::ptrdiff_t>(column) + shift, std::ptrdiff_t {0}, last));
        lines.line.resize(t.height);
        for (std::size_t y = 0; y < t.height; ++y) {
          lines.line[y] = scene(x, y) ? t.at(x, y) : quiet_nan;
        }
        detrend(lines.line, lines.prefix, lines.count);
        gather(lines.line, static_cast<float>(x) + 0.5f - static_cast<float>(t.width) * 0.5f, lines.sums);
      }
      means(lines.sums, out);
    }

    /// Each column's profile over rows y0..y1, the rows taken `shift` lower (clamped at the
    /// edges), as profile_rows with each pixel less its own row's moving average.
    void profile_columns(const thumbnail_t &t, std::size_t y0, std::size_t y1, std::ptrdiff_t shift, const scene_t &scene, lines_t &lines, std::vector<float> &out) {
      const auto last = static_cast<std::ptrdiff_t>(t.height) - 1;
      lines.sums.assign(t.width, {});
      for (std::size_t row = y0; row < y1; ++row) {
        const auto y = static_cast<std::size_t>(std::clamp(static_cast<std::ptrdiff_t>(row) + shift, std::ptrdiff_t {0}, last));
        lines.line.resize(t.width);
        for (std::size_t x = 0; x < t.width; ++x) {
          lines.line[x] = scene(x, y) ? t.at(x, y) : quiet_nan;
        }
        detrend(lines.line, lines.prefix, lines.count);
        gather(lines.line, static_cast<float>(y) + 0.5f - static_cast<float>(t.height) * 0.5f, lines.sums);
      }
      means(lines.sums, out);
    }

    struct shift_t {
      /// Sub-pixel shift: `after[i + at] ~ before[i]`.
      float at = 0;
      float correlation = 0;
      std::optional<place_t> place;
    };

    /// Normalised correlation of `before[from..to]` with `after[from + s..to + s]`, over the part
    /// that stays inside `after` and saw some of the scene in both; nothing when that is less
    /// than 60% of the cell.
    std::optional<float> correlation(const std::vector<float> &before, const std::vector<float> &after, std::size_t from, std::size_t to, std::ptrdiff_t s) {
      const auto lo = std::max({static_cast<std::ptrdiff_t>(from), -s, std::ptrdiff_t {0}});
      const auto hi = std::max(std::min(static_cast<std::ptrdiff_t>(to), static_cast<std::ptrdiff_t>(after.size()) - s), std::ptrdiff_t {0});
      if (hi <= lo) {
        return std::nullopt;
      }
      std::size_t count = 0;
      float sa = 0.0f;
      float sb = 0.0f;
      for (auto i = lo; i < hi; ++i) {
        const float a = before[static_cast<std::size_t>(i)];
        const float b = after[static_cast<std::size_t>(i + s)];
        if (std::isnan(a) || std::isnan(b)) {
          continue;
        }
        ++count;
        sa += a;
        sb += b;
      }
      if (count * 10 < (to - from) * 6 || count == 0) {
        return std::nullopt;
      }
      const float n = static_cast<float>(count);
      const float ma = sa / n;
      const float mb = sb / n;
      float ab = 0.0f;
      float aa = 0.0f;
      float bb = 0.0f;
      for (auto i = lo; i < hi; ++i) {
        float a = before[static_cast<std::size_t>(i)];
        float b = after[static_cast<std::size_t>(i + s)];
        if (std::isnan(a) || std::isnan(b)) {
          continue;
        }
        a -= ma;
        b -= mb;
        ab += a * b;
        aa += a * a;
        bb += b * b;
      }
      if (aa <= std::numeric_limits<float>::epsilon() || bb <= std::numeric_limits<float>::epsilon()) {
        return std::nullopt;
      }
      return ab / std::sqrt(aa * bb);
    }

    /// The sub-pixel shift, from `start` by gradient steps (Lucas-Kanade on the profiles): a
    /// parabola through three correlation samples pulls shifts under half a pixel toward the
    /// nearest whole one, which would teach the model too small a gain for slow turns. Stays
    /// within a pixel of `whole`, the best whole shift, and keeps `start` when the profile has no
    /// slope to follow.
    float refine(const std::vector<float> &before, const std::vector<float> &after, std::size_t from, std::size_t to, float start, float whole) {
      // `after` at fractional index `x`, linearly interpolated; NaN outside or where unknown.
      const auto sample = [&after](float x) -> float {
        if (x < 0.0f || x > static_cast<float>(after.size() - 1)) {
          return quiet_nan;
        }
        const auto i = std::min(static_cast<std::size_t>(std::floor(x)), after.size() - 1);
        const auto j = std::min(i + 1, after.size() - 1);
        const float t = x - static_cast<float>(i);
        return after[i] * (1.0f - t) + after[j] * t;
      };
      float at = start;
      for (int iteration = 0; iteration < 4; ++iteration) {
        float num = 0.0f;
        float den = 0.0f;
        for (std::size_t i = from; i < to && i < before.size(); ++i) {
          const float a = before[i];
          const float x = static_cast<float>(i) + at;
          const float b = sample(x);
          const float slope = 0.5f * (sample(x + 1.0f) - sample(x - 1.0f));
          if (std::isnan(a) || std::isnan(b) || std::isnan(slope)) {
            continue;
          }
          num += slope * (a - b);
          den += slope * slope;
        }
        if (den <= std::numeric_limits<float>::epsilon()) {
          return start;
        }
        const float step = std::clamp(num / den, -0.5f, 0.5f);
        at = std::clamp(at + step, whole - 1.0f, whole + 1.0f);
        if (std::fabs(step) < 0.005f) {
          break;
        }
      }
      return at;
    }

    /// Where `refine` measures the shift of `before[from..to]`: its steps weigh each sample with
    /// its squared slope, so the place is those weights' mean, along the profile from its middle
    /// and across it as `across` has each sample. Nothing for a profile without slopes.
    std::optional<place_t> place_of(const std::vector<float> &before, const std::vector<float> &across, std::size_t from, std::size_t to) {
      const double middle = static_cast<double>(before.size()) * 0.5;
      double sums[5] = {0, 0, 0, 0, 0};
      const auto end = std::min(to, before.size() > 0 ? before.size() - 1 : 0);
      for (std::size_t i = std::max<std::size_t>(from, 1); i < end; ++i) {
        const float slope = before[i + 1] - before[i - 1];
        const float beside = i < across.size() ? across[i] : quiet_nan;
        if (std::isnan(slope) || std::isnan(beside)) {
          continue;
        }
        const double weight = static_cast<double>(slope) * static_cast<double>(slope);
        const double at = static_cast<double>(static_cast<float>(i) + 0.5f) - middle;
        const double side = static_cast<double>(beside);
        const double terms[5] = {1.0, at, at * at, side, at * side};
        for (int k = 0; k < 5; ++k) {
          sums[k] += weight * terms[k];
        }
      }
      if (!(sums[0] > static_cast<double>(std::numeric_limits<float>::epsilon()))) {
        return std::nullopt;
      }
      return place_t {
        static_cast<float>(sums[1] / sums[0]),
        static_cast<float>(sums[2] / sums[0]),
        static_cast<float>(sums[3] / sums[0]),
        static_cast<float>(sums[4] / sums[0]),
      };
    }

    /// The shift of `before[from..to]` within `after`, searched over -search..=search, by
    /// normalised correlation and refined to sub-pixel. Nothing for a flat cell, a weak or an
    /// ambiguous peak. `across` says where across `before` its samples' pixels lie.
    std::optional<shift_t> best_shift(const std::vector<float> &before, const std::vector<float> &across, const std::vector<float> &after, std::size_t from, std::size_t to, std::size_t search_pixels) {
      if (to <= from || to > before.size()) {
        return std::nullopt;
      }
      const auto len = to - from;
      std::vector<float> known;
      known.reserve(len);
      for (auto i = from; i < to; ++i) {
        if (!std::isnan(before[i])) {
          known.push_back(before[i]);
        }
      }
      if (len < 8 || known.size() < 8) {
        return std::nullopt;
      }
      float mean = 0.0f;
      for (const auto v : known) {
        mean += v;
      }
      mean /= static_cast<float>(known.size());
      float variance = 0.0f;
      for (const auto v : known) {
        variance += (v - mean) * (v - mean);
      }
      variance /= static_cast<float>(known.size());
      if (variance < min_variance) {
        return std::nullopt;
      }
      const auto search = static_cast<std::ptrdiff_t>(search_pixels);
      std::vector<std::optional<float>> scores;
      scores.reserve(static_cast<std::size_t>(2 * search + 1));
      for (std::ptrdiff_t s = -search; s <= search; ++s) {
        scores.push_back(correlation(before, after, from, to, s));
      }
      std::optional<std::size_t> best;
      float peak = 0.0f;
      for (std::size_t i = 0; i < scores.size(); ++i) {
        if (scores[i] && (!best || *scores[i] > peak)) {
          best = i;
          peak = *scores[i];
        }
      }
      if (!best || peak < min_correlation) {
        return std::nullopt;
      }
      float runner_up = -std::numeric_limits<float>::infinity();
      for (std::size_t i = 0; i < scores.size(); ++i) {
        const auto distance = i > *best ? i - *best : *best - i;
        if (distance > 2 && scores[i]) {
          runner_up = std::max(runner_up, *scores[i]);
        }
      }
      if (peak - runner_up < min_uniqueness) {
        return std::nullopt;
      }
      // A peak at the edge of the search is not a peak.
      if (*best == 0 || *best + 1 == scores.size()) {
        return std::nullopt;
      }
      if (!scores[*best - 1] || !scores[*best + 1]) {
        return std::nullopt;
      }
      const float l = *scores[*best - 1];
      const float r = *scores[*best + 1];
      const float curvature = l - 2.0f * peak + r;
      const float offset = curvature < 0.0f ? std::clamp(0.5f * (l - r) / curvature, -0.5f, 0.5f) : 0.0f;
      const float whole = static_cast<float>(static_cast<std::ptrdiff_t>(*best) - search);
      shift_t out;
      out.at = refine(before, after, from, to, whole + offset, whole);
      out.correlation = peak;
      out.place = place_of(before, across, from, to);
      return out;
    }

    /// How many grid cells stand still: their texture in `prev` where `scene` is at least
    /// still_share exactly the same in `cur`.
    std::size_t still_cells(const thumbnail_t &prev, const thumbnail_t &cur, const scene_t &scene, const std::array<std::size_t, grid_edge + 1> &x_edges, const std::array<std::size_t, grid_edge + 1> &y_edges) {
      const auto w = prev.width;
      const auto textured_at = [&](std::size_t x, std::size_t y) {
        const auto v = prev.luma[y * w + x];
        const auto right = prev.luma[y * w + std::min(x + 1, w - 1)];
        const auto below = prev.luma[std::min(y + 1, prev.height - 1) * w + x];
        return std::abs(static_cast<int>(v) - right) >= texture_step && std::abs(static_cast<int>(v) - below) >= texture_step;
      };
      std::size_t still = 0;
      for (std::size_t row = 0; row < grid_edge; ++row) {
        for (std::size_t column = 0; column < grid_edge; ++column) {
          std::size_t textured = 0;
          std::size_t unchanged = 0;
          for (auto y = y_edges[row]; y < y_edges[row + 1]; ++y) {
            for (auto x = x_edges[column]; x < x_edges[column + 1]; ++x) {
              if (scene(x, y) && textured_at(x, y)) {
                ++textured;
                unchanged += prev.luma[y * w + x] == cur.luma[y * w + x] ? 1 : 0;
              }
            }
          }
          if (textured >= min_texture && static_cast<float>(unchanged) >= static_cast<float>(textured) * still_share) {
            ++still;
          }
        }
      }
      return still;
    }

    /// The thumbnail at a place between its pixels; nothing outside it.
    std::optional<float> sample_at(const thumbnail_t &t, float x, float y) {
      if (x < 0.0f || y < 0.0f || x > static_cast<float>(t.width - 1) || y > static_cast<float>(t.height - 1)) {
        return std::nullopt;
      }
      const auto x0 = static_cast<std::size_t>(x);
      const auto y0 = static_cast<std::size_t>(y);
      const auto x1 = std::min(x0 + 1, t.width - 1);
      const auto y1 = std::min(y0 + 1, t.height - 1);
      const float fx = x - static_cast<float>(x0);
      const float fy = y - static_cast<float>(y0);
      const float top = t.at(x0, y0) * (1.0f - fx) + t.at(x1, y0) * fx;
      const float bottom = t.at(x0, y1) * (1.0f - fx) + t.at(x1, y1) * fx;
      return top * (1.0f - fy) + bottom * fy;
    }
  }  // namespace

  bool thumbnail_t::valid() const {
    return width >= min_edge && height >= min_edge && luma.size() == width * height;
  }

  motion_t motion_t::uniform(float dx, float dy, float confidence) {
    motion_t out;
    out.dx = dx;
    out.dy = dy;
    out.confidence = confidence;
    out.cells.fill(cell_shift_t {dx, dy, confidence, std::nullopt});
    return out;
  }

  std::array<std::pair<std::size_t, std::size_t>, grid_edge> cell_spans(std::size_t len) {
    const auto bounds = edges(len);
    std::array<std::pair<std::size_t, std::size_t>, grid_edge> out {};
    for (std::size_t i = 0; i < grid_edge; ++i) {
      out[i] = {bounds[i], bounds[i + 1]};
    }
    return out;
  }

  std::optional<motion_t> estimate(const thumbnail_t &prev, const thumbnail_t &cur, std::span<const std::uint8_t> hud) {
    if (!prev.valid() || !cur.valid() || prev.width != cur.width || prev.height != cur.height) {
      return std::nullopt;
    }
    const auto w = cur.width;
    const auto h = cur.height;
    const scene_t scene {hud.size() == w * h ? hud.data() : nullptr, w};
    const auto x_edges = edges(w);
    const auto y_edges = edges(h);
    const auto search_x = std::max<std::size_t>(static_cast<std::size_t>(static_cast<float>(w) * search_fraction), 2);
    const auto search_y = std::max<std::size_t>(static_cast<std::size_t>(static_cast<float>(h) * search_fraction), 2);

    // A picture whose texture (the HUD left out) is mostly unchanged stands still, whatever
    // moves in one corner of it.
    const auto still = still_cells(prev, cur, scene, x_edges, y_edges);
    if (still * 2 > grid_cells) {
      motion_t out;
      out.confidence = static_cast<float>(still) / static_cast<float>(grid_cells);
      return out;
    }

    // Vertical first: one row profile per column band, full height, correlated per row band.
    // Then horizontal: one column profile per row band, the current one taken that band's
    // vertical shift lower so a tilt does not blur it. Then vertical again, the current column
    // band taken that band's horizontal shift across, so a fast pan does not blur it.
    lines_t lines;
    std::array<std::vector<float>, grid_edge> before_rows;
    std::array<std::vector<float>, grid_edge> before_across;
    for (std::size_t band = 0; band < grid_edge; ++band) {
      profile_rows(prev, x_edges[band], x_edges[band + 1], 0, scene, lines, before_rows[band]);
      across_of(lines, before_across[band]);
    }
    using cell_row_t = std::array<std::optional<shift_t>, grid_edge>;
    std::vector<float> after;
    const auto vertical_band = [&](std::size_t band, std::ptrdiff_t column_shift) {
      profile_rows(cur, x_edges[band], x_edges[band + 1], column_shift, scene, lines, after);
      cell_row_t out {};
      for (std::size_t cell = 0; cell < grid_edge; ++cell) {
        out[cell] = best_shift(before_rows[band], before_across[band], after, y_edges[cell], y_edges[cell + 1], search_y);
      }
      return out;
    };
    std::array<cell_row_t, grid_edge> first {};
    for (std::size_t band = 0; band < grid_edge; ++band) {
      first[band] = vertical_band(band, 0);
    }
    std::array<cell_row_t, grid_edge> horizontal {};
    std::vector<float> before;
    std::vector<float> across;
    for (std::size_t cell = 0; cell < grid_edge; ++cell) {
      const auto y0 = y_edges[cell];
      const auto y1 = y_edges[cell + 1];
      std::vector<float> shifts;
      for (std::size_t band = 0; band < grid_edge; ++band) {
        if (first[band][cell]) {
          shifts.push_back(first[band][cell]->at);
        }
      }
      const auto shift_y = shifts.empty() ? std::ptrdiff_t {0} : static_cast<std::ptrdiff_t>(std::round(median(shifts)));
      profile_columns(prev, y0, y1, 0, scene, lines, before);
      across_of(lines, across);
      profile_columns(cur, y0, y1, shift_y, scene, lines, after);
      for (std::size_t band = 0; band < grid_edge; ++band) {
        horizontal[band][cell] = best_shift(before, across, after, x_edges[band], x_edges[band + 1], search_x);
      }
    }
    std::array<std::ptrdiff_t, grid_edge> column_shift {};
    for (std::size_t band = 0; band < grid_edge; ++band) {
      std::vector<float> shifts;
      for (const auto &shift : horizontal[band]) {
        if (shift) {
          shifts.push_back(shift->at);
        }
      }
      column_shift[band] = shifts.empty() ? std::ptrdiff_t {0} : static_cast<std::ptrdiff_t>(std::round(median(shifts)));
    }
    std::array<cell_row_t, grid_edge> vertical {};
    for (std::size_t band = 0; band < grid_edge; ++band) {
      vertical[band] = vertical_band(band, column_shift[band]);
    }

    struct found_t {
      float x;
      float y;
      float correlation;
    };
    std::vector<found_t> found;
    std::array<std::optional<cell_shift_t>, grid_cells> each {};
    for (std::size_t band = 0; band < grid_edge; ++band) {
      for (std::size_t cell = 0; cell < grid_edge; ++cell) {
        const auto &x = horizontal[band][cell];
        const auto &y = vertical[band][cell];
        if (x && y) {
          const float correlation = std::min(x->correlation, y->correlation);
          found.push_back({x->at, y->at, correlation});
          cell_shift_t shift {x->at, y->at, correlation, std::nullopt};
          if (x->place && y->place) {
            shift.place = std::array<place_t, 2> {*x->place, *y->place};
          }
          each[cell * grid_edge + band] = shift;
        }
      }
    }
    if (found.size() < 3) {
      return std::nullopt;
    }
    std::vector<float> xs;
    std::vector<float> ys;
    for (const auto &f : found) {
      xs.push_back(f.x);
      ys.push_back(f.y);
    }
    const float dx = median(xs);
    const float dy = median(ys);
    std::size_t agreeing = 0;
    float correlation_sum = 0.0f;
    for (const auto &f : found) {
      if (std::fabs(f.x - dx) <= agree_pixels && std::fabs(f.y - dy) <= agree_pixels) {
        ++agreeing;
        correlation_sum += f.correlation;
      }
    }
    if (agreeing < 3) {
      return std::nullopt;
    }
    const float mean_correlation = correlation_sum / static_cast<float>(agreeing);
    const float confidence = static_cast<float>(agreeing) / static_cast<float>(grid_cells) * mean_correlation;
    motion_t out;
    out.dx = dx;
    out.dy = dy;
    out.confidence = std::clamp(confidence, 0.0f, 1.0f);
    out.cells = each;
    return out;
  }

  bool still_t::observe(const thumbnail_t &prev, const thumbnail_t &cur, const motion_t &motion) {
    const auto w = cur.width;
    const auto h = cur.height;
    if (!prev.valid() || !cur.valid() || prev.width != w || prev.height != h) {
      return false;
    }
    if (size != std::pair<std::size_t, std::size_t> {w, h}) {
      size = {w, h};
      pixels.clear();
      pixels.reserve(prev.luma.size());
      for (const auto value : prev.luma) {
        pixels.emplace_back(value, 0.0f);
      }
      marks.assign(w * h, 0);
      marked = 0;
    }
    const auto x_edges = edges(w);
    const auto y_edges = edges(h);
    // A cell's pixels, and the margin beside an outer cell with it.
    const auto span = [](const std::array<std::size_t, grid_edge + 1> &bounds, std::size_t cell, std::size_t len) {
      const auto from = cell == 0 ? std::size_t {0} : bounds[cell];
      const auto to = cell + 1 == grid_edge ? len : bounds[cell + 1];
      return std::pair<std::size_t, std::size_t> {from, to};
    };
    bool changed = false;
    for (std::size_t row = 0; row < grid_edge; ++row) {
      for (std::size_t column = 0; column < grid_edge; ++column) {
        // The cell's own shift while it goes with the picture's: a lens moves a corner up to half
        // again as far as the median cell. A cell that is mostly HUD finds no shift, or the
        // HUD's, which is none.
        const float whole = std::hypot(motion.dx, motion.dy);
        float dx = motion.dx;
        float dy = motion.dy;
        if (const auto &cell = motion.cells[row * grid_edge + column]) {
          if (std::hypot(cell->dx - motion.dx, cell->dy - motion.dy) <= 0.5f + 0.6f * whole) {
            dx = cell->dx;
            dy = cell->dy;
          }
        }
        const bool moved = std::hypot(dx, dy) >= still_min_move;
        const auto [y_from, y_to] = span(y_edges, row, h);
        const auto [x_from, x_to] = span(x_edges, column, w);
        for (auto y = y_from; y < y_to; ++y) {
          for (auto x = x_from; x < x_to; ++x) {
            const auto at = y * w + x;
            auto &[was, should] = pixels[at];
            const bool stood = std::fabs(should) >= still_total;
            if (std::abs(static_cast<int>(was) - static_cast<int>(cur.luma[at])) > still_change) {
              was = cur.luma[at];
              should = 0.0f;
            } else if (moved) {
              if (const auto brought = sample_at(prev, static_cast<float>(x) - dx, static_cast<float>(y) - dy)) {
                const float step = *brought - static_cast<float>(prev.luma[at]);
                if (std::fabs(step) >= still_step) {
                  const float most = still_total * 0.25f;
                  should += std::clamp(step, -most, most);
                }
              }
            }
            changed |= stood != (std::fabs(should) >= still_total);
          }
        }
      }
    }
    if (changed) {
      std::fill(marks.begin(), marks.end(), std::uint8_t {0});
      marked = 0;
      for (std::size_t y = 0; y < h; ++y) {
        for (std::size_t x = 0; x < w; ++x) {
          if (std::fabs(pixels[y * w + x].second) >= still_total) {
            ++marked;
            for (auto row = y > 0 ? y - 1 : 0; row <= std::min(y + 1, h - 1); ++row) {
              const auto base = row * w;
              std::fill(marks.begin() + static_cast<std::ptrdiff_t>(base + (x > 0 ? x - 1 : 0)), marks.begin() + static_cast<std::ptrdiff_t>(base + std::min(x + 1, w - 1) + 1), std::uint8_t {1});
            }
          }
        }
      }
    }
    return changed;
  }

  std::span<const std::uint8_t> still_t::mask() const {
    if (marked == 0) {
      return {};
    }
    return {marks.data(), marks.size()};
  }

  void still_t::clear() {
    *this = still_t {};
  }
}  // namespace frame_warp
