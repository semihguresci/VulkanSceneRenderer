#include "Container/utility/ReviewSceneObjectControls.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <exception>
#include <format>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace container::ui {
namespace {

using Action = ReviewSceneObjectAction;
using Asset = util::ReviewSceneAsset;
using AssetKind = util::ReviewSceneAssetKind;
using AttachmentState = ReviewSceneAttachmentState;
using CandidateState = ReviewSceneAssetCandidateState;
using Node = util::ReviewSceneNode;
using Kind = util::ReviewSceneNodeKind;

const char* kindName(Kind kind) {
  switch (kind) {
    case Kind::Point: return "Point";
    case Kind::Polyline: return "Polyline";
    case Kind::Sign: return "Sign";
    case Kind::Image: return "Image";
    case Kind::Note: return "Note";
    case Kind::Model: return "Model";
    case Kind::Video: return "Video panel";
  }
  return "";
}

bool needsAsset(Kind kind) {
  return kind == Kind::Image || kind == Kind::Model;
}

bool matches(Kind kind, AssetKind asset) {
  return (kind == Kind::Image && asset == AssetKind::Image) ||
      (kind == Kind::Model && (asset == AssetKind::Gltf || asset == AssetKind::Bim));
}

Node defaultNode(Kind kind) {
  Node node;
  node.kind = kind;
  node.name = kindName(kind);
  if (kind == Kind::Polyline) node.vertices = {{0.0, 0.0, 0.0}, {1.0, 0.0, 0.0}};
  if (kind == Kind::Sign) {
    node.text = "Sign";
    node.dimensions = {1.5, 0.5};
  }
  if (kind == Kind::Note) node.text = "Note";
  return node;
}

void text(std::string_view value) {
  ImGui::TextUnformatted(value.data(), value.data() + value.size());
}

std::string objectLabel(const Node& node) {
  return std::format("{} ({})", node.name, node.id);
}

std::string assetLabel(const Asset& asset) {
  if (asset.path.empty()) return asset.id;
  return util::pathToUtf8(asset.path.filename()) + " (" + asset.id + ")";
}

const char* attachmentStatus(AttachmentState state) {
  switch (state) {
    case AttachmentState::Free: return "Free placement";
    case AttachmentState::Resolved: return "Resolved";
    case AttachmentState::Unresolved: return "Unresolved";
    case AttachmentState::Stale: return "Stale revision";
  }
  return "";
}

const char* candidateStatus(CandidateState state) {
  switch (state) {
    case CandidateState::None: return "";
    case CandidateState::Inspecting: return "Inspecting replacement";
    case CandidateState::Matching: return "Matching content";
    case CandidateState::Changed: return "Different revision";
    case CandidateState::Unavailable: return "Replacement unavailable";
  }
  return "";
}

bool assetPicker(const char* label, Kind kind, const std::vector<Asset>& assets,
                 std::optional<std::string>& selected, bool allowNewFile) {
  const auto current = selected ? std::ranges::find(assets, *selected, &Asset::id) : assets.end();
  const auto preview = current != assets.end() ? assetLabel(*current) :
      (allowNewFile ? "Import a file" : "Choose an asset");
  text(label);
  ImGui::SetNextItemWidth(-FLT_MIN);
  const auto id = std::string("##") + label;
  bool changed = false;
  if (ImGui::BeginCombo(id.c_str(), preview.c_str())) {
    if (allowNewFile && ImGui::Selectable("Import a file", !selected)) {
      changed = selected.has_value();
      selected.reset();
    }
    for (const auto& asset : assets) {
      if (!matches(kind, asset.kind)) continue;
      const auto name = assetLabel(asset) + "###AssetChoice";
      ImGui::PushID(asset.id.c_str());
      const bool active = selected == asset.id;
      if (ImGui::Selectable(name.c_str(), active) && !active) {
        selected = asset.id;
        changed = true;
      }
      if (active) ImGui::SetItemDefaultFocus();
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  return changed;
}

std::filesystem::path sourcePath(std::string_view path, Kind kind) {
  auto file = util::pathFromUtf8(path);
  auto extension = util::pathToUtf8(file.extension());
  for (auto& ch : extension) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  if (kind == Kind::Image) {
    if (extension != ".png" && extension != ".jpg" && extension != ".jpeg")
      throw std::invalid_argument("Choose a PNG or JPEG image.");
  } else if (extension != ".gltf" && extension != ".glb" && extension != ".ifc" && extension != ".ifcx" &&
             extension != ".bim") {
    throw std::invalid_argument("Choose a glTF, GLB, IFC, IFCX or dotBIM model.");
  }
  return file;
}

void parentPicker(Node& draft, const std::vector<Node>& nodes) {
  const auto current = draft.parent ? std::ranges::find(nodes, *draft.parent, &Node::id) : nodes.end();
  const auto preview = draft.attachment ? std::string("Attached occurrence") :
      (current == nodes.end() ? std::string("Project root") : objectLabel(*current));
  text("Parent");
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (!ImGui::BeginCombo("##AuthoredParent", preview.c_str())) return;

  std::unordered_multimap<std::uint64_t, std::uint64_t> children;
  for (const auto& node : nodes) {
    if (node.parent) children.emplace(*node.parent, node.id);
  }
  std::vector<std::uint64_t> pending{draft.id};
  std::unordered_set<std::uint64_t> excluded{draft.id};
  while (!pending.empty()) {
    const auto id = pending.back();
    pending.pop_back();
    const auto [first, last] = children.equal_range(id);
    for (auto child = first; child != last; ++child) {
      if (excluded.insert(child->second).second) pending.push_back(child->second);
    }
  }

  if (ImGui::Selectable("Project root", !draft.parent)) draft.parent.reset();
  if (!draft.parent) ImGui::SetItemDefaultFocus();
  for (const auto& node : nodes) {
    if (excluded.contains(node.id)) continue;
    const auto id = std::to_string(node.id);
    const auto name = objectLabel(node) + "###ParentChoice";
    ImGui::PushID(id.c_str());
    if (ImGui::Selectable(name.c_str(), draft.parent == node.id)) draft.parent = node.id;
    if (draft.parent == node.id) ImGui::SetItemDefaultFocus();
    ImGui::PopID();
  }
  ImGui::EndCombo();
}

bool xyzInputs(const char* scope, double* components) {
  ImGui::PushID(scope);
  bool changed = false;
  constexpr const char* labels[]{"X", "Y", "Z"};
  const auto width = ImGui::GetContentRegionAvail().x / 3.0f - ImGui::GetFontSize() * 1.6f;
  const bool inlineAxes = width >= ImGui::GetFontSize() * 3.0f;
  for (std::size_t axis = 0; axis < 3; ++axis) {
    if (axis && inlineAxes) ImGui::SameLine();
    ImGui::SetNextItemWidth(inlineAxes ? width : -ImGui::GetFontSize() * 2.0f);
    changed |= ImGui::InputDouble(labels[axis], components + axis, 0.0, 0.0, "%.9g");
  }
  ImGui::PopID();
  return changed;
}

bool finite(double value) { return std::isfinite(value); }

std::array<double, 16> adjustedTransform(const std::array<double, 16>& current,
                                         const std::array<double, 3>& rotation,
                                         const std::array<double, 3>& scale) {
  auto matrix = glm::make_mat4(current.data());
  constexpr glm::dvec3 axes[]{{1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0}};
  for (std::size_t axis = 0; axis < 3; ++axis) {
    if (rotation[axis] != 0.0)
      matrix = glm::rotate(matrix, glm::radians(std::remainder(rotation[axis], 360.0)), axes[axis]);
  }
  matrix = glm::scale(matrix, glm::make_vec3(scale.data()));
  std::array<double, 16> result;
  std::ranges::copy_n(glm::value_ptr(matrix), result.size(), result.begin());
  return result;
}

const char* invalidEdit(const Node& draft, const std::array<double, 3>& rotation,
                        const std::array<double, 3>& scale) {
  if (draft.name.empty()) return "Enter an object name.";
  if (!std::ranges::all_of(draft.localTransform, finite) || !std::ranges::all_of(rotation, finite) ||
      !std::ranges::all_of(scale, [](double value) { return finite(value) && value != 0.0; }))
    return "Use finite placement values and nonzero scale factors.";
  if (draft.text.size() > util::kMaxReviewSceneTextBytes) return "Shorten the object text.";
  if ((draft.kind == Kind::Sign || draft.kind == Kind::Image || draft.kind == Kind::Video) &&
      !std::ranges::all_of(draft.dimensions, [](double value) { return finite(value) && value > 0.0; }))
    return "Width and height must be positive.";
  if (draft.kind == Kind::Polyline && std::ranges::adjacent_find(draft.vertices) != draft.vertices.end())
    return "Consecutive vertices must have different coordinates.";
  if (!std::ranges::all_of(draft.vertices, [](const auto& vertex) { return std::ranges::all_of(vertex, finite); }))
    return "Vertices must have finite coordinates.";
  if (draft.video && (!finite(draft.video->speed) || draft.video->speed < 0.125 || draft.video->speed > 8.0))
    return "Playback speed must be from 0.125 to 8.0.";
  return nullptr;
}

} // namespace

void ReviewSceneObjectControls::setVisible(bool visible) noexcept {
  open_ = visible;
  requestFocus_ = visible;
}

void ReviewSceneObjectControls::setHistoryState(bool canUndo, bool canRedo,
                                                std::optional<std::uint64_t> revision) noexcept {
  history_ = {canUndo, canRedo};
  revision_ = revision;
}

bool ReviewSceneObjectControls::hasDraftEdits() const {
  return committed_ && (draft_ != *committed_ || rotation_ != std::array<double, 3>{} ||
                        scale_ != std::array{1.0, 1.0, 1.0});
}

EditorHistoryAvailability ReviewSceneObjectControls::historyAvailability() const {
  if (hasDraftEdits() || !requests_.empty()) return {};
  return history_;
}

void ReviewSceneObjectControls::cancelDraft() noexcept {
  committed_.reset();
  draftRevision_.reset();
}

void ReviewSceneObjectControls::submitRequest(ReviewSceneObjectRequest request) {
  if (!request.expectedRevision) {
    const bool usesDraft = committed_ && request.node.id == committed_->id;
    request.expectedRevision = usesDraft ? draftRevision_ : revision_;
  }
  requests_.push_back(std::move(request));
}

void ReviewSceneObjectControls::select(std::optional<std::uint64_t> id) {
  if (selected_ == id) return;
  selected_ = id;
  cancelDraft();
  relinkAsset_.clear();
  relinkPath_.clear();
  inspectedRelinkPath_.clear();
  relinkPathError_.clear();
  priorRelinkToken_ = 0;
  videoSeekDraft_.reset();
}

void ReviewSceneObjectControls::drawCreateMenu() {
  if (!ImGui::BeginMenu("Create")) return;
  constexpr Kind kinds[]{Kind::Point, Kind::Polyline, Kind::Sign, Kind::Image, Kind::Note, Kind::Model};
  for (const auto kind : kinds) {
    if (!ImGui::MenuItem(kindName(kind))) continue;
    setVisible(true);
    pathError_.clear();
    newAssetKind_.reset();
    if (needsAsset(kind)) {
      newAssetKind_ = kind;
      newAssetId_.reset();
      newAssetPath_.clear();
    } else {
      submitRequest({.action = Action::Create, .node = defaultNode(kind)});
    }
  }
  ImGui::EndMenu();
}

void ReviewSceneObjectControls::drawAssetCreation(const util::ReviewSceneObjects& objects) {
  if (!newAssetKind_) return;
  const auto kind = *newAssetKind_;
  const auto heading = std::format("Add {}", kind == Kind::Image ? "image" : "model");
  ImGui::SeparatorText(heading.c_str());
  if (newAssetId_ && std::ranges::find(objects.assets, *newAssetId_, &Asset::id) == objects.assets.end())
    newAssetId_.reset();
  if (std::ranges::any_of(objects.assets, [kind](const Asset& asset) { return matches(kind, asset.kind); })) {
    if (assetPicker("Source", kind, objects.assets, newAssetId_, true)) pathError_.clear();
  }

  bool submitted = false;
  try {
    if (!newAssetId_) {
      ImGui::SetNextItemWidth(-FLT_MIN);
      submitted = ImGui::InputTextWithHint("##AuthoredAssetPath",
          kind == Kind::Image ? "PNG or JPEG path" : "glTF, GLB, IFC, IFCX or .bim path", &newAssetPath_,
          ImGuiInputTextFlags_EnterReturnsTrue);
      if (ImGui::Button("Browse asset…")) {
        auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
        const auto path = kind == Kind::Image ? PickNativeSitePhotoPath(owner) :
            PickNativeModelPath(owner, NativeModelPickerMode::OpenModel);
        if (path) {
          newAssetPath_ = util::pathToUtf8(*path);
          (void)sourcePath(newAssetPath_, kind);
          pathError_.clear();
        }
      }
    }
    ImGui::BeginDisabled(!newAssetId_ && newAssetPath_.empty());
    const bool create = ImGui::Button("Create object");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel creation")) {
      newAssetKind_.reset();
      pathError_.clear();
      return;
    }
    if ((create || submitted) && (newAssetId_ || !newAssetPath_.empty())) {
      auto node = defaultNode(kind);
      std::filesystem::path path;
      if (newAssetId_) {
        node.asset = newAssetId_;
      } else {
        path = sourcePath(newAssetPath_, kind);
      }
      submitRequest({.action = Action::Create, .node = std::move(node), .assetPath = std::move(path)});
      newAssetKind_.reset();
      pathError_.clear();
    }
  } catch (const std::exception& error) {
    pathError_ = error.what();
  }
  if (!pathError_.empty()) ImGui::TextWrapped("%s", pathError_.c_str());
}

void ReviewSceneObjectControls::drawObjectList(const util::ReviewSceneObjects& objects) {
  if (objects.nodes.empty()) {
    ImGui::TextDisabled("Use Create to add a project object.");
    return;
  }
  const auto rows = std::min<std::size_t>(6, objects.nodes.size());
  const auto height = ImGui::GetTextLineHeightWithSpacing() * static_cast<float>(rows) +
      ImGui::GetStyle().WindowPadding.y * 2.0f;
  if (ImGui::BeginChild("##AuthoredObjectList", {0.0f, height}, ImGuiChildFlags_Borders)) {
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(objects.nodes.size()));
    while (clipper.Step()) {
      for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
        const auto& node = objects.nodes[static_cast<std::size_t>(index)];
        const auto id = std::to_string(node.id);
        const auto label = std::format("{}   ·   {}{}", node.name, kindName(node.kind), node.visible ? "" : " (hidden)") +
            "###AuthoredObjectRow";
        ImGui::PushID(id.c_str());
        if (ImGui::Selectable(label.c_str(), selected_ == node.id)) select(node.id);
        ImGui::PopID();
      }
    }
  }
  ImGui::EndChild();
}

