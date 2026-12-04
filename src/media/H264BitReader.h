#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace container::video::detail {

// Reads H.264 RBSP prefixes without copying or unescaping the complete NAL unit.
class H264BitReader {
 public:
  explicit H264BitReader(std::span<const uint8_t> bytes) noexcept : bytes_(bytes) {}

  [[nodiscard]] std::optional<uint32_t> read() noexcept {
    unsigned leadingZeros{};
    for (auto value = bit(); value != 1; value = bit())
      if (value < 0 || ++leadingZeros > 31) return std::nullopt;
    uint32_t tail{};
    for (unsigned index = 0; index < leadingZeros; ++index) {
      const auto value = bit();
      if (value < 0) return std::nullopt;
      tail = (tail << 1) | static_cast<uint32_t>(value);
    }
    return (uint32_t{1} << leadingZeros) - 1 + tail;
  }

  [[nodiscard]] bool skip(unsigned count) noexcept {
    for (unsigned index = 0; index < count; ++index)
      if (bit() < 0) return false;
    return true;
  }

 private:
  int bit() noexcept {
    if (!bitsLeft_) {
      if (cursor_ == bytes_.size()) return -1;
      if (zeroBytes_ == 2 && bytes_[cursor_] == 3) {
        ++cursor_;
        zeroBytes_ = 0;
        if (cursor_ == bytes_.size()) return -1;
      }
      byte_ = bytes_[cursor_++];
      zeroBytes_ = byte_ == 0 ? zeroBytes_ + 1 : 0;
      bitsLeft_ = 8;
    }
    return (byte_ >> --bitsLeft_) & 1;
  }

  std::span<const uint8_t> bytes_;
  std::size_t cursor_{};
  unsigned byte_{}, bitsLeft_{}, zeroBytes_{};
};

} // namespace container::video::detail
