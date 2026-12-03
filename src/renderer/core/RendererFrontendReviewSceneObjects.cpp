#include "Container/renderer/core/RendererFrontend.h"

#include "VideoFramePreview.h"

#include "Container/app/AppConfig.h"
#include "Container/geometry/GltfMerge.h"
#include "Container/geometry/IfcxLoader.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/TextureImageData.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <deque>
#include <format>
#include <istream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Action = ui::ReviewSceneObjectAction;
using Asset = util::ReviewSceneAsset;
using AssetKind = util::ReviewSceneAssetKind;
using Node = util::ReviewSceneNode;
using Kind = util::ReviewSceneNodeKind;
using Objects = util::ReviewSceneObjects;
using Id = std::uint64_t;
constexpr std::size_t maxHistoryStates = 24;
constexpr uint64_t maxHistoryBytes = 32ull * 1024 * 1024;
constexpr uint64_t maxImageBytes = 32ull * 1024 * 1024;
constexpr uint64_t maxResidentImageBytes = 64ull * 1024 * 1024;

glm::dmat4 matrix(const std::array<double, 16>& value) {
  return glm::make_mat4(value.data());
}

std::array<double, 16> elements(const glm::dmat4& value) {
  std::array<double, 16> result;
  std::copy_n(glm::value_ptr(value), result.size(), result.begin());
  return result;
}

template<class Optional>
Json optionalValue(const Optional& value) {
  return value ? Json(*value) : Json(nullptr);
}

glm::dvec3 position(const std::array<double, 3>& p) { return {p[0], p[1], p[2]}; }

const char* kindName(Kind kind) {
  switch (kind) {
    case Kind::Model: return "model";
    case Kind::Point: return "point";
    case Kind::Polyline: return "polyline";
    case Kind::Sign: return "sign";
    case Kind::Image: return "image";
    case Kind::Note: return "note";
  }
  return "";
}

const char* assetKindName(AssetKind kind) {
  switch (kind) {
    case AssetKind::Gltf: return "gltf";
    case AssetKind::Bim: return "bim";
    case AssetKind::Image: return "image";
  }
  return "";
}

struct Placement {
  glm::dmat4 world{1.0};
  bool visible{true};
};

using Placements = std::map<Id, Placement>;

Placements placements(const Objects& document) {
  // The checked document is a DAG; resolve each ancestor once without a
  // recursion-depth dependency on the contents of the project file.
  std::map<Id, const Node*> byId;
  for (const auto& node : document.nodes) byId.emplace(node.id, &node);
  Placements result;
  std::vector<const Node*> chain;
  for (const auto& node : document.nodes) {
    if (result.contains(node.id)) continue;
    const Node* next = &node;
    while (next && !result.contains(next->id)) {
      chain.push_back(next);
      next = next->parent ? byId.at(*next->parent) : nullptr;
    }
    Placement parent = next ? result.at(next->id) : Placement{};
    while (!chain.empty()) {
      const auto* child = chain.back();
      chain.pop_back();
      parent = {parent.world * matrix(child->localTransform), parent.visible && child->visible};
      const auto values = elements(parent.world);
      if (!std::ranges::all_of(values, [](double value) { return std::isfinite(value) && std::abs(value) < 1e12; }))
        throw std::invalid_argument("The combined object placement exceeds the renderer coordinate range.");
      result.emplace(child->id, parent);
    }
  }
  return result;
}

std::uint64_t snapshotBytes(const Objects& document) {
  std::uint64_t bytes{};
  for (const auto& node : document.nodes)
    bytes += sizeof(node) + node.name.size() + node.text.size() + node.vertices.size() * sizeof(node.vertices[0]) +
        (node.asset ? node.asset->size() : 0);
  for (const auto& asset : document.assets) {
    bytes += sizeof(asset) + asset.id.size() + asset.path.native().size() * sizeof(fs::path::value_type) +
        asset.fingerprint.digest.size();
    for (const auto& dependency : asset.dependencies)
      bytes += sizeof(dependency) + dependency.path.native().size() * sizeof(fs::path::value_type) +
          dependency.fingerprint.digest.size();
  }
  return bytes;
}

struct ImageAsset {
  util::ContentFingerprint fingerprint;
  std::vector<std::uint8_t> pixels;
  std::uint32_t width{}, height{};
};