void ReviewSceneObjectControls::resetDraft(const Node& node) {
  committed_ = node;
  draftRevision_ = revision_;
  draft_ = node;
  rotation_ = {};
  scale_ = {1.0, 1.0, 1.0};
  vertex_ = 0;
}

void ReviewSceneObjectControls::drawVertices() {
  auto& vertices = draft_.vertices;
  ImGui::SeparatorText("Local vertices");
  if (vertices.size() < 2) return;
  vertex_ = std::min(vertex_, vertices.size() - 1);
  const auto id = std::format("Vertex {}", vertex_ + 1);
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::BeginCombo("##AuthoredVertex", id.c_str())) {
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(vertices.size()));
    clipper.IncludeItemByIndex(static_cast<int>(vertex_));
    while (clipper.Step()) {
      for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
        const auto row = static_cast<std::size_t>(index);
        const auto& point = vertices[row];
        const auto label = std::format("{}  ·  {:.4g}, {:.4g}, {:.4g}###Vertex{}", row + 1, point[0], point[1],
                                       point[2], row);
        if (ImGui::Selectable(label.c_str(), vertex_ == row)) vertex_ = row;
        if (vertex_ == row) ImGui::SetItemDefaultFocus();
      }
    }
    ImGui::EndCombo();
  }
  xyzInputs("AuthoredVertexPosition", vertices[vertex_].data());
  ImGui::BeginDisabled(vertices.size() >= util::kMaxReviewSceneVerticesPerNode);
  if (ImGui::Button("Add vertex")) {
    const auto& last = vertices.back();
    const auto& previous = vertices[vertices.size() - 2];
    auto next = last;
    for (std::size_t axis = 0; axis < next.size(); ++axis) next[axis] += last[axis] - previous[axis];
    if (next == last || !std::ranges::all_of(next, finite)) next = previous;
    vertices.push_back(next);
    vertex_ = vertices.size() - 1;
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::BeginDisabled(vertices.size() <= 2);
  if (ImGui::Button("Remove vertex")) {
    vertices.erase(vertices.begin() + static_cast<std::ptrdiff_t>(vertex_));
    vertex_ = std::min(vertex_, vertices.size() - 1);
  }
  ImGui::EndDisabled();
}

