#include "Container/renderer/core/SiteGaussianTileStream.h"

#include "Container/geometry/GltfAnimationRuntime.h"
#include "Container/geometry/GltfModelLoader.h"
#include "Container/scene/GaussianTileScheduler.h"
#include "Container/scene/SpzGaussianSplat.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <future>
#include <map>
#include <optional>
#include <stdexcept>

#include <glm/gtc/matrix_transform.hpp>
#include <nlohmann/json.hpp>

namespace container::renderer {
namespace {

using State = scene::GaussianTileState;
using Manifest = util::GaussianTileManifest;
using Instances = std::vector<GaussianSplatInstance>;
// Account for both VMA buffer allocations, including driver padding, before decoding.
constexpr uint64_t kTileAllocationPadding = 128ull * 1024;
constexpr uint32_t kMaximumDecodeJobs = 2;
constexpr size_t kMaximumTileInstances = 4096;
constexpr size_t kMaximumTileInstanceVisits = 4096;
constexpr double kPixelError = 2.0;

glm::dvec3 point(const util::SitePoint& xyz) { return {xyz[0], xyz[1], xyz[2]}; }

struct DecodedTile {
  std::shared_ptr<const scene::GaussianSplatAsset> asset;
  std::shared_ptr<const Instances> instances;
  State failure{State::Corrupt};
  std::string diagnostic;
};

void checkBounds(const scene::GaussianSplatField& field, const glm::mat4& world,
                 const util::GaussianTile& tile) {
  if (!field.bounds.valid) throw std::runtime_error("Tile has empty Gaussian bounds");
  const auto low = point(tile.boundsMin);
  const auto high = point(tile.boundsMax);
  const auto transform = glm::dmat4(world);
  for (uint32_t corner = 0; corner < 8; ++corner) {
    const glm::dvec4 position = transform * glm::dvec4(corner & 1 ? field.bounds.max.x : field.bounds.min.x,
        corner & 2 ? field.bounds.max.y : field.bounds.min.y,
        corner & 4 ? field.bounds.max.z : field.bounds.min.z, 1.0);
    for (glm::length_t axis = 0; axis < 3; ++axis) {
      const auto tolerance = std::max({1.0, std::abs(low[axis]), std::abs(high[axis])}) * 1e-6;
      if (!std::isfinite(position[axis]) || position[axis] < low[axis] - tolerance ||
          position[axis] > high[axis] + tolerance || position.w != 1.0)
        throw std::runtime_error("Decoded Gaussian bounds exceed the tile envelope");
    }
  }
}

std::shared_ptr<const Instances> gltfInstances(const geometry::GltfLoadResult& result,
                                               const util::GaussianTile& tile) {
  const auto& model = result.gltfModel;
  const auto& fields = result.gaussianSplats->fields;
  const auto& nodeMeshes = result.gaussianSplats->sourceNodeMeshes;
  if (!result.model.meshes().empty() || !model.animations.empty() || model.scenes.empty() ||
      nodeMeshes.size() != model.nodes.size())
    throw std::runtime_error("Gaussian glTF tiles require a static Gaussian-only scene");
  const int sceneIndex = model.defaultScene < 0 ? 0 : model.defaultScene;
  if (static_cast<size_t>(sceneIndex) >= model.scenes.size()) throw std::runtime_error("Invalid tile scene index");
  if (model.scenes[sceneIndex].nodes.size() > kMaximumTileInstanceVisits)
    throw std::runtime_error("Gaussian tile scene exceeds the node budget");
  std::vector<std::pair<int, glm::mat4>> pending;
  for (auto node : model.scenes[sceneIndex].nodes) pending.emplace_back(node, glm::mat4(1));
  auto instances = std::make_shared<Instances>();
  size_t visits = 0;
  while (!pending.empty()) {
    const auto [index, parent] = pending.back();
    pending.pop_back();
    if (++visits > kMaximumTileInstanceVisits || index < 0 || static_cast<size_t>(index) >= model.nodes.size())
      throw std::runtime_error("Gaussian tile scene exceeds the node budget or has invalid children");
    const auto& node = model.nodes[index];
    const auto local = parent * geometry::gltf::EvaluateAnimatedNodeLocalTransform(node);
    const int mesh = nodeMeshes[index];
    if (mesh >= 0) {
      const auto range = std::ranges::equal_range(fields, static_cast<size_t>(mesh), {}, &scene::GaussianSplatField::sourceMesh);
      for (auto field = range.begin(); field != range.end(); ++field) {
        if (instances->size() >= kMaximumTileInstances)
          throw std::runtime_error("Gaussian tile exceeds the instance budget");
        checkBounds(*field, local, tile);
        instances->push_back({static_cast<uint32_t>(field - fields.begin()), local});
      }
    }
    if (node.children.size() > kMaximumTileInstanceVisits - visits - pending.size())
      throw std::runtime_error("Gaussian tile scene exceeds the node budget");
    for (const int child : node.children) pending.emplace_back(child, local);
  }
  if (instances->empty()) throw std::runtime_error("Gaussian tile has no reachable instances");
  return instances;
}

DecodedTile decode(const Manifest& manifest, uint32_t index, std::stop_token stop) {
  const auto& tile = manifest.tiles[index];
  std::error_code error;
  if (!std::filesystem::exists(manifest.directory / tile.path, error) && !error)
    return {.failure = State::Missing, .diagnostic = "Tile file is missing"};
  try {
    const auto path = util::ResolveGaussianTileSource(manifest, tile, stop);
    auto extension = util::pathToUtf8(path.extension());
    std::ranges::transform(extension, extension.begin(), [](unsigned char ch) { return std::tolower(ch); });
    DecodedTile decoded;
    if (extension == ".glb" || extension == ".gltf") {
      geometry::gltf::LoadOptions options;
      options.maxInputBytes = util::kMaxGaussianTileInputBytes;
      options.decodeImages = false;
      options.enableGaussianSplats = true;
      options.requireSelfContained = true;
      options.stop = stop;
      options.fingerprintPrimarySource = true;
      options.maxGaussianGpuBytes = static_cast<size_t>(tile.gpuBytes);
      options.compression.maxDecodedBytes = util::kMaxGaussianTileInputBytes;
      options.compression.dracoProcessMemoryBytes = 128ull * 1024 * 1024;
      auto loaded = geometry::gltf::LoadModelWithSource(util::pathToUtf8(path), options);
      if (!loaded.gaussianSplats || loaded.sourceFingerprint != tile.fingerprint)
        throw std::runtime_error("Gaussian glTF tile content or fingerprint is invalid");
      decoded.instances = gltfInstances(loaded, tile);
      decoded.asset = std::move(loaded.gaussianSplats);
    } else {
      const auto encodedBytes = tile.fingerprint.byteSize;
      const auto gpuBytes = static_cast<size_t>(tile.gpuBytes);
      auto asset = extension == ".ply" ? scene::loadGaussianSplatPly(path, encodedBytes, stop, {}, gpuBytes)
                                      : scene::loadGaussianSplatSpz(path, encodedBytes, stop, {}, gpuBytes);
      for (const auto& field : asset.fields) checkBounds(field, glm::mat4(1), tile);
      decoded.asset = std::make_shared<const scene::GaussianSplatAsset>(std::move(asset));
      (void)util::ResolveGaussianTileSource(manifest, tile, stop);
    }
    return decoded;
  } catch (const std::exception& exception) {
    auto diagnostic = std::string(exception.what()).substr(0, 512);
    return {.failure = State::Corrupt, .diagnostic = std::move(diagnostic)};
  }
}

std::vector<scene::GaussianTileNode> nodesFor(const Manifest& manifest) {
  const auto root = point(manifest.tiles[manifest.root].origin);
  std::vector<scene::GaussianTileNode> nodes;
  nodes.reserve(manifest.tiles.size());
  for (const auto& tile : manifest.tiles) {
    const auto offset = point(tile.origin) - root;
    nodes.push_back({offset + point(tile.boundsMin), offset + point(tile.boundsMax), tile.geometricError,
                     tile.gpuBytes + kTileAllocationPadding, tile.fingerprint.byteSize, tile.children});
  }
  return nodes;
}

} // namespace

struct SiteGaussianTileStream::Impl {
  struct Resident {
    GaussianSplatPass::PreparedAsset generation;
    std::shared_ptr<const Instances> instances;
    uint64_t splatCount{};
  };
  struct Tree {
    explicit Tree(std::shared_ptr<const Manifest> model)
        : manifest(std::move(model)), scheduler(nodesFor(*manifest), manifest->root,
              {.gpuBytes = UINT64_MAX}) {}
    std::shared_ptr<const Manifest> manifest;
    scene::GaussianTileScheduler scheduler;
    std::map<uint32_t, Resident> resident;
    std::vector<uint32_t> drawing;
    std::chrono::steady_clock::time_point started{};
    std::optional<double> firstCoverageMs;
    uint64_t transferredBytes{};
    uint64_t publishedTiles{};
    uint64_t evictedTiles{};
    std::string diagnostic;
  };
  struct Job {
    std::string key;
    std::shared_ptr<const Manifest> manifest;
    uint32_t index;
    std::stop_source stop;
    std::future<DecodedTile> future;
  };
  struct Retired {
    std::string key;
    std::shared_ptr<const Manifest> manifest;
    uint32_t index;
    uint64_t bytes;
    std::weak_ptr<const GaussianSplatGpuGeneration> generation;
  };
  std::map<std::string, Tree, std::less<>> trees;
  std::vector<Job> jobs;
  std::vector<Retired> retired;
  std::vector<GaussianSplatLayerDraw> draws;
  uint64_t peakWorkspaceBytes{};
  scene::GaussianTileMemory memory{};