ImageAsset readImage(const fs::path& path) {
  std::vector<std::byte> bytes;
  auto digest = util::FingerprintFileWhileReading(path, [&](std::istream& source) {
    std::array<char, 65536> chunk;
    while (source.read(chunk.data(), chunk.size()) || source.gcount()) {
      const auto size = static_cast<std::size_t>(source.gcount());
      if (size > maxImageBytes - bytes.size()) throw std::runtime_error("The image exceeds the 32 MiB input budget.");
      const auto span = std::as_bytes(std::span(chunk.data(), size));
      bytes.insert(bytes.end(), span.begin(), span.end());
    }
    if (source.bad()) throw std::runtime_error("Could not read the image.");
  });
  auto image = material::DecodeTextureImage(bytes, {.maxEncodedBytes = maxImageBytes, .maxDecodedBytes = maxImageBytes,
      .maxDimension = 4096, .maxMipLevels = 1, .allowedFormats = {VK_FORMAT_R8G8B8A8_UNORM}});
  const auto& mip = image.mips.at(0);
  ImageAsset result{.fingerprint = std::move(digest), .width = mip.width, .height = mip.height};
  result.pixels.reserve(mip.bytes.size());
  std::ranges::transform(mip.bytes, std::back_inserter(result.pixels), [](std::byte pixel) { return std::to_integer<uint8_t>(pixel); });
  return result;
}

std::string lowerExtension(const fs::path& path) {
  auto extension = util::pathToUtf8(path.extension());
  std::ranges::transform(extension, extension.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return extension;
}

AssetKind inferAssetKind(Kind kind, const fs::path& path) {
  const auto extension = lowerExtension(path);
  if (kind == Kind::Image && (extension == ".png" || extension == ".jpg" || extension == ".jpeg")) return AssetKind::Image;
  if (kind == Kind::Model && (extension == ".gltf" || extension == ".glb")) return AssetKind::Gltf;
  if (kind == Kind::Model && (extension == ".ifc" || extension == ".bim" || extension == ".ifcx")) return AssetKind::Bim;
  throw std::invalid_argument("Choose a PNG/JPEG image, glTF/GLB mesh, or IFC/IFCX/.bim model.");
}

const Asset* findAsset(const Objects& objects, const Node& node) {
  if (!node.asset) return nullptr;
  const auto found = std::ranges::find(objects.assets, *node.asset, &Asset::id);
  return found == objects.assets.end() ? nullptr : &*found;
}

void removeUnusedAssets(Objects& document) {
  std::set<std::string_view> used;
  for (const auto& node : document.nodes) if (node.asset) used.insert(*node.asset);
  std::erase_if(document.assets, [&](const Asset& asset) { return !used.contains(asset.id); });
}

class Projector {
public:
  explicit Projector(const glm::dmat4& projection)
      : projection_(projection), viewport_(ImGui::GetMainViewport()),
        viewportPixels_(viewport_->Size.x, viewport_->Size.y) {}

  std::optional<ImVec2> point(glm::dvec3 world) const {
    auto projected = ProjectMeasurementPoint(projection_, viewportPixels_, world);
    return projected ? std::optional{pixel(*projected)} : std::nullopt;
  }

  std::optional<std::array<ImVec2, 2>> segment(glm::dvec3 first, glm::dvec3 second) const {
    const auto projected = ProjectMeasurementSegment(projection_, viewportPixels_, first, second);
    if (!projected) return {};
    return std::array{pixel((*projected)[0]), pixel((*projected)[1])};
  }

  std::optional<std::array<ImVec2, 4>> panel(const glm::dmat4& pose, double width, double height) const {
    const double x = width * .5, y = height * .5;
    const std::array corners{glm::dvec4{-x, y, 0, 1}, glm::dvec4{x, y, 0, 1},
                             glm::dvec4{x, -y, 0, 1}, glm::dvec4{-x, -y, 0, 1}};
    std::array<ImVec2, 4> quad;
    for (std::size_t i = 0; i < quad.size(); ++i) {
      const auto projected = point(glm::dvec3(pose * corners[i]));
      if (!projected) return {};
      quad[i] = *projected;
    }
    return quad;
  }

private:
  ImVec2 pixel(const MeasurementProjectedPoint& point) const {
    return {viewport_->Pos.x + static_cast<float>(point.screenPixels.x),
            viewport_->Pos.y + static_cast<float>(point.screenPixels.y)};
  }
  const glm::dmat4& projection_;
  const ImGuiViewport* viewport_;
  glm::dvec2 viewportPixels_;
};

bool positiveQuadArea(const std::array<ImVec2, 4>& q) {
  double area{};
  for (std::size_t i = 0; i < q.size(); ++i) {
    const auto& a = q[i];
    const auto& b = q[(i + 1) % q.size()];
    area += double(a.x) * b.y - double(a.y) * b.x;
  }
  return area > 2.0;
}

void drawWorldSign(ImDrawList& draw, const Node& node, const std::array<ImVec2, 4>& quad, ImU32 tint) {
  const auto text = node.text.c_str();
  auto* font = ImGui::GetFont();
  const float size = ImGui::GetFontSize();
  const auto extent = font->CalcTextSizeA(size, (std::numeric_limits<float>::max)(), 0.0f, text);
  if (extent.x <= 0 || extent.y <= 0) return;
  draw.AddQuadFilled(quad[0], quad[1], quad[2], quad[3], IM_COL32(15, 23, 31, 237));
  draw.AddQuad(quad[0], quad[1], quad[2], quad[3], tint);
  const int first = draw.VtxBuffer.Size;
  font->RenderText(&draw, size, {0, 0}, IM_COL32_WHITE, {0, 0, extent.x + size, extent.y + size}, text,
                   text + node.text.size());
  // Lay out the glyphs normally, then place their vertices on the projected
  // sign plane. This sizes and orients the text with its authored support.
  const auto lerp = [](ImVec2 a, ImVec2 b, float t) {
    return ImVec2{std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t)};
  };
  for (int i = first; i < draw.VtxBuffer.Size; ++i) {
    auto& vertex = draw.VtxBuffer[i];
    const auto u = .07f + .86f * vertex.pos.x / extent.x;
    const auto v = .13f + .74f * vertex.pos.y / extent.y;
    vertex.pos = lerp(lerp(quad[0], quad[1], u), lerp(quad[3], quad[2], u), v);
  }
}

} // namespace

