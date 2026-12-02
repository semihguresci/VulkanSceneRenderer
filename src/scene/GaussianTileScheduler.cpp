#include "Container/scene/GaussianTileScheduler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

namespace container::scene {
namespace {

bool finite(glm::dvec3 v) noexcept {
  return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool terminal(GaussianTileState state) noexcept {
  return state == GaussianTileState::Missing || state == GaussianTileState::Corrupt ||
         state == GaussianTileState::Failed;
}

uint64_t saturatingAdd(uint64_t a, uint64_t b) noexcept {
  return a + std::min(b, std::numeric_limits<uint64_t>::max() - a);
}

// This uses the same conservative projection derivative as the renderer's
// texture footprint estimation, retaining double precision in site space.
class TileProjection {
 public:
  explicit TileProjection(const GaussianTileView& view)
      : viewFromSite_(view.viewFromSite), scale_(glm::length(glm::dvec3(view.viewFromSite[0]))) {
    const glm::dmat4 clipFromSite = view.projection * view.viewFromSite;
    const auto row = [&](int i) {
      return glm::dvec4(clipFromSite[0][i], clipFromSite[1][i], clipFromSite[2][i], clipFromSite[3][i]);
    };
    const auto x = row(0), y = row(1), z = row(2), w = row(3);
    // Vulkan clip-space planes, including the reverse-Z near and far planes.
    planes_ = {w + x, w - x, w + y, w - y, z, w - z};
    for (auto& plane : planes_) {
      const auto length = glm::length(glm::dvec3(plane));
      if (length > 0.0)
        plane /= length;
    }
    const auto& projection = view.projection;
    focalPixels_ = 0.5 * std::max(std::abs(projection[0][0]) * view.viewport.x,
                                  std::abs(projection[1][1]) * view.viewport.y);
    perspective_ = projection[2][3] != 0.0;
    nearDepth_ = std::max(0.0, (projection[3][2] - projection[3][3]) /
                                    (projection[2][2] - projection[2][3]));
    valid_ = view.visible && view.viewport.x != 0 && view.viewport.y != 0 &&
             std::isfinite(view.pixelError) && view.pixelError > 0 &&
             std::isfinite(focalPixels_) && focalPixels_ > 0 &&
             std::isfinite(scale_) && scale_ > 0 && std::isfinite(nearDepth_) &&
             std::ranges::all_of(planes_, [](glm::dvec4 p) {
               return finite(glm::dvec3(p)) && std::isfinite(p.w);
             });
  }

  [[nodiscard]] std::optional<double> screenError(const GaussianTileNode& node) const {
    if (!valid_)
      return std::nullopt;
    const auto half = 0.5 * (node.boundsMax - node.boundsMin);
    const auto center = node.boundsMin + half;
    for (const auto& plane : planes_) {
      const auto distance = glm::dot(plane, glm::dvec4(center, 1.0));
      if (distance < -glm::dot(glm::abs(glm::dvec3(plane)), half))
        return std::nullopt;
    }
    if (!perspective_ || node.geometricError == 0.0)
      return node.geometricError * scale_ * focalPixels_;
    const glm::dvec3 centerInView(viewFromSite_ * glm::dvec4(center, 1.0));
    const double radius = glm::length(half) * scale_;
    const double depth = -centerInView.z - radius;
    if (depth <= nearDepth_)
      return std::numeric_limits<double>::infinity();
    const auto offAxis = (glm::length(glm::dvec2(centerInView)) + radius) / depth;
    const auto error = node.geometricError * scale_ * focalPixels_ * std::hypot(1.0, offAxis) / depth;
    return std::isfinite(error) ? error : std::numeric_limits<double>::infinity();
  }

 private:
  glm::dmat4 viewFromSite_;
  std::array<glm::dvec4, 6> planes_{};
  double scale_{};
  double focalPixels_{};
  double nearDepth_{};
  bool perspective_{};
  bool valid_{};
};

} // namespace

GaussianTileScheduler::GaussianTileScheduler(std::vector<GaussianTileNode> nodes, uint32_t root,
                                             GaussianTileLimits limits)
    : nodes_(std::move(nodes)), tiles_(nodes_.size()), root_(root), limits_(limits) {
  if (root_ >= nodes_.size() || nodes_.size() > std::numeric_limits<uint32_t>::max() ||
      !limits_.gpuBytes || !limits_.pendingEncodedBytes || !limits_.maxPendingRequests)
    throw std::invalid_argument("Invalid Gaussian tile tree or streaming limits.");
  std::vector<bool> hasParent(nodes_.size());
  for (const auto& node : nodes_) {
    if (!finite(node.boundsMin) || !finite(node.boundsMax) || !finite(node.boundsMax - node.boundsMin) ||
        glm::any(glm::greaterThan(node.boundsMin, node.boundsMax)) || !std::isfinite(node.geometricError) ||
        node.geometricError < 0 || !node.gpuBytes || !node.encodedBytes)
      throw std::invalid_argument("Invalid Gaussian tile node.");
    for (const auto child : node.children) {
      if (child >= nodes_.size() || child == root_ || hasParent[child])
        throw std::invalid_argument("Gaussian tiles must have one rooted hierarchy.");
      hasParent[child] = true;
    }
  }
  std::vector<std::pair<uint32_t, uint32_t>> frontier{{root_, 0}};
  size_t count = 0;
  while (!frontier.empty()) {
    const auto [tile, depth] = frontier.back();
    frontier.pop_back();
    if (depth > 64)
      throw std::invalid_argument("Gaussian tile hierarchy is too deep.");
    ++count;
    for (const auto child : nodes_[tile].children)
      frontier.emplace_back(child, depth + 1);
  }
  if (count != nodes_.size())
    throw std::invalid_argument("Gaussian tile hierarchy has disconnected nodes.");
}

GaussianTilePlan GaussianTileScheduler::update(const GaussianTileView& view, uint32_t maxNewRequests,
                                               uint64_t maxNewBytes) {
  ++updateCount_;
  stats_.budgetLimitedGroups = 0;
  GaussianTilePlan result;
  const TileProjection projection(view);
  struct DemandGroup {
    uint32_t anchor{};
    double error{};
    std::vector<uint32_t> missing;
  };
  std::vector<DemandGroup> groups;

  const auto visit = [&](auto&& recurse, uint32_t index, double error) -> void {
    auto& tile = tiles_[index];
    const auto& node = nodes_[index];
    tile.lastUsed = updateCount_;
    // Leave refinement only after crossing a lower threshold than we used to enter it.
    const double threshold = view.pixelError * (tile.refining ? 0.8 : 1.0);
    tile.refining = !node.children.empty() && error > threshold;
    if (!tile.refining) {
      result.draws.push_back(index);
      return;
    }
    std::vector<std::pair<uint32_t, double>> visibleChildren;
    for (const auto child : node.children) {
      if (const auto childError = projection.screenError(nodes_[child]))
        visibleChildren.emplace_back(child, *childError);
    }
    if (visibleChildren.empty() || std::ranges::any_of(visibleChildren, [&](const auto& child) {
          return terminal(tiles_[child.first].state);
        })) {
      result.draws.push_back(index);
      return;
    }
    DemandGroup group{.anchor = index, .error = error, .missing = {}};
    bool waiting = false;
    bool retiring = false;
    for (const auto& child : visibleChildren) {
      auto& candidate = tiles_[child.first];
      candidate.lastUsed = updateCount_;
      if (candidate.state != GaussianTileState::Resident)
        waiting = true;
      if (candidate.state == GaussianTileState::Retiring)
        retiring = true;
      if (candidate.state == GaussianTileState::Unloaded)
        group.missing.push_back(child.first);
    }
    if (waiting) {
      // Keep the entire parent draw until every visible replacement can draw.
      result.draws.push_back(index);
      if (!group.missing.empty() && !retiring)
        groups.push_back(std::move(group));
      return;
    }
    for (const auto& [child, childError] : visibleChildren)
      recurse(recurse, child, childError);
  };

  if (const auto error = projection.screenError(nodes_[root_])) {
    auto& root = tiles_[root_];
    if (root.state == GaussianTileState::Resident)
      visit(visit, root_, *error);
    else if (root.state == GaussianTileState::Unloaded)
      groups.push_back({root_, *error, {root_}});
  }

  std::vector<uint32_t> cached;
  for (uint32_t index = 0; index < tiles_.size(); ++index) {
    const auto& tile = tiles_[index];
    if (tile.state != GaussianTileState::Resident || tile.lastUsed == updateCount_)
      continue;
    if (updateCount_ - tile.lastUsed > limits_.cacheUpdates) {
      evict(index);
      result.evictions.push_back(index);
    } else {
      cached.push_back(index);
    }
  }

  std::ranges::sort(groups, [](const DemandGroup& a, const DemandGroup& b) {
    return a.error == b.error ? a.anchor < b.anchor : a.error > b.error;
  });
  // Under pressure retire the least recently useful unprotected tiles first.
  std::ranges::sort(cached, [&](uint32_t a, uint32_t b) {
    return tiles_[a].lastUsed == tiles_[b].lastUsed ? a < b : tiles_[a].lastUsed < tiles_[b].lastUsed;
  });
  size_t nextEviction = 0;
  for (const auto& group : groups) {
    if (!maxNewRequests || stats_.pendingRequests >= limits_.maxPendingRequests)
      break;
    uint64_t needed = 0;
    bool decodable = true;
    for (const auto tile : group.missing) {
      needed = saturatingAdd(needed, nodes_[tile].gpuBytes);
      decodable &= nodes_[tile].encodedBytes <= limits_.pendingEncodedBytes;
    }
    const auto headroom = std::min(maxNewBytes, limits_.gpuBytes - stats_.accountedGpuBytes());
    if (!decodable || needed > headroom) {
      ++stats_.budgetLimitedGroups;
      if (!decodable)
        continue;
      auto possible = saturatingAdd(headroom, stats_.retiringGpuBytes);
      size_t stop = nextEviction;
      while (possible < needed && stop < cached.size()) {
        possible = saturatingAdd(possible, tiles_[cached[stop]].gpuBytes);
        ++stop;
      }
      if (possible >= needed) {
        while (nextEviction < stop) {
          const auto tile = cached[nextEviction++];
          evict(tile);
          result.evictions.push_back(tile);
        }
        // Give the highest eligible sibling group the capacity when its
        // evicted generations actually retire, including any old frame refs.
        break;
      }
      continue;
    }
    for (const auto tile : group.missing) {
      if (!maxNewRequests || stats_.pendingRequests >= limits_.maxPendingRequests ||
          nodes_[tile].encodedBytes > limits_.pendingEncodedBytes - stats_.pendingEncodedBytes)
        return result;
      reserve(tile);
      result.requests.push_back(tile);
      maxNewBytes -= nodes_[tile].gpuBytes;
      --maxNewRequests;
    }
  }
  return result;
}

GaussianTileState GaussianTileScheduler::state(uint32_t tile) const {
  return tiles_.at(tile).state;
}

bool GaussianTileScheduler::canPublish(uint32_t tile, uint64_t actualBytes) const {
  return state(tile) == GaussianTileState::Pending && actualBytes && actualBytes <= nodes_[tile].gpuBytes;
}

bool GaussianTileScheduler::publish(uint32_t tile, uint64_t actualBytes) {
  if (!canPublish(tile, actualBytes))
    return false;
  clearPending(tile);
  auto& value = tiles_[tile];
  value.state = GaussianTileState::Resident;
  value.gpuBytes = actualBytes;
  value.lastUsed = updateCount_;
  stats_.residentGpuBytes += actualBytes;
  ++stats_.residentTiles;
  return true;
}

bool GaussianTileScheduler::fail(uint32_t tile, GaussianTileState failure) {
  if (!terminal(failure) || state(tile) != GaussianTileState::Pending)
    return false;
  clearPending(tile);
  tiles_[tile].state = failure;
  switch (failure) {
    case GaussianTileState::Missing: ++stats_.missingTiles; break;
    case GaussianTileState::Corrupt: ++stats_.corruptTiles; break;
    default: ++stats_.failedTiles; break;
  }
  return true;
}

bool GaussianTileScheduler::cancel(uint32_t tile) {
  if (state(tile) != GaussianTileState::Pending)
    return false;
  clearPending(tile);
  return true;
}

bool GaussianTileScheduler::release(uint32_t tile) {
  auto& value = tiles_.at(tile);
  if (value.state != GaussianTileState::Retiring)
    return false;
  stats_.retiringGpuBytes -= value.gpuBytes;
  --stats_.retiringTiles;
  value.state = GaussianTileState::Unloaded;
  value.gpuBytes = 0;
  return true;
}

void GaussianTileScheduler::retryFailed() noexcept {
  for (auto& tile : tiles_) {
    if (terminal(tile.state))
      tile.state = GaussianTileState::Unloaded;
  }
  stats_.missingTiles = stats_.corruptTiles = stats_.failedTiles = 0;
}

void GaussianTileScheduler::reserve(uint32_t tile) {
  auto& value = tiles_[tile];
  value.state = GaussianTileState::Pending;
  value.gpuBytes = nodes_[tile].gpuBytes;
  stats_.pendingGpuBytes += value.gpuBytes;
  stats_.pendingEncodedBytes += nodes_[tile].encodedBytes;
  ++stats_.pendingRequests;
  stats_.peakAccountedGpuBytes = std::max(stats_.peakAccountedGpuBytes, stats_.accountedGpuBytes());
}

void GaussianTileScheduler::clearPending(uint32_t tile) {
  auto& value = tiles_[tile];
  stats_.pendingGpuBytes -= value.gpuBytes;
  stats_.pendingEncodedBytes -= nodes_[tile].encodedBytes;
  --stats_.pendingRequests;
  value.state = GaussianTileState::Unloaded;
  value.gpuBytes = 0;
}

void GaussianTileScheduler::evict(uint32_t tile) {
  auto& value = tiles_[tile];
  value.state = GaussianTileState::Retiring;
  stats_.residentGpuBytes -= value.gpuBytes;
  stats_.retiringGpuBytes += value.gpuBytes;
  --stats_.residentTiles;
  ++stats_.retiringTiles;
}

} // namespace container::scene