  ~Impl() { for (auto& job : jobs) job.stop.request_stop(); }

  Tree* matching(std::string_view key, const std::shared_ptr<const Manifest>& manifest) {
    const auto it = trees.find(key);
    return it != trees.end() && it->second.manifest == manifest ? &it->second : nullptr;
  }

  void retire(std::string_view key, Tree& tree, uint32_t index, const Resident& asset) {
    retired.push_back({std::string(key), tree.manifest, index,
                       GaussianSplatPass::assetAllocationBytes(asset.generation), asset.generation});
    ++tree.evictedTiles;
  }

  void reconcile(std::span<const SiteGaussianTileLayer> layers) {
    for (auto it = trees.begin(); it != trees.end();) {
      if (std::ranges::any_of(layers, [&](const auto& layer) {
            return layer.key == it->first && layer.manifest == it->second.manifest;
          })) {
        ++it;
        continue;
      }
      for (const auto& [index, asset] : it->second.resident) retire(it->first, it->second, index, asset);
      for (auto& job : jobs)
        if (job.key == it->first) job.stop.request_stop();
      it = trees.erase(it);
    }
    for (const auto& layer : layers) trees.try_emplace(layer.key, layer.manifest);
    std::erase_if(retired, [&](const auto& record) {
      if (!record.generation.expired()) return false;
      if (auto* tree = matching(record.key, record.manifest)) tree->scheduler.release(record.index);
      return true;
    });
  }

