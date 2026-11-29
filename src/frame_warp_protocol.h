/**
 * @file src/frame_warp_protocol.h
 * @brief Wire formats and the stick curve of Frame Warp (control messages 0x5543..0x5546).
 *
 * Frame Warp lets a client show a camera turn on its next display refresh: the host learns how far
 * the picture moves per mouse count and per second of stick, and tags each video frame with the
 * input it reflects; the client shifts each picture by the input that has not reached it yet.
 *
 * The formats follow Rubylight's and Nightjar's (https://github.com/RamazanKara/Rubylight, docs/frame-warp.md),
 * so a Scirocco host and a Zefiro client interoperate with their Rust counterparts. Integers are
 * little-endian and floats IEEE-754 binary32. Everything here is pure: no sockets, no GPU.
 */
#pragma once

// standard includes
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace frame_warp {
  /// Control message ids. They do not collide with the other extensions (0x5500-0x5507, 0x5510, 0x3000-0x3002).
  inline constexpr std::uint16_t request_message_type = 0x5543;  ///< Client to host: start or stop.
  inline constexpr std::uint16_t model_message_type = 0x5544;  ///< Host to client: how the picture moves.
  inline constexpr std::uint16_t tags_message_type = 0x5545;  ///< Host to client: the input each frame reflects.
  inline constexpr std::uint16_t mask_message_type = 0x5546;  ///< Host to client: the HUD that stays put.

  /// `FrameWarpVersion` of /serverinfo: the highest version of the document the host speaks.
  inline constexpr int serverinfo_version = 1;

  /// The RTSP DESCRIBE line that lists the ids; a client asks only when it finds all four.
  inline constexpr std::string_view sdp_attribute = "a=x-rl-control:0x5543,0x5544,0x5545,0x5546";

  inline constexpr std::size_t request_bytes = 8;
  inline constexpr std::size_t model_bytes = 52;
  inline constexpr std::size_t model_bytes_without_focal = 48;
  inline constexpr std::size_t tags_header_bytes = 4;
  inline constexpr std::size_t tag_bytes = 20;
  inline constexpr std::size_t max_tags = 4;
  inline constexpr std::size_t mask_header_bytes = 8;
  /// A mask message is at most this long; the host halves the mask until it fits.
  inline constexpr std::size_t max_mask_message_bytes = 48 * 1024;
  inline constexpr std::uint16_t max_mask_edge = 2048;

  /// `held_us` of a tag when no packet of the tracked controller had arrived.
  inline constexpr std::uint32_t held_none = 0xFFFFFFFFu;
  /// `controller` of a request when no controller turns the camera.
  inline constexpr std::uint8_t no_controller = 0xFF;

  inline constexpr float min_focal = 1.0f;
  inline constexpr float max_focal = 1000000.0f;
  inline constexpr float max_gain = 100000.0f;
  inline constexpr float max_shift = 65535.0f;
  inline constexpr std::array<float, 5> stick_exponents {1.0f, 1.5f, 2.0f, 2.5f, 3.0f};

  /// Request flag bit 0: the client draws the picture through the lens.
  inline constexpr std::uint8_t request_flag_lens = 0x01;
  /// Model flags.
  inline constexpr std::uint8_t model_flag_mouse_locked = 0x01;
  inline constexpr std::uint8_t model_flag_stick_locked = 0x02;

  /**
   * @brief The client's request (0x5543, 8 bytes).
   */
  struct request_t {
    bool enabled = false;
    /// The input-stream controller number whose right stick turns the camera.
    std::optional<std::uint8_t> controller;
    /// The client draws the lens: it may be sent a focal length.
    bool lens = false;
    /// The widest HUD mask the client takes; 0 for none.
    std::uint16_t mask_max_width = 0;

    bool operator==(const request_t &) const = default;
  };

  /**
   * @brief Decode a request. Bytes after offset 8 are ignored and a version above 1 is read as version 1.
   * @return Nothing for a version 0, an enable flag above 1, a controller that is neither 0..15 nor 0xFF, or a short message.
   */
  std::optional<request_t> decode_request(std::string_view payload);

  /// The request's 8 bytes, as a client sends it.
  std::array<std::uint8_t, request_bytes> encode_request(const request_t &request);

  /**
   * @brief How a camera turn moves the picture (0x5544).
   */
  struct model_t {
    std::uint16_t generation = 0;
    bool mouse_locked = false;
    bool stick_locked = false;
    /// The encoded stream's size, which the gains and shifts are in.
    std::uint16_t picture_width = 0;
    std::uint16_t picture_height = 0;
    /// Picture pixels per mouse count.
    std::array<float, 2> mouse_gain {};
    /// Picture pixels per second of full deflection after the curve.
    std::array<float, 2> stick_gain {};
    float stick_deadzone = 0.0f;
    float stick_exponent = 1.0f;
    std::array<float, 2> max_offset {};
    std::uint32_t lag_us = 0;
    float confidence = 0.0f;
    /// The camera's focal length in picture pixels; 0 for a picture that moves alike everywhere.
    float focal = 0.0f;

    bool locked() const {
      return mouse_locked || stick_locked;
    }

    bool operator==(const model_t &) const = default;
  };

  /**
   * @brief The 52 bytes of a model, or nothing when a value breaks the rules the client checks.
   */
  std::optional<std::array<std::uint8_t, model_bytes>> encode_model(const model_t &model);

  /**
   * @brief Decode a model of 48 or 52 bytes (no lens in the older); for tests and tools.
   */
  std::optional<model_t> decode_model(std::string_view payload);

  /**
   * @brief The input one frame reflects (a tag of 0x5545).
   */
  struct tag_t {
    std::uint32_t frame = 0;
    /// The running sums of the relative mouse motion received, modulo 2^32.
    std::int32_t mouse_x = 0;
    std::int32_t mouse_y = 0;
    /// Packets received from the tracked controller by then.
    std::uint32_t controller_seq = 0;
    /// How long the last of them had been held, or held_none.
    std::uint32_t controller_held_us = held_none;

    bool operator==(const tag_t &) const = default;
  };

  /**
   * @brief A tags message: the newest frame's tag and up to three before it, oldest first.
   * @return Nothing for no tag or more than max_tags.
   */
  std::optional<std::vector<std::uint8_t>> encode_tags(std::uint16_t model_generation, const std::vector<tag_t> &tags);

  /// A decoded tags message; for tests and tools.
  struct tags_t {
    std::uint16_t model_generation = 0;
    std::vector<tag_t> tags;
  };
  std::optional<tags_t> decode_tags(std::string_view payload);

  /**
   * @brief A grid of HUD cells, one bit each: a set cell stays unshifted.
   */
  struct mask_t {
    std::uint16_t generation = 0;
    std::uint16_t width = 0;
    std::uint16_t height = 0;
    /// `height` rows of `stride(width)` words, bit i of word w being column 32 * w + i.
    std::vector<std::uint32_t> words;

    mask_t() = default;
    mask_t(std::uint16_t generation, std::uint16_t width, std::uint16_t height);

    static std::size_t stride(std::uint16_t width) {
      return (static_cast<std::size_t>(width) + 31) / 32;
    }

    bool get(std::uint16_t x, std::uint16_t y) const;
    void set(std::uint16_t x, std::uint16_t y, bool value);
    std::size_t count() const;
    bool is_clear() const;

    /// Half the size, rounded up: a cell is set when any of the four it covers is.
    mask_t halved() const;

    /// The message: runs of LEB128 lengths, alternating clear and set, starting clear. Nothing when it is longer than max_mask_message_bytes.
    std::optional<std::vector<std::uint8_t>> encode() const;

    /// Decode a mask message; for tests and tools.
    static std::optional<mask_t> decode(std::string_view payload);

    bool operator==(const mask_t &) const = default;
  };

  /**
   * @brief The camera stick after the curve, as the client and the host both compute it.
   * @param x The stick's x as the input stream has it, -32768..32767.
   * @param y The stick's y, up positive.
   * @return A vector of length at most 1.
   */
  std::array<float, 2> stick_curve(std::int16_t x, std::int16_t y, float deadzone, float exponent);
}  // namespace frame_warp
