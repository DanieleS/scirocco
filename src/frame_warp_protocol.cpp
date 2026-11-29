/**
 * @file src/frame_warp_protocol.cpp
 * @brief Wire formats and the stick curve of Frame Warp.
 */
#include "frame_warp_protocol.h"

// standard includes
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace frame_warp {
  namespace {
    void put_u16(std::vector<std::uint8_t> &out, std::uint16_t value) {
      out.push_back(static_cast<std::uint8_t>(value & 0xFF));
      out.push_back(static_cast<std::uint8_t>(value >> 8));
    }

    void put_u32(std::vector<std::uint8_t> &out, std::uint32_t value) {
      for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFF));
      }
    }

    void write_u16(std::uint8_t *at, std::uint16_t value) {
      at[0] = static_cast<std::uint8_t>(value & 0xFF);
      at[1] = static_cast<std::uint8_t>(value >> 8);
    }

    void write_u32(std::uint8_t *at, std::uint32_t value) {
      for (int i = 0; i < 4; ++i) {
        at[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFF);
      }
    }

    void write_f32(std::uint8_t *at, float value) {
      write_u32(at, std::bit_cast<std::uint32_t>(value));
    }

    std::uint16_t read_u16(const std::uint8_t *at) {
      return static_cast<std::uint16_t>(at[0] | (at[1] << 8));
    }

    std::uint32_t read_u32(const std::uint8_t *at) {
      return static_cast<std::uint32_t>(at[0]) | (static_cast<std::uint32_t>(at[1]) << 8) |
             (static_cast<std::uint32_t>(at[2]) << 16) | (static_cast<std::uint32_t>(at[3]) << 24);
    }

    float read_f32(const std::uint8_t *at) {
      return std::bit_cast<float>(read_u32(at));
    }

    const std::uint8_t *bytes_of(std::string_view payload) {
      return reinterpret_cast<const std::uint8_t *>(payload.data());
    }

    bool gain_ok(float value) {
      return std::isfinite(value) && std::fabs(value) <= max_gain;
    }

    bool range_ok(float value, float low, float high) {
      return std::isfinite(value) && value >= low && value <= high;
    }

    bool exponent_ok(float value) {
      return std::find(stick_exponents.begin(), stick_exponents.end(), value) != stick_exponents.end();
    }

    bool focal_ok(float value) {
      return std::isfinite(value) && (value == 0.0f || (value >= min_focal && value <= max_focal));
    }

    void put_run(std::vector<std::uint8_t> &out, std::uint32_t run) {
      do {
        auto byte = static_cast<std::uint8_t>(run & 0x7F);
        run >>= 7;
        if (run != 0) {
          byte |= 0x80;
        }
        out.push_back(byte);
      } while (run != 0);
    }
  }  // namespace

  std::optional<request_t> decode_request(std::string_view payload) {
    if (payload.size() < request_bytes) {
      return std::nullopt;
    }
    const auto *data = bytes_of(payload);
    // Version 0 is dropped; a later version is read with this layout, which its first 8 bytes keep.
    if (data[0] == 0 || data[1] > 1) {
      return std::nullopt;
    }
    const auto controller = data[2];
    if (controller > 15 && controller != no_controller) {
      return std::nullopt;
    }
    request_t request;
    request.enabled = data[1] == 1;
    if (controller != no_controller) {
      request.controller = controller;
    }
    request.lens = (data[3] & request_flag_lens) != 0;
    request.mask_max_width = std::min(read_u16(data + 4), max_mask_edge);
    return request;
  }

  std::array<std::uint8_t, request_bytes> encode_request(const request_t &request) {
    std::array<std::uint8_t, request_bytes> out {};
    out[0] = 1;
    out[1] = request.enabled ? 1 : 0;
    out[2] = request.controller.value_or(no_controller);
    out[3] = request.lens ? request_flag_lens : 0;
    write_u16(out.data() + 4, request.mask_max_width);
    return out;
  }

  std::optional<std::array<std::uint8_t, model_bytes>> encode_model(const model_t &model) {
    if (model.picture_width == 0 || model.picture_height == 0 ||
        !gain_ok(model.mouse_gain[0]) || !gain_ok(model.mouse_gain[1]) ||
        !gain_ok(model.stick_gain[0]) || !gain_ok(model.stick_gain[1]) ||
        !range_ok(model.stick_deadzone, 0.0f, 0.5f) || !exponent_ok(model.stick_exponent) ||
        !range_ok(model.max_offset[0], 0.0f, max_shift) || !range_ok(model.max_offset[1], 0.0f, max_shift) ||
        !range_ok(model.confidence, 0.0f, 1.0f) || !focal_ok(model.focal)) {
      return std::nullopt;
    }
    std::array<std::uint8_t, model_bytes> out {};
    out[0] = 1;
    out[1] = static_cast<std::uint8_t>((model.mouse_locked ? model_flag_mouse_locked : 0) | (model.stick_locked ? model_flag_stick_locked : 0));
    write_u16(&out[2], model.generation);
    write_u16(&out[4], model.picture_width);
    write_u16(&out[6], model.picture_height);
    write_f32(&out[8], model.mouse_gain[0]);
    write_f32(&out[12], model.mouse_gain[1]);
    write_f32(&out[16], model.stick_gain[0]);
    write_f32(&out[20], model.stick_gain[1]);
    write_f32(&out[24], model.stick_deadzone);
    write_f32(&out[28], model.stick_exponent);
    write_f32(&out[32], model.max_offset[0]);
    write_f32(&out[36], model.max_offset[1]);
    write_u32(&out[40], model.lag_us);
    write_f32(&out[44], model.confidence);
    write_f32(&out[48], model.focal);
    return out;
  }

  std::optional<model_t> decode_model(std::string_view payload) {
    if (payload.size() < model_bytes_without_focal) {
      return std::nullopt;
    }
    const auto *data = bytes_of(payload);
    if (data[0] != 1) {
      return std::nullopt;
    }
    model_t model;
    model.mouse_locked = (data[1] & model_flag_mouse_locked) != 0;
    model.stick_locked = (data[1] & model_flag_stick_locked) != 0;
    model.generation = read_u16(data + 2);
    model.picture_width = read_u16(data + 4);
    model.picture_height = read_u16(data + 6);
    model.mouse_gain = {read_f32(data + 8), read_f32(data + 12)};
    model.stick_gain = {read_f32(data + 16), read_f32(data + 20)};
    model.stick_deadzone = read_f32(data + 24);
    model.stick_exponent = read_f32(data + 28);
    model.max_offset = {read_f32(data + 32), read_f32(data + 36)};
    model.lag_us = read_u32(data + 40);
    model.confidence = read_f32(data + 44);
    if (payload.size() >= model_bytes) {
      model.focal = read_f32(data + 48);
    }
    if (model.picture_width == 0 || model.picture_height == 0 ||
        !gain_ok(model.mouse_gain[0]) || !gain_ok(model.mouse_gain[1]) ||
        !gain_ok(model.stick_gain[0]) || !gain_ok(model.stick_gain[1]) ||
        !range_ok(model.stick_deadzone, 0.0f, 0.5f) || !exponent_ok(model.stick_exponent) ||
        !range_ok(model.max_offset[0], 0.0f, max_shift) || !range_ok(model.max_offset[1], 0.0f, max_shift) ||
        !range_ok(model.confidence, 0.0f, 1.0f) || !focal_ok(model.focal)) {
      return std::nullopt;
    }
    return model;
  }

  std::optional<std::vector<std::uint8_t>> encode_tags(std::uint16_t model_generation, const std::vector<tag_t> &tags) {
    if (tags.empty() || tags.size() > max_tags) {
      return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    out.reserve(tags_header_bytes + tag_bytes * tags.size());
    out.push_back(1);
    out.push_back(static_cast<std::uint8_t>(tags.size()));
    put_u16(out, model_generation);
    for (const auto &tag : tags) {
      put_u32(out, tag.frame);
      put_u32(out, static_cast<std::uint32_t>(tag.mouse_x));
      put_u32(out, static_cast<std::uint32_t>(tag.mouse_y));
      put_u32(out, tag.controller_seq);
      put_u32(out, tag.controller_held_us);
    }
    return out;
  }

  std::optional<tags_t> decode_tags(std::string_view payload) {
    if (payload.size() < tags_header_bytes) {
      return std::nullopt;
    }
    const auto *data = bytes_of(payload);
    const std::size_t count = data[1];
    if (data[0] != 1 || count < 1 || count > max_tags || payload.size() < tags_header_bytes + tag_bytes * count) {
      return std::nullopt;
    }
    tags_t out;
    out.model_generation = read_u16(data + 2);
    for (std::size_t i = 0; i < count; ++i) {
      const auto *at = data + tags_header_bytes + tag_bytes * i;
      out.tags.push_back({
        read_u32(at),
        static_cast<std::int32_t>(read_u32(at + 4)),
        static_cast<std::int32_t>(read_u32(at + 8)),
        read_u32(at + 12),
        read_u32(at + 16),
      });
    }
    return out;
  }

  mask_t::mask_t(std::uint16_t generation_, std::uint16_t width_, std::uint16_t height_):
      generation {generation_},
      width {width_},
      height {height_},
      words(stride(width_) * height_, 0u) {
  }

  bool mask_t::get(std::uint16_t x, std::uint16_t y) const {
    if (x >= width || y >= height) {
      return false;
    }
    return (words[static_cast<std::size_t>(y) * stride(width) + x / 32] >> (x % 32)) & 1u;
  }

  void mask_t::set(std::uint16_t x, std::uint16_t y, bool value) {
    if (x >= width || y >= height) {
      return;
    }
    auto &word = words[static_cast<std::size_t>(y) * stride(width) + x / 32];
    const std::uint32_t bit = 1u << (x % 32);
    word = value ? (word | bit) : (word & ~bit);
  }

  std::size_t mask_t::count() const {
    std::size_t total = 0;
    for (const auto word : words) {
      total += static_cast<std::size_t>(std::popcount(word));
    }
    return total;
  }

  bool mask_t::is_clear() const {
    return std::all_of(words.begin(), words.end(), [](std::uint32_t word) {
      return word == 0;
    });
  }

  mask_t mask_t::halved() const {
    const auto half_width = static_cast<std::uint16_t>((width + 1) / 2);
    const auto half_height = static_cast<std::uint16_t>((height + 1) / 2);
    mask_t out {generation, half_width, half_height};
    for (std::uint16_t y = 0; y < height; ++y) {
      for (std::uint16_t x = 0; x < width; ++x) {
        if (get(x, y)) {
          out.set(x / 2, y / 2, true);
        }
      }
    }
    return out;
  }

  std::optional<std::vector<std::uint8_t>> mask_t::encode() const {
    std::vector<std::uint8_t> out;
    out.push_back(1);
    if (width == 0 || height == 0) {
      out.push_back(0);
      put_u16(out, generation);
      put_u16(out, 0);
      put_u16(out, 0);
      return out;
    }
    if (width > max_mask_edge || height > max_mask_edge) {
      return std::nullopt;
    }
    out.push_back(1);
    put_u16(out, generation);
    put_u16(out, width);
    put_u16(out, height);
    for (std::uint16_t y = 0; y < height; ++y) {
      std::uint32_t x = 0;
      bool set = false;
      while (x < width) {
        std::uint32_t run = 0;
        while (x + run < width && get(static_cast<std::uint16_t>(x + run), y) == set) {
          ++run;
        }
        // Only a row's first run is ever empty: a row that starts set begins with a zero.
        put_run(out, run);
        x += run;
        set = !set;
      }
      if (out.size() > max_mask_message_bytes) {
        return std::nullopt;
      }
    }
    return out;
  }

  std::optional<mask_t> mask_t::decode(std::string_view payload) {
    if (payload.size() < mask_header_bytes) {
      return std::nullopt;
    }
    const auto *data = bytes_of(payload);
    if (data[0] != 1) {
      return std::nullopt;
    }
    const auto kind = data[1];
    const auto generation = read_u16(data + 2);
    const auto width = read_u16(data + 4);
    const auto height = read_u16(data + 6);
    if (kind == 0) {
      if (width != 0 || height != 0) {
        return std::nullopt;
      }
      return mask_t {generation, 0, 0};
    }
    if (kind != 1 || width == 0 || height == 0 || width > max_mask_edge || height > max_mask_edge) {
      return std::nullopt;
    }
    mask_t out {generation, width, height};
    std::size_t at = mask_header_bytes;
    for (std::uint16_t y = 0; y < height; ++y) {
      std::uint32_t x = 0;
      bool set = false;
      bool first = true;
      while (x < width) {
        std::uint32_t run = 0;
        bool ended = false;
        for (int shift = 0; shift < 21 && !ended; shift += 7) {
          if (at >= payload.size()) {
            return std::nullopt;
          }
          const auto byte = data[at++];
          run |= static_cast<std::uint32_t>(byte & 0x7F) << shift;
          ended = (byte & 0x80) == 0;
        }
        if (!ended || (run == 0 && !first) || run > width - x) {
          return std::nullopt;
        }
        if (set) {
          for (std::uint32_t i = x; i < x + run; ++i) {
            out.set(static_cast<std::uint16_t>(i), y, true);
          }
        }
        x += run;
        set = !set;
        first = false;
      }
    }
    return out;
  }

  std::array<float, 2> stick_curve(std::int16_t x, std::int16_t y, float deadzone, float exponent) {
    const float vx = std::clamp(static_cast<float>(x) / 32767.0f, -1.0f, 1.0f);
    const float vy = std::clamp(static_cast<float>(y) / 32767.0f, -1.0f, 1.0f);
    const float r = std::sqrt(vx * vx + vy * vy);
    if (r <= deadzone || r <= 0.0f) {
      return {0.0f, 0.0f};
    }
    const float s = std::min((r - deadzone) / (1.0f - deadzone), 1.0f);
    const float scale = std::pow(s, exponent) / r;
    return {vx * scale, vy * scale};
  }
}  // namespace frame_warp