  uint64_t accountedBytes() {
    uint64_t bytes = 0;
    for (const auto& [key, tree] : trees) bytes += tree.scheduler.stats().accountedGpuBytes();
    for (const auto& record : retired)
      if (!matching(record.key, record.manifest)) bytes += record.bytes;
    peakWorkspaceBytes = std::max(peakWorkspaceBytes, bytes);
    return bytes;
  }

  void publishOne(std::span<const SiteGaussianTileLayer> layers, GaussianSplatPass* pass) {
    using namespace std::chrono_literals;
    bool uploaded = false;
    for (auto it = jobs.begin(); it != jobs.end();) {
      if (it->future.wait_for(0s) != std::future_status::ready) { ++it; continue; }
      auto* tree = matching(it->key, it->manifest);
      const bool visible = pass && !it->stop.stop_requested() && std::ranges::any_of(layers, [&](const auto& layer) {
        return layer.key == it->key && layer.visible;
      });
      if (tree && visible && uploaded) { ++it; continue; }
      const auto index = it->index;
      if (tree && visible) {
        try {
          auto decoded = it->future.get();
          tree->transferredBytes += tree->manifest->tiles[index].fingerprint.byteSize;
          if (!decoded.asset) {
            tree->scheduler.fail(index, decoded.failure);
            tree->diagnostic = tree->manifest->tiles[index].id + ": " + decoded.diagnostic;
          } else {
            uploaded = true;
            const auto reserved = tree->manifest->tiles[index].gpuBytes + kTileAllocationPadding;
            uint64_t count = 0;
            for (const auto& field : decoded.asset->fields) count += field.splats.size();
            auto generation = pass->prepareAsset(std::move(decoded.asset), false, reserved);
            const auto bytes = GaussianSplatPass::assetAllocationBytes(generation);
            if (!tree->scheduler.canPublish(index, bytes))
              throw std::runtime_error("Tile allocation exceeds its reserved GPU budget");
            tree->resident.emplace(index, Resident{std::move(generation), std::move(decoded.instances), count});
            tree->scheduler.publish(index, bytes);
            ++tree->publishedTiles;
          }
        } catch (const std::exception& exception) {
          tree->scheduler.fail(index, State::Failed);
          tree->diagnostic = tree->manifest->tiles[index].id + ": " + std::string(exception.what()).substr(0, 512);
        }
      } else if (tree) {
        tree->scheduler.cancel(index);
      }
      it = jobs.erase(it);
    }
  }

