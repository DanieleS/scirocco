/**
 * @file src/frame_warp_motion.h
 * @brief How far a picture's content moved between two captures, from small luma thumbnails.
 *
 * The camera turns the whole scene, so the estimate works on intensity profiles: for a band of
 * rows, the mean of each column (and for a band of columns, the mean of each row), each line less
 * its slow trend. A shift of the profile is a shift of the content. The thumbnail is split into a
 * 3 by 3 grid; each cell finds its own shift by normalised correlation, refined to a tenth of a
 * pixel, and the median of the cells that found one clearly is the picture's. Cells that disagree
 * (the HUD, a character crossing) do not move the median. The estimate only teaches the model:
 * nothing on screen depends on one frame's estimate.
 *
 * Follows Rubylight's rust/core/src/frame_warp/motion.rs (https://github.com/RamazanKara/Rubylight).
 */
#pragma once

// standard includes
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace frame_warp {
  /// The thumbnail's width, as the GPU makes it.
  inline constexpr std::size_t thumbnail_width = 256;
  inline constexpr std::size_t grid_edge = 3;
  /// Cells in the grid.
  inline constexpr std::size_t grid_cells = grid_edge * grid_edge;

  /// A capture's luma, downscaled, as the GPU returns it.
  struct thumbnail_t {
    std::size_t width = 0;
    std::size_t height = 0;
    /// `width * height` bytes, rows top to bottom.
    std::vector<std::uint8_t> luma;
    /// The capture's time, microseconds on the session's clock.
    std::uint64_t at_us = 0;

    float at(std::size_t x, std::size_t y) const {
      return static_cast<float>(luma[y * width + x]);
    }

    bool valid() const;
  };

  /// Where one of a cell's shifts was measured, in thumbnail pixels from the thumbnail's centre.
  /// A profile is followed by its slopes, each weighing in with its square, so a cell that is half
  /// sky moves as its textured half does, a picture stretched toward its edge by a lens as the
  /// less stretched part of the cell, and a cell half under a HUD as the half beside it.
  struct place_t {
    /// The slopes' mean place along the shift's axis, and its mean square.
    float along = 0;
    float squared = 0;
    /// The mean place, across that axis, of the pixels behind the slopes, and the mean of the two places' product.
    float across = 0;
    float cross = 0;
  };

  /// One grid cell's shift, in thumbnail pixels.
  struct cell_shift_t {
    float dx = 0;
    float dy = 0;
    float correlation = 0;
    /// Where `dx` and where `dy` were measured; nothing for the whole cell alike.
    std::optional<std::array<place_t, 2>> place;
  };

  /// The content's shift from one thumbnail to the next, in thumbnail pixels (x right, y down).
  struct motion_t {
    float dx = 0;
    float dy = 0;
    /// 0 to 1: how many cells agree with the median, and how clearly they found it.
    float confidence = 0;
    /// Each grid cell's own shift where it found one clearly, rows top to bottom and columns left
    /// to right. A camera turn moves a perspective picture's edges farther than its centre,
    /// which the cells show and the median hides (frame_warp_lens.h).
    std::array<std::optional<cell_shift_t>, grid_cells> cells {};

    /// A shift every cell shares, as a flat picture's is.
    static motion_t uniform(float dx, float dy, float confidence);
  };

  /// The grid's cells along an edge of `len` thumbnail pixels: each cell's first pixel and the one past its last.
  std::array<std::pair<std::size_t, std::size_t>, grid_edge> cell_spans(std::size_t len);

  /**
   * @brief The content's shift from `prev` to `cur`.
   * @param hud Thumbnail pixels to leave out (one byte each, row by row, the thumbnail's size): a
   *        HUD stays where it is, and a wide bar's rows left in would pull every vertical shift
   *        toward 0. Ignored when its size does not match.
   * @return Nothing when the thumbnails differ in size or too few cells find a clear shift.
   */
  std::optional<motion_t> estimate(const thumbnail_t &prev, const thumbnail_t &cur, std::span<const std::uint8_t> hud = {});

  /**
   * @brief What stands still in a picture that moves: a HUD's frames, bars and letters, down to the thumbnail's pixel.
   * @details The host's HUD mask is what the client holds still, so it takes only cells that are
   *          HUD all over and textured, and leaves out a HUD's rim and its plain parts; and a client
   *          may want none. Left in the measurement, a minimap's frame or a health bar's edge in a
   *          corner cell holds that cell's shift back, and the corners are where a lens shows most.
   *
   *          A pixel is told by what the moves should have done to it: each brings it what its
   *          cell's shift says lay that far away, and what that would change it by adds up, one way
   *          or the other, for as long as the pixel stays what it was. One that should have changed
   *          by 24 luma codes and has not stands still, until it changes. A pixel the moves bring
   *          more of the same (a sky, a horizon while the camera pans, the middle of a plain panel)
   *          is not told and not marked.
   */
  class still_t {
  public:
    /// Takes the move `motion` from `prev` to `cur`. Returns whether the mask changed.
    bool observe(const thumbnail_t &prev, const thumbnail_t &cur, const motion_t &motion);

    /// Per thumbnail pixel, row by row, whether it stands still (or a neighbour does); empty while none does.
    std::span<const std::uint8_t> mask() const;

    /// Forgets what stood still.
    void clear();

  private:
    std::pair<std::size_t, std::size_t> size {};
    /// Per pixel: what it was when it last changed, and what the moves since should have changed it by.
    std::vector<std::pair<std::uint8_t, float>> pixels;
    std::vector<std::uint8_t> marks;
    std::size_t marked = 0;
  };
}  // namespace frame_warp
