#pragma once

#include "H264AnnexB.h"
#include "H264BitReader.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace container::video::detail {

struct H264PictureParameters {
  std::shared_ptr<const std::vector<uint8_t>> sps;
  std::shared_ptr<const std::vector<uint8_t>> pps;

  bool operator==(const H264PictureParameters&) const = default;
};

inline void appendH264ParameterNal(std::vector<uint8_t>& annexB, std::span<const uint8_t> nal) {
  annexB.insert(annexB.end(), {0, 0, 0, 1});
  annexB.insert(annexB.end(), nal.begin(), nal.end());
}

[[nodiscard]] inline std::vector<uint8_t> annexBParameterPair(const H264PictureParameters& parameters) {
  std::vector<uint8_t> annexB;
  if (!parameters.sps || !parameters.pps) return annexB;
  annexB.reserve(parameters.sps->size() + parameters.pps->size() + 8);
  appendH264ParameterNal(annexB, *parameters.sps);
  appendH264ParameterNal(annexB, *parameters.pps);
  return annexB;
}

class H264ParameterSets {
 public:
  struct AccessUnit {
    std::optional<H264PictureParameters> active;
    bool idr{};
    bool picture{};
  };

  void ingest(std::span<const uint8_t> annexB) {
    AnnexBNals nals(annexB);
    for (auto nal = nals.next(); !nal.empty(); nal = nals.next())
      if (!(nal.front() & 0x80)) ingestParameterNal(nal, nal.front() & 31);
  }

  [[nodiscard]] AccessUnit ingestAccessUnit(std::span<const uint8_t> annexB) {
    AnnexBNals nals(annexB);
    AccessUnit result;
    for (auto nal = nals.next(); !nal.empty(); nal = nals.next()) {
      if (nal.front() & 0x80) continue;
      const auto type = nal.front() & 31;
      if (type == 7 || type == 8) {
        ingestParameterNal(nal, type);
      } else if (!result.picture && (type == 1 || type == 2 || type == 5)) {
        result.picture = true;
        result.idr = type == 5;
        H264BitReader prefix(nal.subspan(1));
        const auto firstMb = prefix.read();
        const auto sliceType = prefix.read();
        const auto ppsId = prefix.read();
        if (firstMb && sliceType && *sliceType <= 9 && ppsId && *ppsId < pps_.size() && pps_[*ppsId])
          result.active = pps_[*ppsId]->parameters;
      }
    }
    return result;
  }

  [[nodiscard]] std::shared_ptr<const std::vector<uint8_t>> decoderSeed() const {
    if (cachedSeed_) return cachedSeed_;
    auto seed = std::make_shared<std::vector<uint8_t>>();
    std::array<const Bytes*, maxSpsCount> emittedSps{};

    // Each PPS binds the SPS generation available when the PPS arrives.
    // Reproduce those bindings before restoring the newest SPS definitions.
    for (const auto& bound : pps_) {
      if (!bound) continue;
      const auto& parameters = bound->parameters;
      auto& emitted = emittedSps[bound->spsId];
      if (emitted != parameters.sps.get()) {
        appendH264ParameterNal(*seed, *parameters.sps);
        emitted = parameters.sps.get();
      }
      appendH264ParameterNal(*seed, *parameters.pps);
    }
    for (std::size_t id = 0; id < sps_.size(); ++id)
      if (sps_[id] && emittedSps[id] != sps_[id].get()) appendH264ParameterNal(*seed, *sps_[id]);

    cachedSeed_ = seed;
    return cachedSeed_;
  }

 private:
  static constexpr std::size_t maxSpsCount = 32;
  static constexpr std::size_t maxPpsCount = 256;
  static constexpr std::size_t maxNalBytes = 4096;
  using Bytes = std::vector<uint8_t>;
  using Blob = std::shared_ptr<const Bytes>;

  struct BoundPps {
    H264PictureParameters parameters;
    uint32_t spsId;
  };

  static bool equalNal(const Blob& stored, std::span<const uint8_t> nal) noexcept {
    return stored && std::equal(stored->begin(), stored->end(), nal.begin(), nal.end());
  }

  void ingestParameterNal(std::span<const uint8_t> nal, int type) {
    if (type == 7) {
      updateSps(nal);
    } else if (type == 8) {
      updatePps(nal);
    }
  }

  void updateSps(std::span<const uint8_t> nal) {
    H264BitReader prefix(nal.subspan(1));
    if (!prefix.skip(24)) return;
    const auto id = prefix.read();
    if (!id || *id >= sps_.size()) return;

    auto& current = sps_[*id];
    if (nal.size() > maxNalBytes) {
      unavailableSps_.set(*id);
      // Replaying an older PPS would also load its SPS as the latest
      // definition of this ID. Discard these bindings together at the limit.
      for (auto& bound : pps_)
        if (bound && bound->spsId == *id) clearPps(bound);
      if (current) {
        current.reset();
        cachedSeed_.reset();
      }
    } else if (!equalNal(current, nal)) {
      current = std::make_shared<const Bytes>(nal.begin(), nal.end());
      unavailableSps_.reset(*id);
      cachedSeed_.reset();
    }
  }

  void updatePps(std::span<const uint8_t> nal) {
    H264BitReader prefix(nal.subspan(1));
    const auto id = prefix.read();
    if (!id || *id >= pps_.size()) return;

    auto& current = pps_[*id];
    if (nal.size() > maxNalBytes) {
      clearPps(current);
      return;
    }
    const auto spsId = prefix.read();
    if (!spsId || *spsId >= sps_.size()) return;
    if (unavailableSps_.test(*spsId)) {
      clearPps(current);
      return;
    }
    const auto& sps = sps_[*spsId];
    if (!sps) return;

    Blob pps;
    if (current && equalNal(current->parameters.pps, nal)) {
      if (current->parameters.sps == sps) return;
      pps = current->parameters.pps;
    } else {
      pps = std::make_shared<const Bytes>(nal.begin(), nal.end());
    }
    current = BoundPps{{sps, pps}, *spsId};
    cachedSeed_.reset();
  }

  void clearPps(std::optional<BoundPps>& current) noexcept {
    if (!current) return;
    current.reset();
    cachedSeed_.reset();
  }

  std::array<Blob, maxSpsCount> sps_{};
  std::array<std::optional<BoundPps>, maxPpsCount> pps_{};
  std::bitset<maxSpsCount> unavailableSps_{};
  mutable Blob cachedSeed_;
};

} // namespace container::video::detail