void ReviewSceneObjectControls::drawAttachment(const Node& node, const ReviewSceneObjectContext* context, bool dirty) {
  if (!ImGui::CollapsingHeader("Occurrence attachment", ImGuiTreeNodeFlags_DefaultOpen)) return;
  const bool attached = node.attachment.has_value();
  const auto status = context && context->attachment != AttachmentState::Free ? context->attachment :
      AttachmentState::Unresolved;
  text(attachmentStatus(attached ? status : AttachmentState::Free));
  if (attached) {
    const auto& binding = *node.attachment;
    if (binding.instance) ImGui::Text("Source instance %llu", static_cast<unsigned long long>(*binding.instance));
    if (!binding.sourceKey.empty()) ImGui::TextWrapped("Source %s", binding.sourceKey.c_str());
    ImGui::TextWrapped("Occurrence %s", binding.occurrence.c_str());
    if (ImGui::TreeNode("Recorded revision")) {
      ImGui::TextWrapped("SHA-256 %s", binding.revision.digest.c_str());
      ImGui::TreePop();
    }
  }
  if (context && !context->attachmentDetail.empty())
    ImGui::TextWrapped("%s", context->attachmentDetail.c_str());
  if (context && !context->selectionLabel.empty())
    ImGui::TextWrapped("Viewport selection %s", context->selectionLabel.c_str());
  else
    ImGui::TextDisabled("Select a mesh or BIM occurrence in the viewport.");
  if (dirty) ImGui::TextDisabled("Apply or reset object edits to change the attachment.");

  ImGui::BeginDisabled(dirty || !context || !context->occurrence);
  if (attached) {
    if (ImGui::Button("Rebind to selected occurrence") && context)
      submitRequest({.action = Action::RebindToOccurrence, .node = node, .occurrence = context->occurrence});
  } else if (ImGui::Button("Attach to selected occurrence") && context) {
    submitRequest({.action = Action::AttachToOccurrence, .node = node, .occurrence = context->occurrence});
  }
  ImGui::EndDisabled();
  if (attached) {
    ImGui::BeginDisabled(dirty);
    if (ImGui::Button("Detach from occurrence"))
      submitRequest({.action = Action::DetachFromOccurrence, .node = node});
    ImGui::EndDisabled();
  }
}