struct RendererFrontend::AuthoredScene {
  using FrameSlots = std::map<std::string, std::unique_ptr<VideoPreviewSlot>, std::less<>>;
  struct ImagePreview {
    ImageAsset image;
    std::string error;
    std::uint64_t serial{};
  };
  struct ModelBinding {
    std::uint32_t graphNode{scene::SceneGraph::kInvalidNode};
    std::string diagnostic;
  };
  struct UndoState {
    Objects document;
    std::optional<Id> selected;
    std::uint64_t bytes{};
  };

  Objects document;
  Placements world;
  std::deque<UndoState> undo, redo;
  std::deque<FrameSlots> slots;
  std::map<std::string, ImagePreview, std::less<>> images;
  std::map<std::pair<Id, std::string>, ModelBinding> meshes;
  std::map<Id, std::string> bimErrors;
  std::map<Id, std::string> displayed;
  std::string status;
  Id maxId{};
  std::uint64_t graphIdentity{};
  std::uint64_t imageSerial{};
  bool visualsDirty{true};

  Id nextId() {
    using namespace std::chrono;
    const auto clock = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
    if (maxId == (std::numeric_limits<Id>::max)()) throw std::runtime_error("The object ID range is exhausted.");
    maxId = std::max(maxId + 1, clock > 0 ? static_cast<Id>(clock) : Id{1});
    return maxId;
  }

  void remember(std::deque<UndoState>& history, std::optional<Id> selection) const {
    const auto bytes = snapshotBytes(document);
    history.push_back({document, selection, bytes});
    std::uint64_t total = bytes;
    for (auto prev = std::next(history.rbegin()); prev != history.rend(); ++prev) total += prev->bytes;
    while (history.size() > 1 && (history.size() > maxHistoryStates || total > maxHistoryBytes)) {
      total -= history.front().bytes;
      history.pop_front();
    }
  }

  void install(Objects next, Placements poses) {
    document = std::move(next);
    world = std::move(poses);
    visualsDirty = true;
  }

  void switchHistory(std::deque<UndoState>& from, std::deque<UndoState>& to, ui::ReviewSceneObjectControls& controls) {
    if (from.empty()) return;
    auto pose = placements(from.back().document);
    remember(to, controls.selectedNode());
    auto next = std::move(from.back());
    from.pop_back();
    install(std::move(next.document), std::move(pose));
    controls.select(next.selected);
  }
};

