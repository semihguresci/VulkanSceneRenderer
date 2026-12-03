#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace container::video::detail {

class AnnexBNals {
 public:
  explicit AnnexBNals(std::span<const uint8_t> bytes) noexcept : bytes_(bytes), cursor_(startCode(0)) {}

  [[nodiscard]] std::span<const uint8_t> next() noexcept {
    while (cursor_ < bytes_.size()) {
      const auto begin = cursor_ + 3;
      cursor_ = startCode(begin);
      auto end = cursor_;
      while (end > begin && bytes_[end - 1] == 0) --end;
      if (end != begin) return bytes_.subspan(begin, end - begin);
    }
    return {};
  }

 private:
  [[nodiscard]] std::size_t startCode(std::size_t begin) const noexcept {
    for (auto index = begin; index + 2 < bytes_.size(); ++index) {
      if (bytes_[index] == 0 && bytes_[index + 1] == 0 && bytes_[index + 2] == 1) return index;
    }
    return bytes_.size();
  }

  std::span<const uint8_t> bytes_;
  std::size_t cursor_;
};

inline bool startsWithAnnexB(std::span<const uint8_t> bytes) noexcept {
  return bytes.size() > 3 && bytes[0] == 0 && bytes[1] == 0 &&
      (bytes[2] == 1 || (bytes.size() > 4 && bytes[2] == 0 && bytes[3] == 1));
}

} // namespace container::video::detail