void ReviewSceneObjectControls::drawAssetRelink(const Node& node, const Asset& asset,
                                                const ReviewSceneObjectContext* context, bool dirty) {
  if (!ImGui::CollapsingHeader("Relink shared asset", ImGuiTreeNodeFlags_DefaultOpen)) return;
  if (relinkAsset_ != asset.id) {
    relinkAsset_ = asset.id;
    relinkPath_.clear();
    inspectedRelinkPath_.clear();
    relinkPathError_.clear();
    priorRelinkToken_ = 0;
  }
  const auto currentPath = util::pathToUtf8(asset.path);
  ImGui::TextWrapped("Current file %s", currentPath.c_str());
  if (context && !context->assetDetail.empty()) ImGui::TextWrapped("%s", context->assetDetail.c_str());
  ImGui::TextDisabled("Relinking updates every object that uses this asset.");
  if (dirty) ImGui::TextDisabled("Apply or reset object edits to relink the committed asset.");

  const ReviewSceneAssetCandidate* candidate = context ? &context->candidate : nullptr;
  const bool inspecting = candidate && candidate->state == CandidateState::Inspecting;
  ImGui::BeginDisabled(dirty || inspecting);
  ImGui::SetNextItemWidth(-FLT_MIN);
  const bool enter = ImGui::InputTextWithHint("##AuthoredRelinkPath", "Replacement file path", &relinkPath_,
                                              ImGuiInputTextFlags_EnterReturnsTrue);
  try {
    if (ImGui::Button("Browse replacement…")) {
      auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
      std::optional<std::filesystem::path> path;
      switch (asset.kind) {
        case AssetKind::Image: path = PickNativeSitePhotoPath(owner); break;
        case AssetKind::VideoFile: path = PickNativeVideoPath(owner); break;
        case AssetKind::CameraSession: path = PickNativeModelPath(owner, NativeModelPickerMode::SelectFolder); break;
        default: path = PickNativeModelPath(owner, NativeModelPickerMode::OpenModel); break;
      }
      if (path) {
        relinkPath_ = util::pathToUtf8(*path);
        relinkPathError_.clear();
      }
    }
    ImGui::BeginDisabled(relinkPath_.empty());
    const bool inspect = ImGui::Button("Inspect replacement");
    ImGui::EndDisabled();
    if (!dirty && !inspecting && !relinkPath_.empty() && (inspect || enter)) {
      const auto path = util::pathFromUtf8(relinkPath_);
      submitRequest({.action = Action::InspectAssetReplacement, .node = node, .assetPath = path});
      inspectedRelinkPath_ = relinkPath_;
      relinkPathError_.clear();
      priorRelinkToken_ = candidate ? candidate->token : 0;
      candidate = nullptr;
    }
  } catch (const std::exception& error) {
    relinkPathError_ = error.what();
  }
  ImGui::EndDisabled();
  if (!relinkPathError_.empty()) ImGui::TextWrapped("%s", relinkPathError_.c_str());
  if (!candidate || candidate->state == CandidateState::None || inspectedRelinkPath_.empty() ||
      relinkPath_ != inspectedRelinkPath_) return;

  if (candidate->token && candidate->token == priorRelinkToken_) return;
  text(candidateStatus(candidate->state));
  if (!candidate->detail.empty()) ImGui::TextWrapped("%s", candidate->detail.c_str());
  if (candidate->state != CandidateState::Matching && candidate->state != CandidateState::Changed) return;
  const bool matching = candidate->state == CandidateState::Matching;
  if (!matching) ImGui::TextWrapped("Attachments to this asset may need rebinding.");
  ImGui::BeginDisabled(dirty || candidate->token == 0);
  if (ImGui::Button(matching ? "Relink matching asset" : "Use as new revision")) {
    const auto action = matching ? Action::RelinkMatchingAsset : Action::UseAssetRevision;
    submitRequest({.action = action, .node = node, .candidateToken = candidate->token});
    inspectedRelinkPath_.clear();
  }
  ImGui::EndDisabled();
}