bool RendererFrontend::hasReviewSceneObjects() const {
  return authoredScene_ && !authoredScene_->document.nodes.empty();
}

void RendererFrontend::captureReviewSceneObjects(util::ReviewProject& project) const {
  if (authoredScene_) project.sceneObjects = authoredScene_->document;
}

void RendererFrontend::restoreReviewSceneObjects(const util::ReviewSceneObjects& objects) {
  if (!authoredScene_ && objects.nodes.empty()) return;
  auto poses = placements(objects);
  if (!authoredScene_) authoredScene_ = std::make_shared<AuthoredScene>();
  auto& state = *authoredScene_;
  state.install(objects, std::move(poses));
  state.undo.clear();
  state.redo.clear();
  state.images.clear();
  state.status.clear();
  for (const auto& node : objects.nodes) state.maxId = std::max(state.maxId, node.id);
  if (subs_.guiManager) subs_.guiManager->reviewSceneObjectControls().select(std::nullopt);
}

void RendererFrontend::drawReviewSceneObjects(const ui::GuiPanelBounds& viewport, const glm::dmat4& projection) {
  auto* gui = subs_.guiManager.get();
  if (!gui) return;
  auto& controls = gui->reviewSceneObjectControls();
  if (!authoredScene_ && !controls.visible()) return;
  if (!authoredScene_) authoredScene_ = std::make_shared<AuthoredScene>();
  auto& state = *authoredScene_;
  std::string_view status = state.status;
  if (status.empty() && controls.selectedNode()) {
    const auto selected = std::ranges::find(state.document.nodes, *controls.selectedNode(), &Node::id);
    if (selected != state.document.nodes.end() && selected->asset) {
      if (const auto mesh = state.meshes.find({selected->id, *selected->asset}); mesh != state.meshes.end())
        status = mesh->second.diagnostic;
      if (const auto bim = state.bimErrors.find(selected->id); bim != state.bimErrors.end())
        status = bim->second;
      if (const auto image = state.images.find(*selected->asset); image != state.images.end())
        status = image->second.error;
    }
  }
  controls.draw(state.document, status, !state.undo.empty(), !state.redo.empty());

  const auto prepareMesh = [this](const fs::path& path) {
    geometry::gltf::LoadOptions options;
    options.maxInputBytes = 512ull * 1024 * 1024;
    options.retainEncodedImages = true;
    options.enableLinkedAssets = svc_.config.experimentalGltfLinkedAssets;
    options.enableExperimentalMaterials = svc_.config.experimentalGltfMaterials;
    // Authored merges retain verification data for reopening the project.
    // The ordinary Merge command has no persistent source reference.
    options.mergeInput = true;
    options.fingerprintPrimarySource = true;
    options.inventorySourceFiles = true;
    return geometry::gltf::LoadModelWithSource(util::pathToUtf8(path), options);
  };
  for (auto& request : controls.consumeRequests()) {
    try {
      if (request.action == Action::Undo || request.action == Action::Redo) {
        if (request.action == Action::Undo) state.switchHistory(state.undo, state.redo, controls);
        else state.switchHistory(state.redo, state.undo, controls);
        state.status.clear();
        continue;
      }

      auto next = state.document;
      std::optional<Id> selection = controls.selectedNode();
      auto& node = request.node;
      if (request.action == Action::Create) {
        node.id = state.nextId();
        selection = node.id;
        if (!request.assetPath.empty()) {
          const auto path = fs::absolute(request.assetPath).lexically_normal();
          const auto type = inferAssetKind(node.kind, path);
          const auto existing = std::ranges::find_if(next.assets, [&](const Asset& asset) {
            return asset.path == path && asset.kind == type;
          });
          if (existing != next.assets.end()) node.asset = existing->id;
          else {
            Asset asset{.id = std::to_string(node.id), .kind = type, .path = path};
            if (type == AssetKind::Image) {
              auto image = readImage(path);
              asset.fingerprint = image.fingerprint;
              asset.width = image.width;
              asset.height = image.height;
              const auto aspect = double(asset.width) / asset.height;
              node.dimensions = {std::max(1.0, aspect), std::max(1.0, 1.0 / aspect)};
            } else if (type == AssetKind::Gltf) {
              auto prepared = prepareMesh(path);
              if (!prepared.sourceInventory) throw std::runtime_error("The glTF source inventory could not be verified.");
              asset.fingerprint = prepared.sourceInventory->primary;
              for (const auto& dependency : prepared.sourceInventory->dependencies)
                asset.dependencies.push_back({dependency.relativePath, dependency.fingerprint});
              asset.metresPerSourceUnit = 1.0;
              const auto scene = prepared.gltfModel.defaultScene;
              if (scene >= 0) asset.gltfScene = static_cast<std::uint32_t>(scene);
            } else if (lowerExtension(path) == ".ifcx") {
              const auto snapshot = geometry::ifcx::PrepareSource(path);
              const auto root = fs::weakly_canonical(path);
              for (const auto& layer : snapshot.layers) {
                const auto resolved = fs::weakly_canonical(layer.path);
                if (resolved == root) asset.fingerprint = layer.fingerprint;
                else asset.dependencies.push_back({resolved.lexically_relative(root.parent_path()), layer.fingerprint});
              }
            } else {
              asset.fingerprint = util::FingerprintFileContent(path);
            }
            node.asset = asset.id;
            next.assets.push_back(std::move(asset));
          }
        }
        if (node.kind != Kind::Model && matrix(node.localTransform) == glm::dmat4(1.0)) {
          const auto& camera = buffers_.cameraData;
          const auto ahead = glm::dvec3(camera.cameraWorldPosition) + 2.5 * glm::dvec3(camera.cameraForward);
          node.localTransform[12] = ahead.x;
          node.localTransform[13] = ahead.y;
          node.localTransform[14] = ahead.z;
        }
        next.nodes.push_back(std::move(node));
      } else {
        const auto found = std::ranges::find(next.nodes, node.id, &Node::id);
        if (found == next.nodes.end()) throw std::invalid_argument("Select an authored object.");
        if (request.action == Action::Update) {
          if (node.kind != found->kind) throw std::invalid_argument("An authored object's type cannot change.");
          if (node.parent != found->parent && node.localTransform == found->localTransform) {
            const auto previousWorld = state.world.at(node.id).world;
            if (node.parent && !state.world.contains(*node.parent))
              throw std::invalid_argument("Choose a parent in the current project.");
            const auto parentWorld = node.parent ? state.world.at(*node.parent).world : glm::dmat4(1.0);
            node.localTransform = elements(glm::inverse(parentWorld) * previousWorld);
          }
          *found = std::move(node);
        } else if (request.action == Action::Duplicate) {
          auto copy = *found;
          copy.id = state.nextId();
          if (copy.name.size() <= 500) copy.name += " copy";
          selection = copy.id;
          next.nodes.push_back(std::move(copy));
        } else if (request.action == Action::Delete) {
          const auto parent = found->parent;
          const auto inverse = parent ? glm::inverse(state.world.at(*parent).world) : glm::dmat4(1.0);
          for (auto& child : next.nodes) {
            if (child.parent != node.id) continue;
            child.parent = parent;
            child.localTransform = elements(inverse * state.world.at(child.id).world);
          }
          next.nodes.erase(found);
          selection = parent;
        }
      }
      removeUnusedAssets(next);
      util::ValidateReviewSceneObjects(next);
      if (next == state.document) continue;
      auto poses = placements(next);
      state.remember(state.undo, controls.selectedNode());
      state.redo.clear();
      state.install(std::move(next), std::move(poses));
      state.status.clear();
      controls.select(selection);
    } catch (const std::exception& error) {
      state.status = error.what();
    }
  }

  if (state.graphIdentity != sceneGraph_.identity()) {
    state.graphIdentity = sceneGraph_.identity();
    state.meshes.clear();
    state.visualsDirty = true;
  }
  if (std::exchange(state.visualsDirty, false)) {
    std::vector<AuthoredBimInstance> bim;
    for (const auto& node : state.document.nodes) {
      if (node.kind != Kind::Model) continue;
      const auto* asset = findAsset(state.document, node);
      const auto& pose = state.world.at(node.id);
      if (!asset) continue;
      if (asset->kind == AssetKind::Bim) {
        bim.push_back({node.id, asset, pose.world, pose.visible});
        continue;
      }
      const auto key = std::pair{node.id, asset->id};
      const auto [binding, inserted] = state.meshes.try_emplace(key);
      if (!inserted) continue;
      try {
        const auto source = std::ranges::find_if(state.meshes, [&](const auto& entry) {
          return entry.first.second == asset->id && entry.first != key && entry.second.diagnostic.empty() &&
                 sceneGraph_.getNode(entry.second.graphNode);
        });
        auto& root = binding->second.graphNode;
        if (source != state.meshes.end()) {
          if (!duplicateSceneNode(source->second.graphNode, node.name, &root))
            throw std::runtime_error("Could not place another instance of this model.");
        } else {
          auto prepared = prepareMesh(asset->path);
          if (!prepared.sourceInventory || prepared.sourceInventory->primary != asset->fingerprint)
            throw std::runtime_error("The model source is missing or its content hash has changed.");
          std::vector<util::ReviewProjectDependency> dependencies;
          for (const auto& dependency : prepared.sourceInventory->dependencies)
            dependencies.push_back({dependency.relativePath, dependency.fingerprint});
          if (dependencies != asset->dependencies)
            throw std::runtime_error("The model's resources have changed.");
          geometry::gltf::GltfMergeOptions options{.parentName = node.name, .incomingScene = asset->gltfScene};
          if (!mergeSceneModel(util::pathToUtf8(asset->path), options, &prepared, &root))
            throw std::runtime_error("Could not attach the model to the active scene.");
        }
      } catch (const std::exception& error) {
        binding->second.diagnostic = error.what();
      }
    }
    bool graphChanged = false;
    const auto projectMetresPerUnit = gltfMeasurementScale().value_or(1.0);
    for (const auto& [key, binding] : state.meshes) {
      const auto [id, assetId] = key;
      const auto* placed = sceneGraph_.getNode(binding.graphNode);
      if (!placed || !binding.diagnostic.empty()) continue;
      const auto saved = std::ranges::find(state.document.nodes, id, &Node::id);
      const auto target = state.world.find(id);
      const bool active = saved != state.document.nodes.end() && saved->asset == assetId;
      const bool visible = active && target->second.visible;
      if (placed->visible != visible) {
        sceneGraph_.setVisible(binding.graphNode, visible);
        graphChanged = true;
      }
      if (!active) continue;
      const auto* parent = sceneGraph_.getNode(placed->parent);
      const auto parentWorld = parent ? glm::dmat4(parent->worldTransform) : glm::dmat4(1.0);
      const auto* asset = findAsset(state.document, *saved);
      const auto unitScale = asset->metresPerSourceUnit.value_or(1.0) / projectMetresPerUnit;
      const auto local = glm::mat4(glm::scale(glm::inverse(parentWorld) * target->second.world, glm::dvec3(unitScale)));
      if (placed->localTransform != local) {
        sceneGraph_.setLocalTransform(binding.graphNode, local);
        graphChanged = true;
      }
    }
    if (graphChanged) sceneEditPublicationPending_ = true;
    try {
      state.bimErrors = publishReviewSceneBim(bim);
    } catch (const std::exception& error) {
      state.bimErrors.clear();
      for (const auto& node : bim) state.bimErrors[node.id] = error.what();
      state.status = error.what();
    }
  }

  state.displayed.clear();
  if (state.slots.empty()) state.slots.resize(svc_.config.maxFramesInFlight);
  auto& slots = state.slots.at(frame_.currentFrame);
  std::set<std::string_view> activeImages;
  const bool drawOverlay = gui->editorOverlaysEnabled() && viewport.size.x > 0 && viewport.size.y > 0;
  if (drawOverlay) {
    for (const auto& node : state.document.nodes) {
      if (node.kind == Kind::Image && node.asset && state.world.at(node.id).visible) activeImages.insert(*node.asset);
    }
  }
  std::erase_if(slots, [&](const auto& pair) { return !activeImages.contains(pair.first); });
  std::erase_if(state.images, [&](const auto& pair) {
    return std::ranges::find(state.document.assets, pair.first, &Asset::id) == state.document.assets.end();
  });
  if (!drawOverlay) return;
  for (auto& [name, slot] : slots) if (slot) slot->pendingSerial = 0;
  const auto format = svc_.swapChainManager.needsShaderSrgbEncoding() ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_SRGB;
  const Projector projector(projection);
  auto& draw = *ImGui::GetBackgroundDrawList(ImGui::GetMainViewport());
  const ImVec2 min{viewport.position.x, viewport.position.y};
  const ImVec2 max{min.x + viewport.size.x, min.y + viewport.size.y};
  draw.PushClipRect(min, max, true);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  constexpr auto backdrop = IM_COL32(13, 20, 29, 240);
  for (const auto& node : state.document.nodes) {
    if (node.kind == Kind::Model) continue;
    const auto& placement = state.world.at(node.id);
    if (!placement.visible) continue;
    const auto& pose = placement.world;
    const bool selected = controls.selectedNode() == node.id;
    const auto tint = selected ? IM_COL32(255, 202, 106, 255) : IM_COL32(98, 213, 230, 255);
    const auto worldPoint = [&](const std::array<double, 3>& point) {
      return glm::dvec3(pose * glm::dvec4(position(point), 1.0));
    };
    if (node.kind == Kind::Polyline) {
      for (std::size_t i = 1; i < node.vertices.size(); ++i) {
        if (const auto segment = projector.segment(worldPoint(node.vertices[i - 1]), worldPoint(node.vertices[i]))) {
          draw.AddLine((*segment)[0], (*segment)[1], backdrop, 5.f * dpi);
          draw.AddLine((*segment)[0], (*segment)[1], tint, 2.25f * dpi);
          state.displayed[node.id] = "polyline";
        }
      }
    } else if (node.kind == Kind::Point || node.kind == Kind::Note) {
      const auto anchor = projector.point(node.vertices.empty() ? glm::dvec3(pose[3]) : worldPoint(node.vertices.front()));
      if (!anchor || anchor->x < min.x || anchor->x > max.x || anchor->y < min.y || anchor->y > max.y) continue;
      draw.AddCircleFilled(*anchor, 6.f * dpi, backdrop);
      draw.AddCircleFilled(*anchor, 3.5f * dpi, tint);
      if (node.kind == Kind::Note) {
        const ImVec2 first{anchor->x + 10.f * dpi, anchor->y - 10.f * dpi};
        const float wrap = 260.f * dpi;
        const auto size = ImGui::CalcTextSize(node.text.c_str(), nullptr, false, wrap);
        const ImVec2 last{first.x + size.x + 14.f * dpi, first.y + size.y + 10.f * dpi};
        draw.AddRectFilled(first, last, backdrop, 4.f * dpi);
        draw.AddText(ImGui::GetFont(), ImGui::GetFontSize(), {first.x + 7.f * dpi, first.y + 5.f * dpi},
                     IM_COL32_WHITE, node.text.c_str(), nullptr, wrap);
      }
      state.displayed[node.id] = kindName(node.kind);
    } else if (node.kind == Kind::Sign) {
      const auto quad = projector.panel(pose, node.dimensions[0], node.dimensions[1]);
      if (!quad || !positiveQuadArea(*quad)) continue;
      drawWorldSign(draw, node, *quad, tint);
      state.displayed[node.id] = "sign";
    } else {
      const auto* asset = findAsset(state.document, node);
      if (!asset) continue;
      const auto [item, inserted] = state.images.try_emplace(asset->id);
      auto& preview = item->second;
      try {
        if (inserted) {
          auto image = readImage(asset->path);
          if (image.fingerprint != asset->fingerprint || image.width != asset->width || image.height != asset->height)
            throw std::runtime_error("The image no longer matches its saved content and dimensions.");
          std::uint64_t resident = image.pixels.size();
          for (const auto& [_, old] : state.images) resident += old.image.pixels.size();
          if (resident > maxResidentImageBytes) throw std::runtime_error("The project image preview budget is exhausted.");
          preview.image = std::move(image);
          preview.serial = ++state.imageSerial;
        }
        if (!preview.error.empty() || !preview.serial) continue;
        const auto ratio = double(asset->width) / asset->height;
        const auto width = std::min(node.dimensions[0], node.dimensions[1] * ratio);
        const auto quad = projector.panel(pose, width, width / ratio);
        if (!quad || !positiveQuadArea(*quad)) continue;
        auto& slot = slots[asset->id];
        if (!slot || slot->pendingSerial != preview.serial)
          stageVideoPreview(slot, svc_.ctx.deviceWrapper->device(), *svc_.allocationManager.memoryManager(),
                            format, {asset->width, asset->height}, preview.image.pixels, preview.serial);
        draw.AddImageQuad(reinterpret_cast<ImTextureID>(slot->descriptor),
                          (*quad)[0], (*quad)[1], (*quad)[2], (*quad)[3]);
        if (selected) draw.AddQuad((*quad)[0], (*quad)[1], (*quad)[2], (*quad)[3], tint);
        state.displayed[node.id] = "image";
      } catch (const std::exception& error) {
        preview.error = error.what();
      }
    }
  }
  draw.PopClipRect();
}

