#pragma once

#include <Container/common/CommonMath.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace container::scene {

// Node indices are stable for the lifetime of a single content-bearing
// REPLACE tree. Bounds and geometric error are in the same site-local units.
struct GaussianTileNode {
  glm::dvec3 boundsMin{};
  glm::dvec3 boundsMax{};
  double geometricError{};
  uint64_t gpuBytes{};
  uint64_t encodedBytes{};
  std::vector<uint32_t> children;
};

struct GaussianTileView {
  // The camera view composed with the site-to-world positive similarity.
  glm::dmat4 viewFromSite{1.0};
  glm::dmat4 projection{1.0};
  glm::uvec2 viewport{};
  double pixelError{2.0};
  bool visible{true};
};

struct GaussianTileLimits {
  uint64_t gpuBytes{128ull * 1024 * 1024};
  uint64_t pendingEncodedBytes{64ull * 1024 * 1024};
  uint32_t maxPendingRequests{2};
  uint32_t cacheUpdates{90};
};

// Device usage already includes resident and retiring allocations. Pending
// requests still need space when they finish decoding.
struct GaussianTileMemory {
  uint64_t capacity{};
  uint64_t available{};

  [[nodiscard]] constexpr uint64_t requestBytes(uint64_t accounted, uint64_t pending) const noexcept {
    if (accounted >= capacity || pending >= available) return 0;
    return std::min(capacity - accounted, available - pending);
  }
};

enum class GaussianTileState : uint8_t {
  Unloaded, Pending, Resident, Retiring, Missing, Corrupt, Failed,
};

struct GaussianTilePlan {
  std::vector<uint32_t> draws;
  std::vector<uint32_t> requests;
  std::vector<uint32_t> evictions;
};

struct GaussianTileStats {
  uint64_t residentGpuBytes{};
  uint64_t pendingGpuBytes{};
  uint64_t retiringGpuBytes{};
  uint64_t peakAccountedGpuBytes{};
  uint64_t pendingEncodedBytes{};
  uint32_t residentTiles{};
  uint32_t pendingRequests{};
  uint32_t retiringTiles{};
  uint32_t missingTiles{};
  uint32_t corruptTiles{};
  uint32_t failedTiles{};
  uint32_t budgetLimitedGroups{};

  [[nodiscard]] uint64_t accountedGpuBytes() const noexcept {
    return residentGpuBytes + pendingGpuBytes + retiringGpuBytes;
  }
};

class GaussianTileScheduler {
 public:
  GaussianTileScheduler(std::vector<GaussianTileNode> nodes, uint32_t root, GaussianTileLimits limits = {});

  // Admission reserves the declared GPU and encoded bytes before returning a
  // request. The caller's headroom accounts for any other tree and static draws.
  [[nodiscard]] GaussianTilePlan update(const GaussianTileView& view, uint32_t maxNewRequests,
                                        uint64_t maxNewBytes);

  [[nodiscard]] GaussianTileState state(uint32_t tile) const;
  [[nodiscard]] const GaussianTileStats& stats() const noexcept { return stats_; }
  [[nodiscard]] bool canPublish(uint32_t tile, uint64_t actualBytes) const;
  bool publish(uint32_t tile, uint64_t actualBytes);
  bool fail(uint32_t tile, GaussianTileState failure);
  bool cancel(uint32_t tile);

  // Eviction removes a tile from future draws. Acknowledge it only after the
  // last in-flight frame releases the GPU generation and its allocation.
  bool release(uint32_t tile);
  void retryFailed() noexcept;

 private:
  struct Tile {
    GaussianTileState state{GaussianTileState::Unloaded};
    uint64_t gpuBytes{};
    uint64_t lastUsed{};
    bool refining{};
  };

  void reserve(uint32_t tile);
  void clearPending(uint32_t tile);
  void evict(uint32_t tile);

  std::vector<GaussianTileNode> nodes_;
  std::vector<Tile> tiles_;
  uint32_t root_{};
  GaussianTileLimits limits_;
  GaussianTileStats stats_;
  uint64_t updateCount_{};
};

} // namespace container::scene