  void launch(const SiteGaussianTileLayer& layer, Tree& tree, uint32_t index) {
    try {
      Job job{.key = layer.key, .manifest = layer.manifest, .index = index};
      job.future = std::async(std::launch::async, [manifest = job.manifest, index, stop = job.stop.get_token()] {
        return decode(*manifest, index, stop);
      });
      jobs.push_back(std::move(job));
    } catch (const std::exception& exception) {
      tree.scheduler.fail(index, State::Failed);
      tree.diagnostic = std::string(exception.what()).substr(0, 512);
    }
  }
};

SiteGaussianTileStream::SiteGaussianTileStream() : impl_(std::make_unique<Impl>()) {
  impl_->jobs.reserve(kMaximumDecodeJobs);
}
SiteGaussianTileStream::~SiteGaussianTileStream() = default;

void SiteGaussianTileStream::update(std::span<const SiteGaussianTileLayer> layers,
                                    const SiteGaussianTileView& view, GaussianSplatPass* pass) {
  auto& impl = *impl_;
  impl.draws.clear();
  impl.reconcile(layers);
  for (auto& job : impl.jobs)
    if (!view.rasterAvailable || !std::ranges::any_of(layers, [&](const auto& layer) {
          return layer.key == job.key && layer.visible;
        }))
      job.stop.request_stop();
  // Sampled device usage predates this frame's uploads. Reserve outstanding
  // decodes once, then share remaining headroom across visible trees.
  if (view.rasterAvailable) impl.memory = view.memory;
  uint64_t pending = 0;
  for (const auto& [key, tree] : impl.trees) pending += tree.scheduler.stats().pendingGpuBytes;
  auto available = impl.memory.requestBytes(impl.accountedBytes(), pending);
  impl.publishOne(layers, view.rasterAvailable ? pass : nullptr);
  const auto now = std::chrono::steady_clock::now();
  for (const auto& layer : layers) {
    auto& tree = impl.trees.at(layer.key);
    const bool visible = layer.visible && view.rasterAvailable && pass;
    if (visible && tree.started.time_since_epoch().count() == 0) tree.started = now;
    const auto root = point(layer.manifest->tiles[layer.manifest->root].origin);
    const auto fromRoot = glm::translate(layer.projectFromRebasedSource, root - layer.sourceOrigin);
    const auto previous = tree.scheduler.stats().pendingGpuBytes;
    auto plan = tree.scheduler.update({view.viewFromWorld * fromRoot, view.projection, view.extent,
                                      kPixelError, visible},
        static_cast<uint32_t>(kMaximumDecodeJobs - impl.jobs.size()),
        available);
    available -= tree.scheduler.stats().pendingGpuBytes - previous;
    for (const auto index : plan.evictions) {
      if (auto asset = tree.resident.extract(index)) impl.retire(layer.key, tree, index, asset.mapped());
    }
    for (const auto index : plan.requests) impl.launch(layer, tree, index);
    tree.drawing = std::move(plan.draws);
    for (const auto index : tree.drawing) {
      const auto& asset = tree.resident.at(index);
      const auto offset = point(layer.manifest->tiles[index].origin) - layer.sourceOrigin;
      const auto world = glm::mat4(glm::translate(layer.projectFromRebasedSource, offset));
      impl.draws.push_back({asset.generation, world, asset.instances, layer.exclusions});
    }
    if (!tree.drawing.empty() && !tree.firstCoverageMs)
      tree.firstCoverageMs = std::chrono::duration<double, std::milli>(now - tree.started).count();
  }
  (void)impl.accountedBytes();
}

void SiteGaussianTileStream::retryFailed(std::string_view key) {
  if (auto tree = impl_->trees.find(key); tree != impl_->trees.end()) {
    tree->second.scheduler.retryFailed();
    tree->second.diagnostic.clear();
  }
}

std::span<const GaussianSplatLayerDraw> SiteGaussianTileStream::draws() const noexcept { return impl_->draws; }

bool SiteGaussianTileStream::hasCoverage(std::string_view key) const {
  const auto tree = impl_->trees.find(key);
  return tree != impl_->trees.end() && !tree->second.drawing.empty();
}

std::string SiteGaussianTileStream::status(std::string_view key) const {
  const auto tree = impl_->trees.find(key);
  if (tree == impl_->trees.end()) return "Preparing tile coverage";
  const auto& stats = tree->second.scheduler.stats();
  uint64_t splats = 0;
  for (auto index : tree->second.drawing) splats += tree->second.resident.at(index).splatCount;
  auto status = std::to_string(splats) + " splats · " + std::to_string(tree->second.drawing.size()) + " visible tiles · " +
      std::to_string(stats.residentTiles) + " resident · " + std::to_string(stats.pendingRequests) + " loading";
  if (stats.budgetLimitedGroups) status += " · coarse coverage at the GPU budget";
  if (!tree->second.diagnostic.empty()) status += " · " + tree->second.diagnostic;
  return status;
}

nlohmann::json SiteGaussianTileStream::telemetry(std::string_view key) const {
  using Json = nlohmann::json;
  const auto tree = impl_->trees.find(key);
  if (tree == impl_->trees.end()) return Json::object();
  const auto& value = tree->second;
  const auto& stats = value.scheduler.stats();
  auto draws = Json::array();
  uint64_t drawn = 0, resident = 0;
  for (const auto index : value.drawing) {
    draws.push_back(value.manifest->tiles[index].id);
    drawn += value.resident.at(index).splatCount;
  }
  for (const auto& [index, asset] : value.resident) resident += asset.splatCount;
  return {{"drawTiles", std::move(draws)}, {"drawTileIndices", value.drawing}, {"residentTiles", stats.residentTiles},
      {"pendingRequests", stats.pendingRequests}, {"residentGpuBytes", stats.residentGpuBytes},
      {"pendingGpuBytes", stats.pendingGpuBytes}, {"retiringGpuBytes", stats.retiringGpuBytes},
      {"drawTileSplats", drawn}, {"residentSplats", resident}, {"availableGpuBytes", impl_->memory.available},
      {"peakAccountedGpuBytes", stats.peakAccountedGpuBytes}, {"gpuBudgetBytes", impl_->memory.capacity},
      {"workspacePeakAccountedGpuBytes", impl_->peakWorkspaceBytes}, {"workspaceGpuBudgetBytes", impl_->memory.capacity},
      {"missingTiles", stats.missingTiles}, {"corruptTiles", stats.corruptTiles}, {"failedTiles", stats.failedTiles},
      {"budgetLimitedGroups", stats.budgetLimitedGroups}, {"encodedBytesRequested", value.transferredBytes},
      {"publishedTiles", value.publishedTiles}, {"evictedTiles", value.evictedTiles},
      {"firstCoverageMs", value.firstCoverageMs ? Json(*value.firstCoverageMs) : Json(nullptr)},
      {"diagnostic", value.diagnostic}};
}

} // namespace container::renderer