void RendererFrontend::retireReviewSceneObjectResources() {
  if (authoredScene_) authoredScene_->slots.clear();
}

void RendererFrontend::attachReviewSceneObjectUploads(FrameRecordParams& params) {
  if (!authoredScene_ || params.runtime.frameSlot >= authoredScene_->slots.size()) return;
  const auto* slots = &authoredScene_->slots[params.runtime.frameSlot];
  if (std::ranges::none_of(*slots, [](const auto& entry) { return entry.second && entry.second->pendingSerial; })) return;
  auto previous = std::move(params.lifecycle.afterCommandBufferBegin);
  params.lifecycle.afterCommandBufferBegin =
      [slots, previous = std::move(previous)](VkCommandBuffer command, const FrameRecordParams& frame) {
        if (previous) previous(command, frame);
        for (const auto& [name, slot] : *slots) if (slot && slot->pendingSerial) slot->recordUpload(command);
      };
}

void RendererFrontend::commitReviewSceneObjectUploads() {
  if (!authoredScene_ || frame_.currentFrame >= authoredScene_->slots.size()) return;
  for (const auto& [name, slot] : authoredScene_->slots[frame_.currentFrame])
    if (slot && slot->pendingSerial) slot->uploadedSerial = std::exchange(slot->pendingSerial, 0);
}