void ReviewSceneObjectControls::drawVideoControls(const Node& node, const ReviewSceneObjectContext* context, bool dirty) {
  if (!node.video || !ImGui::CollapsingHeader("Recorded video", ImGuiTreeNodeFlags_DefaultOpen)) return;
  const auto& configuration = *node.video;
  if (!configuration.cameraId.empty())
    ImGui::TextWrapped("%s / %s", configuration.robotId.c_str(), configuration.cameraId.c_str());
  text(configuration.sessionTime ? "Session clock" : "Media clock");
  if (context && !context->videoStatus.empty()) text(context->videoStatus);
  if (context && !context->videoDetail.empty()) ImGui::TextWrapped("%s", context->videoDetail.c_str());
  if (context && context->videoPresentedNs)
    ImGui::TextWrapped("Presented frame %lld ns", static_cast<long long>(*context->videoPresentedNs));
  ImGui::BeginDisabled(dirty || !context || !context->canPlayVideo);
  if (ImGui::Button(context && context->videoPlaying ? "Pause video###AuthoredVideoPlay" : "Play video###AuthoredVideoPlay"))
    submitRequest({.action = Action::ToggleVideoPlayback, .node = node});
  ImGui::EndDisabled();

  if (!videoSeekDraft_) videoSeekDraft_ = std::to_string(configuration.positionNs);
  ImGui::BeginDisabled(dirty || !context || !context->canSeekVideo);
  ImGui::SetNextItemWidth(-FLT_MIN);
  const bool enter = ImGui::InputTextWithHint("##AuthoredVideoTimeNs", "Position in signed nanoseconds", &*videoSeekDraft_,
                                              ImGuiInputTextFlags_EnterReturnsTrue);
  std::string_view input = *videoSeekDraft_;
  if (input.starts_with('+') && !input.substr(1).starts_with('-')) input.remove_prefix(1);
  std::int64_t timeNs{};
  const auto parsed = std::from_chars(input.data(), input.data() + input.size(), timeNs);
  const bool valid = parsed.ec == std::errc{} && parsed.ptr == input.data() + input.size();
  ImGui::BeginDisabled(!valid);
  if ((ImGui::Button("Seek video") || enter) && valid && !dirty && context && context->canSeekVideo)
    submitRequest({.action = Action::SeekVideoPanel, .node = node, .videoPositionNs = timeNs});
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  if (!valid && !input.empty()) ImGui::TextDisabled("Enter signed nanoseconds.");
}