void RendererFrontend::appendReviewSceneObjectTelemetry(Json& json) const {
  if (!authoredScene_) return;
  const auto& state = *authoredScene_;
  Json assets = Json::array(), nodes = Json::array();
  for (const auto& asset : state.document.assets) {
    assets.push_back({{"id", asset.id}, {"kind", assetKindName(asset.kind)}, {"path", util::pathToUtf8(asset.path)},
        {"sha256", asset.fingerprint.digest}, {"width", asset.width}, {"height", asset.height}});
  }
  for (const auto& node : state.document.nodes) {
    const auto& pose = state.world.at(node.id);
    Json row{{"id", node.id}, {"kind", kindName(node.kind)}, {"name", node.name}, {"visible", node.visible},
        {"effectiveVisible", pose.visible}, {"parent", optionalValue(node.parent)}, {"asset", optionalValue(node.asset)},
        {"localTransform", node.localTransform}, {"worldTransform", elements(pose.world)}, {"vertices", node.vertices},
        {"text", node.text}, {"dimensions", node.dimensions}, {"overlayDrawn", state.displayed.contains(node.id)},
        {"runtimeState", "Ready"}};
    if (const auto bim = state.bimErrors.find(node.id); bim != state.bimErrors.end()) {
      row["runtimeState"] = "Unavailable";
      row["error"] = bim->second;
    }
    if (node.asset) {
      if (const auto mesh = state.meshes.find({node.id, *node.asset}); mesh != state.meshes.end()) {
        if (mesh->second.diagnostic.empty()) row["graphNode"] = mesh->second.graphNode;
        else {
          row["runtimeState"] = "Unavailable";
          row["error"] = mesh->second.diagnostic;
        }
      }
      if (const auto image = state.images.find(*node.asset); image != state.images.end() && !image->second.error.empty()) {
        row["runtimeState"] = "Unavailable";
        row["error"] = image->second.error;
      }
    }
    nodes.push_back(std::move(row));
  }
  const auto selected = subs_.guiManager ? subs_.guiManager->reviewSceneObjectControls().selectedNode() : std::nullopt;
  json["authoredSceneObjects"] = {{"nodes", std::move(nodes)}, {"assets", std::move(assets)},
      {"selected", optionalValue(selected)}, {"undoAvailable", !state.undo.empty()},
      {"redoAvailable", !state.redo.empty()}, {"status", state.status}};
}

} // namespace container::renderer