void ReviewSceneObjectControls::drawInspector(const util::ReviewSceneObjects& objects,
                                              const ReviewSceneObjectContext& context) {
  if (!selected_) return;
  const auto node = std::ranges::find(objects.nodes, *selected_, &Node::id);
  if (node == objects.nodes.end()) {
    select(std::nullopt);
    return;
  }
  // The runtime refreshes the world fallback when a resolved occurrence moves.
  // This keeps an in-progress local edit and carries the latest fallback on commit.
  if (committed_ && committed_->attachment && node->attachment) {
    committed_->attachment->fallbackWorld = node->attachment->fallbackWorld;
    if (draft_.attachment) draft_.attachment->fallbackWorld = node->attachment->fallbackWorld;
  }
  if (committed_ && committed_->video && node->video && committed_->video->positionNs != node->video->positionNs)
    videoSeekDraft_.reset();
  // Keep a rejected edit visible. Only an unedited draft may adopt a newer
  // document revision without the user explicitly resetting it.
  if (!hasDraftEdits() && (committed_ != *node || draftRevision_ != revision_)) resetDraft(*node);
  const bool stale = draftRevision_ != revision_ || committed_ != *node;
  const auto id = std::to_string(node->id);
  ImGui::PushID(id.c_str());
  ImGui::SeparatorText("Object properties");
  ImGui::TextDisabled("%s  ·  ID %s", kindName(node->kind), id.c_str());
  text("Name");
  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputText("##AuthoredName", &draft_.name);
  ImGui::Checkbox("Visible", &draft_.visible);
  ImGui::BeginDisabled(node->attachment.has_value());
  parentPicker(draft_, objects.nodes);
  ImGui::EndDisabled();
  if (needsAsset(draft_.kind)) {
    assetPicker("Asset", draft_.kind, objects.assets, draft_.asset, false);
    if (draft_.kind == Kind::Image && draft_.asset) {
      const auto image = std::ranges::find(objects.assets, *draft_.asset, &Asset::id);
      if (image != objects.assets.end() && image->width && image->height)
        ImGui::TextDisabled("Source image %u × %u px", image->width, image->height);
    }
  }

  if (ImGui::CollapsingHeader("Placement", ImGuiTreeNodeFlags_DefaultOpen)) {
    text(node->attachment ? "Occurrence-local position (renderer units)" : "Local position (renderer units)");
    xyzInputs("AuthoredPosition", draft_.localTransform.data() + 12);
    if (ImGui::TreeNode("Rotate or scale")) {
      text("Local rotation adjustment (degrees)");
      xyzInputs("AuthoredRotation", rotation_.data());
      text("Local scale multiplier");
      xyzInputs("AuthoredScale", scale_.data());
      ImGui::TreePop();
    }
  }

  if (draft_.kind == Kind::Point) {
    auto offset = draft_.vertices.empty() ? std::array<double, 3>{} : draft_.vertices.front();
    text("Local point offset (renderer units)");
    if (xyzInputs("AuthoredPointOffset", offset.data())) draft_.vertices = {offset};
  }
  if (draft_.kind == Kind::Polyline) drawVertices();
  if (draft_.kind == Kind::Sign || draft_.kind == Kind::Image || draft_.kind == Kind::Video) {
    text("Local size (renderer units)");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputScalarN("##AuthoredDimensions", ImGuiDataType_Double, draft_.dimensions.data(), 2,
                        nullptr, nullptr, "%.9g");
  }
  if (draft_.video) {
    ImGui::SetNextItemWidth(-ImGui::GetFontSize() * 9.0f);
    ImGui::InputDouble("Playback speed", &draft_.video->speed, 0.0, 0.0, "%.3g");
  }
  if (draft_.kind == Kind::Sign || draft_.kind == Kind::Note) {
    text(draft_.kind == Kind::Note ? "Note text" : "Sign text");
    ImGui::InputTextMultiline("##AuthoredText", &draft_.text, {-FLT_MIN, ImGui::GetTextLineHeight() * 5.0f});
  }

  const auto hasAdjustment = rotation_ != std::array<double, 3>{} || scale_ != std::array{1.0, 1.0, 1.0};
  const bool dirty = hasDraftEdits();
  const auto* error = dirty ? invalidEdit(draft_, rotation_, scale_) : nullptr;
  if (stale) ImGui::TextWrapped("The object document changed. Reset edits to reload this object.");
  if (error) ImGui::TextWrapped("%s", error);
  ImGui::BeginDisabled(!dirty || stale || error != nullptr);
  if (ImGui::Button("Apply object edits")) {
    auto candidate = draft_;
    if (hasAdjustment) candidate.localTransform = adjustedTransform(candidate.localTransform, rotation_, scale_);
    submitRequest({.action = Action::Update, .node = std::move(candidate)});
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::BeginDisabled(!dirty && !stale);
  if (ImGui::Button("Reset edits")) resetDraft(*node);
  ImGui::EndDisabled();
  ImGui::BeginDisabled(dirty || stale);
  if (ImGui::Button("Duplicate object")) submitRequest({.action = Action::Duplicate, .node = *node});
  ImGui::SameLine();
  if (ImGui::Button("Delete object")) submitRequest({.action = Action::Delete, .node = *node});
  ImGui::EndDisabled();
  const auto* currentContext = context.nodeId == node->id ? &context : nullptr;
  if (node->video) drawVideoControls(*node, currentContext, dirty || stale);
  if (node->kind != Kind::Model) {
    ImGui::TextWrapped("Review overlay • visible in editor captures that include UI.");
    ImGui::TextWrapped("Calibrated datasets capture scene geometry and exclude review overlay pixels and labels.");
    drawAttachment(*node, currentContext, dirty || stale);
  }
  if (node->asset) {
    const auto asset = std::ranges::find(objects.assets, *node->asset, &Asset::id);
    if (asset != objects.assets.end()) drawAssetRelink(*node, *asset, currentContext, dirty || stale);
  }
  ImGui::PopID();
}

void ReviewSceneObjectControls::draw(const util::ReviewSceneObjects& objects, std::string_view status,
                                     bool canUndo, bool canRedo, const ReviewSceneObjectContext& context) {
  setHistoryState(canUndo, canRedo, context.revision);
  if (!open_) return;
  if (const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
      settings && settings->DockId && ImGui::DockBuilderGetNode(settings->DockId))
    ImGui::SetNextWindowDockID(settings->DockId, ImGuiCond_FirstUseEver);
  const auto dpi = ImGui::GetStyle().FontScaleDpi;
  ImGui::SetNextWindowSize({440.0f * dpi, 650.0f * dpi}, ImGuiCond_FirstUseEver);
  if (std::exchange(requestFocus_, false)) ImGui::SetNextWindowFocus();
  if (ImGui::Begin(kReviewSceneObjectWindow, &open_)) {
    const auto history = historyAvailability();
    ImGui::BeginDisabled(!history.canUndo);
    if (ImGui::Button("Undo object edit")) submitRequest({.action = Action::Undo});
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!history.canRedo);
    if (ImGui::Button("Redo object edit")) submitRequest({.action = Action::Redo});
    ImGui::EndDisabled();
    if (hasDraftEdits())
      ImGui::TextDisabled("Apply or reset edits before undoing. Changing selection discards the draft.");
    if (!status.empty()) ImGui::TextWrapped("%.*s", static_cast<int>(status.size()), status.data());
    drawAssetCreation(objects);
    drawObjectList(objects);
    drawInspector(objects, context);
  }
  ImGui::End();
}

std::vector<ReviewSceneObjectRequest> ReviewSceneObjectControls::consumeRequests() {
  return std::exchange(requests_, {});
}

} // namespace container::ui
