#include "Container/renderer/core/RendererFrontend.h"

#include "ReviewCameraMedia.h"
#include "VideoFramePreview.h"

#include "Container/app/AppConfig.h"
#include "Container/geometry/GltfMerge.h"
#include "Container/geometry/IfcFederation.h"
#include "Container/geometry/IfcxLoader.h"
#include "Container/media/CameraArchivePlayback.h"
#include "Container/media/VideoDisplayGeometry.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewObjectPlacement.h"
#include "Container/utility/ReviewObjectSession.h"
#include "Container/renderer/temporal/TemporalCapture.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/TextureImageData.h"

#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cmath>
#include <deque>
#include <format>
#include <future>
#include <istream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using util::review::elements;
using util::review::matrix;
using util::review::placements;
using util::review::PlacementOutOfBounds;
using util::review::Placements;
using util::review::OccurrenceFrames;
using Operation = util::ReviewObjectOperation;
using Outcome = util::ReviewObjectOutcome;
using Action = ui::ReviewSceneObjectAction;
using Asset = util::ReviewSceneAsset;
using AssetKind = util::ReviewSceneAssetKind;
using Node = util::ReviewSceneNode;
using Kind = util::ReviewSceneNodeKind;
using Objects = util::ReviewSceneObjects;
using Id = std::uint64_t;
using Attachment = util::ReviewSceneAttachment;
using SourceStatus = util::ReviewProjectSourceStatus;
using AttachmentState = ui::ReviewSceneAttachmentState;
using CandidateState = ui::ReviewSceneAssetCandidateState;
using PlaybackStatus = video::PlaybackStatus;
constexpr uint64_t maxImageBytes = 32ull * 1024 * 1024;
constexpr uint64_t maxResidentImageBytes = 64ull * 1024 * 1024;
constexpr std::size_t maxActiveVideoPanels = 8;

bool recordingAsset(AssetKind kind) {
  return kind == AssetKind::VideoFile || kind == AssetKind::CameraSession;
}

std::string videoSlotKey(Id id) { return "video/" + std::to_string(id); }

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
    case Kind::Video: return "video";
  }
  return "";
}

const char* assetKindName(AssetKind kind) {
  switch (kind) {
    case AssetKind::Gltf: return "gltf";
    case AssetKind::Bim: return "bim";
    case AssetKind::Image: return "image";
    case AssetKind::VideoFile: return "videoFile";
    case AssetKind::CameraSession: return "cameraSession";
  }
  return "";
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

const char* attachmentLabel(AttachmentState state) {
  switch (state) {
    case AttachmentState::Free: return "Free";
    case AttachmentState::Resolved: return "Resolved";
    case AttachmentState::Unresolved: return "Unresolved";
    case AttachmentState::Stale: return "Stale";
  }
  return "Unresolved";
}

const char* assetStatusLabel(SourceStatus status) {
  switch (status) {
    case SourceStatus::Identical: return "Ready";
    case SourceStatus::Missing: return "Missing";
    case SourceStatus::Changed: return "Changed";
    case SourceStatus::Unreadable: return "Unreadable";
  }
  return "Unreadable";
}

util::ReviewProjectSourceInspection inspectAsset(const Asset& asset) {
  return util::InspectReviewProjectSource({.key = asset.id, .path = asset.path, .fingerprint = asset.fingerprint,
      .dependencies = asset.dependencies});
}

struct FileState {
  std::error_code error;
  fs::file_time_type mtime;
  std::uintmax_t size{};
  bool operator==(const FileState&) const = default;
};

std::vector<FileState> assetFiles(const Asset& asset) {
  std::vector<FileState> result;
  result.reserve(asset.dependencies.size() + 1);
  const auto append = [&](const fs::path& path) {
    auto& file = result.emplace_back();
    file.mtime = fs::last_write_time(path, file.error);
    if (!file.error) file.size = fs::file_size(path, file.error);
  };
  append(asset.path);
  for (const auto& dependency : asset.dependencies) append(asset.path.parent_path() / dependency.path);
  return result;
}

using ModelKey = std::tuple<Id, std::string, std::string>;

std::optional<std::string> meshOccurrence(const scene::SceneGraph& graph, uint32_t root, uint32_t leaf) {
  const auto* node = graph.getNode(leaf);
  if (!node || !node->renderable || leaf == root) return {};
  std::vector<size_t> ancestry;
  for (auto current = leaf; current != root; ) {
    const auto* child = graph.getNode(current);
    const auto* parent = child ? graph.getNode(child->parent) : nullptr;
    if (!parent || child->retired || ancestry.size() >= 512) return {};
    const auto found = std::ranges::find(parent->children, current);
    if (found == parent->children.end()) return {};
    ancestry.push_back(static_cast<size_t>(found - parent->children.begin()));
    current = child->parent;
  }
  std::string key = "mesh";
  for (auto item = ancestry.rbegin(); item != ancestry.rend(); ++item) key += '/' + std::to_string(*item);
  if (key.size() > util::kMaxReviewSceneOccurrenceBytes) return {};
  return key;
}

std::map<uint32_t, std::string> meshOccurrences(const scene::SceneGraph& graph, uint32_t root) {
  std::map<uint32_t, std::string> result;
  std::vector<uint32_t> todo{root};
  while (!todo.empty()) {
    const auto draw = todo.back();
    todo.pop_back();
    const auto* node = graph.getNode(draw);
    if (!node || node->retired) continue;
    if (node->renderable)
      if (const auto occurrence = meshOccurrence(graph, root, draw)) result.emplace(draw, *occurrence);
    todo.insert(todo.end(), node->children.begin(), node->children.end());
  }
  return result;
}

std::optional<Id> parseInstance(std::string_view key) {
  if (!key.starts_with("review-")) return {};
  key.remove_prefix(7);
  Id id{};
  const auto [end, ec] = std::from_chars(key.data(), key.data() + key.size(), id);
  if (ec != std::errc{} || end != key.data() + key.size() || !id) return {};
  return id;
}

std::optional<glm::dmat4> bimOccurrenceFrame(const BimManager& manager, std::string_view key) {
  std::optional<glm::dmat4> result;
  for (const auto index : manager.objectIndicesForSourceId(key)) {
    if (index >= manager.objectData().size()) continue;
    const glm::dmat4 frame(manager.objectData()[index].model);
    if (result && frame != *result) return {};
    result = frame;
  }
  return result;
}

bool validOccurrenceFrame(const glm::dmat4& frame) {
  return util::InspectReviewScenePlacement(elements(frame)) == util::ReviewScenePlacementIssue::None;
}

struct Binding {
  Attachment target;
  glm::dmat4 frame{1.0};
  std::string label;
};

struct AttachmentResolution {
  AttachmentState state{AttachmentState::Unresolved};
  std::optional<glm::dmat4> frame;
  std::string detail;
};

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

  glm::dmat4 fitPanel(const ui::GuiPanelBounds& bounds, glm::dvec3 preferredOrigin,
                     std::array<double, 2>& dimensions) const {
    const glm::dvec2 offset = glm::dvec2(bounds.position) - glm::dvec2(viewport_->Pos.x, viewport_->Pos.y);
    const auto minimum = glm::max(offset, glm::dvec2(0.0));
    const auto maximum = glm::min(offset + glm::dvec2(bounds.size), viewportPixels_);
    if (!glm::all(glm::greaterThan(maximum, minimum)))
      throw std::runtime_error("The viewport has no room to place the video panel.");

    const auto preferredClip = projection_ * glm::dvec4(preferredOrigin, 1.0);
    const auto preferredDepth = preferredClip.z / preferredClip.w;
    if (!(preferredClip.w > 0.0 && std::isfinite(preferredDepth)))
      throw std::runtime_error("The active camera could not place the video panel.");
    // Keep the preferred depth inside the camera's near and far planes.
    const auto depth = std::clamp(preferredDepth, 1e-5, 1.0 - 1e-5);
    const auto inverse = glm::inverse(projection_);
    const auto worldAt = [&](glm::dvec2 pixel) {
      const auto uv = pixel / viewportPixels_;
      const auto point = inverse * glm::dvec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
      return glm::dvec3(point) / point.w;
    };

    const auto center = (minimum + maximum) * 0.5;
    const auto origin = worldAt(center);
    const auto right = worldAt({maximum.x, center.y}) - origin;
    const auto up = worldAt({center.x, minimum.y}) - origin;
    const auto halfWidth = glm::length(right);
    const auto halfHeight = glm::length(up);
    if (!(std::isfinite(halfWidth) && halfWidth > 0.0 && std::isfinite(halfHeight) && halfHeight > 0.0))
      throw std::runtime_error("The active camera could not place the video panel.");

    // Use up to 90% of the visible width or height while preserving the aspect ratio.
    const auto scale = std::min({1.0, 1.8 * halfWidth / dimensions[0], 1.8 * halfHeight / dimensions[1]});
    dimensions[0] *= scale;
    dimensions[1] *= scale;
    const auto horizontal = right / halfWidth;
    const auto vertical = up / halfHeight;
    const auto normal = glm::normalize(glm::cross(horizontal, vertical));
    return {glm::dvec4(horizontal, 0), glm::dvec4(vertical, 0),
            glm::dvec4(normal, 0), glm::dvec4(origin, 1)};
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

struct ReviewMediaJob {
  std::future<PreparedReviewCameraAsset> result;
  std::jthread worker;

  explicit ReviewMediaJob(std::packaged_task<PreparedReviewCameraAsset(std::stop_token)> task)
      : result(task.get_future()), worker([task = std::move(task)](std::stop_token stop) mutable { task(stop); }) {}

  bool ready() const { return result.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }
};

const char* playbackStatus(PlaybackStatus status) {
  switch (status) {
    case PlaybackStatus::Idle: return "Waiting for recording";
    case PlaybackStatus::Opening: return "Opening video";
    case PlaybackStatus::Paused: return "Paused";
    case PlaybackStatus::Playing: return "Playing";
    case PlaybackStatus::Seeking: return "Seeking";
    case PlaybackStatus::Ended: return "Ended";
    case PlaybackStatus::Failed: return "Playback error";
    case PlaybackStatus::Unavailable: return "Decoder unavailable";
  }
  return "Unavailable";
}

bool frameCanBeDrawn(PlaybackStatus status) {
  return status == PlaybackStatus::Paused || status == PlaybackStatus::Playing || status == PlaybackStatus::Ended;
}

const char* archiveAvailability(video::CameraTimelineStatus status) {
  using Time = video::CameraTimelineStatus;
  switch (status) {
    case Time::Empty: return "No recorded frames";
    case Time::Unsynchronized: return "No session clock mapping";
    case Time::NotStarted: return "Track not started";
    case Time::Available: return "";
    case Time::Gap: return "Gap in recording";
    case Time::Ended: return "Track ended";
  }
  return "";
}

struct ReviewVideoFrame {
  uint64_t serial{};
  std::optional<int64_t> timeNs;
  uint32_t width{}, height{};
  double rotationDegrees{};
  double displayAspectRatio{};
};

struct ReviewVideoPanel {
  using Clock = std::chrono::steady_clock;
  struct SessionClock {
    Clock::time_point started;
    int64_t origin;
    double speed;

    [[nodiscard]] int64_t positionAt(Clock::time_point now, int64_t end) const {
      const auto elapsed = std::chrono::duration<long double, std::nano>(now - started).count();
      const auto target = static_cast<long double>(origin) + elapsed * speed;
      if (target >= static_cast<long double>(end)) return end;
      return static_cast<int64_t>(target);
    }
  };

  Asset source;
  std::unique_ptr<video::VideoPlayback> file;
  std::unique_ptr<video::CameraArchivePlayback> archive;
  std::shared_ptr<const video::VideoFrame> frame;
  std::optional<int64_t> issuedPosition, frameTime, sessionStart, sessionEnd, sessionRequested;
  std::optional<SessionClock> sessionClock;
  std::optional<ReviewVideoFrame> pending, presented;
  uint64_t workerSerial{}, uploadSerial{};
  std::string status, detail, failure;
  bool canPlay{}, canSeek{}, playing{};

  std::optional<int64_t> positionForSave(const util::ReviewSceneVideo& settings,
                                         bool samplePlayingPosition = false) const {
    if (issuedPosition != settings.positionNs) return {};
    if (file) {
      const auto snapshot = file->snapshot(samplePlayingPosition);
      if (snapshot.requestedPts) return issuedPosition;
      if (const auto position = reviewCameraPlaybackTimeNs(snapshot)) return position;
    } else if (archive && !settings.sessionTime) {
      const auto snapshot = archive->snapshot(samplePlayingPosition);
      if (snapshot.requestedMediaNs) return snapshot.requestedMediaNs;
      // Placed panels reopen paused on the displayed frame. Their position
      // does not encode the Camera Player's held preview at the media endpoint.
      if (snapshot.status == video::PlaybackStatus::Ended) {
        if (snapshot.index) return snapshot.index->mediaNs;
      } else if (snapshot.playbackMediaNs) {
        return snapshot.playbackMediaNs;
      }
    }
    if (samplePlayingPosition && sessionClock && sessionEnd)
      return sessionClock->positionAt(Clock::now(), *sessionEnd);
    if (!sessionClock && sessionRequested) return sessionRequested;
    if (frame && frameTime) return frameTime;
    if (sessionRequested) return sessionRequested;
    return presented ? presented->timeNs : std::nullopt;
  }

  void open(const util::ReviewSceneVideo& settings, const std::shared_ptr<const video::CameraSessionReader>& catalog) {
    if (source.kind == AssetKind::VideoFile) {
      file = std::make_unique<video::VideoPlayback>(true);
      file->open(source.path);
      return;
    }
    if (!catalog) throw std::runtime_error("The recorded camera session is unavailable.");
    const auto tracks = catalog->tracks();
    const video::CameraSessionTrackId id{settings.robotId, settings.cameraId};
    const auto track = std::ranges::find(tracks, id, &video::CameraSessionTrackInfo::id);
    if (track == tracks.end()) throw std::runtime_error("This robot and camera track is absent from the session.");
    sessionStart = track->firstSessionNs;
    sessionEnd = track->endSessionNs;
    archive = std::make_unique<video::CameraArchivePlayback>();
    archive->open(catalog, static_cast<std::size_t>(track - tracks.begin()));
  }

  void toggle(const util::ReviewSceneVideo& settings) {
    if (!canPlay) return;
    if (file) file->togglePlayback();
    if (!archive) return;
    if (!settings.sessionTime) {
      archive->togglePlayback();
    } else if (sessionClock) {
      sessionClock.reset();
      if (sessionRequested) archive->seek(*sessionRequested);
    } else if (sessionStart && sessionEnd) {
      const auto cursor = sessionRequested.value_or(frameTime.value_or(settings.positionNs));
      const auto from = cursor >= *sessionEnd ? *sessionStart : std::max(*sessionStart, cursor);
      sessionClock = SessionClock{Clock::now(), from, settings.speed};
    }
  }

  void update(const util::ReviewSceneVideo& settings, uint64_t& serialSequence) {
    pending.reset();
    if (!failure.empty()) {
      status = "Playback error";
      detail = failure;
      return;
    }
    const bool seek = issuedPosition != settings.positionNs;
    if (file) {
      auto view = file->snapshot();
      if (view.speed != settings.speed) file->setSpeed(settings.speed);
      if (seek && view.description) {
        const auto target = reviewCameraSeekAt(settings.positionNs, view.description->timeBase);
        if (!target) throw std::invalid_argument("The nanosecond position is outside this video's PTS range.");
        if (file->seek(target->pts, target->nanosecondsAfterPts)) {
          issuedPosition = settings.positionNs;
          presented.reset();
          view = file->snapshot();
        }
      }
      canSeek = view.description.has_value() && view.status != PlaybackStatus::Failed && view.status != PlaybackStatus::Unavailable;
      canPlay = canSeek && view.frame && view.status != PlaybackStatus::Seeking;
      playing = view.status == PlaybackStatus::Playing;
      status = playbackStatus(view.status);
      detail = view.message;
      frameTime = reviewCameraTimeNs(view.frame ? std::optional{view.frame->pts} : std::nullopt,
                                     view.description ? view.description->timeBase : video::TimeBase{});
      workerFrame(frameCanBeDrawn(view.status) ? std::move(view.frame) : nullptr, view.frameSerial, serialSequence);
    } else if (archive) {
      if (seek) {
        sessionClock.reset();
        if (settings.sessionTime) {
          sessionRequested = settings.positionNs;
          archive->seek(settings.positionNs);
        } else {
          archive->seekMedia(settings.positionNs);
        }
        issuedPosition = settings.positionNs;
        presented.reset();
      }
      if (sessionClock && sessionEnd) {
        const auto now = Clock::now();
        if (sessionClock->speed != settings.speed)
          sessionClock = SessionClock{now, sessionRequested.value_or(sessionClock->origin), settings.speed};
        const auto time = sessionClock->positionAt(now, *sessionEnd);
        if (time != sessionRequested) archive->follow(time);
        sessionRequested = time;
        if (time == *sessionEnd) sessionClock.reset();
      }
      auto view = archive->snapshot();
      if (view.speed != settings.speed) archive->setSpeed(settings.speed);
      canSeek = view.status != PlaybackStatus::Failed && view.status != PlaybackStatus::Unavailable;
      canPlay = canSeek && (settings.sessionTime ? sessionStart && sessionEnd : view.canTogglePlayback);
      playing = sessionClock.has_value() || view.status == PlaybackStatus::Playing;
      status = playbackStatus(playing ? PlaybackStatus::Playing : view.status);
      detail = view.message.empty() ? archiveAvailability(view.availability) : view.message;
      frameTime = view.index ? (settings.sessionTime ? view.index->sessionNs : view.index->mediaNs) : std::nullopt;
      const bool following = sessionClock && view.status == PlaybackStatus::Seeking &&
          view.availability == video::CameraTimelineStatus::Available;
      workerFrame(frameCanBeDrawn(view.status) || following ? std::move(view.frame) : nullptr,
          view.frameSerial, serialSequence);
    }
  }

  void workerFrame(std::shared_ptr<const video::VideoFrame> pixels, uint64_t serial, uint64_t& serialSequence) {
    frame = std::move(pixels);
    if (frame && serial != workerSerial) {
      workerSerial = serial;
      uploadSerial = ++serialSequence;
    }
  }
};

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
    // Ordinals describe the imported occurrence, independent of later
    // editor reparenting or ordering of its graph children.
    std::map<uint32_t, std::string> occurrences;
  };
  struct AssetObservation {
    Asset source;
    util::ContentFingerprint revision;
    util::ReviewProjectSourceInspection inspection;
    std::vector<FileState> files;
    std::shared_ptr<const video::CameraSessionReader> catalog;
    std::unique_ptr<ReviewMediaJob> media;
  };
  struct Relink {
    std::uint64_t token{};
    Asset original, replacement;
    CandidateState status{CandidateState::None};
    std::string detail;
    std::unique_ptr<ReviewMediaJob> media;
    bool confirming{};
    Id expectedRevision{}, expectedNode{};
  };
  util::ReviewObjectSession session;
  const Objects& document{session.document()};
  std::optional<ui::ReviewSceneObjectRequest> directRequest;
  std::string lastOutcome, lastRoute;
  std::map<Id, size_t> nodeIndices;
  Placements world;
  std::deque<FrameSlots> slots;
  std::map<std::string, ImagePreview, std::less<>> images;
  std::map<Id, ReviewVideoPanel> videos;
  std::map<ModelKey, ModelBinding> meshes;
  std::map<std::string, AssetObservation, std::less<>> assetStates;
  std::optional<Relink> relink;
  std::map<Id, AttachmentResolution> attachments;
  std::optional<Binding> selectedBinding;
  std::chrono::steady_clock::time_point nextAssetCheck{};
  std::map<Id, std::string> bimErrors;
  std::map<Id, std::string> displayed;
  std::string status;
  std::uint64_t graphIdentity{};
  std::uint64_t imageSerial{};
  std::uint64_t videoSerial{};
  std::uint64_t relinkSerial{};
  bool visualsDirty{true};

  void refreshDocument() {
    world = placements(document);
    nodeIndices.clear();
    for (size_t i = 0; i < document.nodes.size(); ++i) nodeIndices.emplace(document.nodes[i].id, i);
    visualsDirty = true;
  }

  bool apply(util::ReviewObjectCommand command, const std::optional<util::ReviewObjectOccurrence>& current = {}) {
    const auto result = session.apply(std::move(command), current);
    status = result.message;
    switch (result.outcome) {
      case Outcome::Applied: lastOutcome = "applied"; refreshDocument(); break;
      case Outcome::Unchanged: lastOutcome = "unchanged"; break;
      case Outcome::Canceled: lastOutcome = "canceled"; break;
      case Outcome::Rejected: lastOutcome = "rejected"; return false;
      case Outcome::Stale: lastOutcome = "stale"; return false;
    }
    return true;
  }

  [[nodiscard]] const Node* node(Id id) const {
    const auto found = nodeIndices.find(id);
    return found == nodeIndices.end() ? nullptr : &document.nodes[found->second];
  }

  [[nodiscard]] const AssetObservation* assetState(std::string_view id) const {
    const auto found = assetStates.find(id);
    return found == assetStates.end() ? nullptr : &found->second;
  }

  [[nodiscard]] std::optional<ModelKey> modelKey(const Node& node) const {
    if (!node.asset) return {};
    const auto* asset = assetState(*node.asset);
    if (!asset || asset->inspection.status != SourceStatus::Identical) return {};
    return ModelKey{node.id, *node.asset, asset->revision.digest};
  }

  void refreshAssets() {
    for (auto& [id, observed] : assetStates) {
      if (!observed.media || !observed.media->ready()) continue;
      try {
        observed.catalog = observed.media->result.get().catalog;
        observed.inspection = {.status = SourceStatus::Identical, .path = observed.source.path};
      } catch (const std::exception& error) {
        const auto missing = std::ranges::any_of(observed.files, [](const FileState& file) {
          return file.error == std::errc::no_such_file_or_directory;
        });
        observed.inspection = {.status = missing ? SourceStatus::Missing : SourceStatus::Unreadable,
            .path = observed.source.path, .message = error.what()};
      }
      observed.media.reset();
    }
    const auto now = std::chrono::steady_clock::now();
    const bool poll = now >= nextAssetCheck;
    if (!poll && !visualsDirty) return;
    if (poll) nextAssetCheck = now + std::chrono::milliseconds(750);
    std::set<std::string_view> usedMedia;
    std::size_t activePanels{};
    for (const auto& node : document.nodes) {
      if (!node.video || !node.asset || !world.at(node.id).visible) continue;
      if (++activePanels > maxActiveVideoPanels) break;
      usedMedia.insert(*node.asset);
    }
    std::erase_if(assetStates, [&](const auto& entry) {
      return (recordingAsset(entry.second.source.kind) && !usedMedia.contains(entry.first)) ||
          std::ranges::find(document.assets, entry.first, &Asset::id) == document.assets.end();
    });
    for (const auto& asset : document.assets) {
      if (recordingAsset(asset.kind) && !usedMedia.contains(asset.id)) continue;
      const auto [item, inserted] = assetStates.try_emplace(asset.id);
      auto& observed = item->second;
      const bool changedReference = inserted || observed.source != asset;
      if (!poll && !changedReference) continue;
      auto files = assetFiles(asset);
      if (!changedReference && files == observed.files) continue;
      if (recordingAsset(asset.kind)) {
        observed.source = asset;
        observed.revision = util::ReviewSceneAssetRevision(asset);
        observed.files = std::move(files);
        observed.catalog.reset();
        observed.inspection = {.status = SourceStatus::Unreadable, .path = asset.path,
            .message = "Verifying recorded media."};
        observed.media = std::make_unique<ReviewMediaJob>(
            std::packaged_task<PreparedReviewCameraAsset(std::stop_token)>(
                [asset](std::stop_token stop) { return openReviewCameraAsset(asset, stop); }));
        continue;
      }
      auto inspection = inspectAsset(asset);
      const bool changedStatus = changedReference || inspection.status != observed.inspection.status;
      if (changedReference) {
        observed.source = asset;
        observed.revision = util::ReviewSceneAssetRevision(asset);
      }
      observed.files = std::move(files);
      observed.inspection = std::move(inspection);
      if (!changedStatus) continue;
      visualsDirty = true;
      images.erase(asset.id);
      std::erase_if(meshes, [&](const auto& binding) {
        return std::get<1>(binding.first) == asset.id && !binding.second.diagnostic.empty();
      });
    }
  }

  void refreshVideoPanels() {
    std::set<Id> active;
    for (auto& node : document.nodes) {
      if (!node.video || !node.asset || active.size() >= maxActiveVideoPanels) continue;
      const auto* asset = assetState(*node.asset);
      if (!world.at(node.id).visible || !asset || asset->inspection.status != SourceStatus::Identical) continue;
      active.insert(node.id);
      auto& panel = videos[node.id];
      if (panel.source != asset->source) {
        if (const auto position = panel.positionForSave(*node.video))
          session.observeVideoPosition(nodeIndices.at(node.id), *position);
        panel = {};
        panel.source = asset->source;
        try {
          panel.open(*node.video, asset->catalog);
        } catch (const std::exception& error) {
          panel.failure = error.what();
        }
      }
      try {
        panel.update(*node.video, videoSerial);
      } catch (const std::exception& error) {
        panel.status = "Playback error";
        panel.detail = error.what();
        panel.canPlay = false;
        panel.frame.reset();
      }
    }
    std::erase_if(videos, [&](const auto& entry) {
      if (active.contains(entry.first)) return false;
      const auto index = nodeIndices.find(entry.first);
      if (index != nodeIndices.end() && document.nodes[index->second].video) {
        auto& video = *document.nodes[index->second].video;
        if (const auto position = entry.second.positionForSave(video))
          session.observeVideoPosition(index->second, *position);
      }
      return true;
    });
  }

  void finishMediaRelink() {
    if (!relink || !relink->media || !relink->media->ready()) return;
    auto& candidate = *relink;
    try {
      auto resolved = candidate.media->result.get();
      candidate.media.reset();
      if (resolved.asset.kind != candidate.original.kind)
        throw std::invalid_argument("Choose a replacement of the same recording type.");
      resolved.asset.id = candidate.original.id;
      if (candidate.confirming) {
        if (candidate.replacement != resolved.asset)
          throw std::invalid_argument("The shared recording changed after inspection. Inspect it again.");
        if (!apply({.operation = Operation::ReplaceAsset, .expectedRevision = candidate.expectedRevision,
                    .node = {.id = candidate.expectedNode}, .asset = std::move(resolved.asset),
                    .previousAsset = candidate.original}))
          throw std::invalid_argument(status);
        relink.reset();
      } else {
        candidate.replacement = std::move(resolved.asset);
        const bool matching = util::ReviewSceneAssetRevision(candidate.original) ==
            util::ReviewSceneAssetRevision(candidate.replacement);
        candidate.status = matching ? CandidateState::Matching : CandidateState::Changed;
        candidate.detail = matching ? "Matches the saved recording and its committed files." :
            "The recording revision differs. Existing panels and camera tiles share the replacement.";
      }
    } catch (const std::exception& error) {
      candidate.media.reset();
      candidate.status = CandidateState::Unavailable;
      candidate.detail = error.what();
      if (candidate.confirming) status = candidate.detail;
    }
  }

  [[nodiscard]] std::string legacyMeshKey(const RendererFrontend& renderer, uint32_t draw) const;
  [[nodiscard]] std::optional<Binding> captureSelected(const RendererFrontend& renderer) const;
  [[nodiscard]] AttachmentResolution resolve(const RendererFrontend& renderer, const Attachment& attachment,
      const std::optional<util::ReviewProjectSelection>& legacyMesh,
      const std::optional<util::ReviewProjectSelection>& legacyBim,
      std::map<std::string, std::optional<glm::dmat4>, std::less<>>& legacyFrames) const;
  void refreshAttachments(const RendererFrontend& renderer);

};

std::string RendererFrontend::AuthoredScene::legacyMeshKey(const RendererFrontend& renderer, uint32_t draw) const {
  const auto identity = renderer.measurementGltfDrawIdentity(draw);
  if (!identity || !renderer.subs_.sceneManager) return {};
  return std::format("gltf/{}/{}/{}/{}", renderer.subs_.sceneManager->selectedScene(),
      (*identity)[0], (*identity)[1], (*identity)[2]);
}

std::optional<Binding> RendererFrontend::AuthoredScene::captureSelected(const RendererFrontend& renderer) const {
  if (const auto* manager = renderer.subs_.bimManager.get();
      manager && renderer.selectedBimObjectIndex_ < manager->objectData().size()) {
    const auto row = manager->metadataForObject(renderer.selectedBimObjectIndex_);
    if (!row || row->sourceId.empty()) return {};
    const auto physical = bimOccurrenceFrame(*manager, row->sourceId);
    if (!physical || !validOccurrenceFrame(*physical)) return {};
    const auto label = row->displayName.empty() ? std::string(row->sourceId) : std::string(row->displayName);
    if (const auto scoped = geometry::ifc::SplitIfcFederationSourceId(row->sourceId)) {
      const auto id = parseInstance(scoped->sourceKey);
      const auto* instance = id ? node(*id) : nullptr;
      if (!instance || !instance->asset || !modelKey(*instance) || bimErrors.contains(*id)) return {};
      const auto* asset = assetState(*instance->asset);
      return Binding{{*id, asset->source.id, asset->revision, "bim/" + std::string(scoped->rawSourceId)}, *physical,
          std::format("{} / {}", instance->name, label)};
    }
    if (const auto legacy = renderer.reviewMeasurementSourceIdentity(true)) {
      return Binding{{std::nullopt, legacy->sourceKey, legacy->fingerprint, "bim/" + std::string(row->sourceId)},
          *physical, label};
    }
    return {};
  }

  const auto draw = renderer.sceneState_.selectedMeshNode;
  const auto* leaf = renderer.sceneGraph_.getNode(draw);
  if (!leaf || !leaf->renderable || leaf->retired || !validOccurrenceFrame(glm::dmat4(leaf->worldTransform))) return {};
  const auto frame = glm::dmat4(leaf->worldTransform);
  for (const auto& [key, binding] : meshes) {
    const auto used = binding.occurrences.find(draw);
    if (used == binding.occurrences.end()) continue;
    const auto* instance = node(std::get<0>(key));
    if (!instance || !instance->asset || modelKey(*instance) != key || !binding.diagnostic.empty()) return {};
    const auto* asset = assetState(*instance->asset);
    return Binding{{instance->id, asset->source.id, asset->revision, used->second}, frame,
        std::format("{} / {}", instance->name, leaf->name)};
  }
  const auto legacy = renderer.reviewMeasurementSourceIdentity(false);
  const auto occurrence = legacyMeshKey(renderer, draw);
  if (!legacy || occurrence.empty()) return {};
  return Binding{{std::nullopt, legacy->sourceKey, legacy->fingerprint, occurrence}, frame, leaf->name};
}

AttachmentResolution RendererFrontend::AuthoredScene::resolve(const RendererFrontend& renderer,
    const Attachment& attachment, const std::optional<util::ReviewProjectSelection>& legacyMesh,
    const std::optional<util::ReviewProjectSelection>& legacyBim,
    std::map<std::string, std::optional<glm::dmat4>, std::less<>>& legacyFrames) const {
  constexpr auto unresolved = AttachmentState::Unresolved;
  constexpr auto stale = AttachmentState::Stale;
  const bool isBim = attachment.occurrence.starts_with("bim/");
  std::optional<glm::dmat4> frame;
  const auto* manager = renderer.subs_.bimManager.get();
  if (attachment.instance) {
    const auto* instance = node(*attachment.instance);
    if (!instance || !instance->asset) return {unresolved, {}, "The recorded model instance is unavailable."};
    if (*instance->asset != attachment.sourceKey)
      return {stale, {}, "The instance now references a different model asset."};
    const auto* asset = assetState(*instance->asset);
    if (!asset) return {unresolved, {}, "The model asset is unavailable."};
    if (asset->revision != attachment.revision || asset->inspection.status == SourceStatus::Changed)
      return {stale, {}, "The model revision changed. Select the intended occurrence and rebind."};
    if (asset->inspection.status != SourceStatus::Identical)
      return {unresolved, {}, "The verified model file is unavailable."};
    if (isBim && asset->source.kind == AssetKind::Bim && manager && !bimErrors.contains(instance->id)) {
      const auto sourceId = geometry::ifc::QualifyIfcFederationSourceId("review-" + std::to_string(instance->id),
          std::string_view(attachment.occurrence).substr(4));
      frame = bimOccurrenceFrame(*manager, sourceId);
    } else if (!isBim && asset->source.kind == AssetKind::Gltf) {
      const auto found = meshes.find(*modelKey(*instance));
      if (found != meshes.end() && found->second.diagnostic.empty()) {
        const auto occurrence = std::ranges::find_if(found->second.occurrences,
            [&](const auto& entry) { return entry.second == attachment.occurrence; });
        if (occurrence != found->second.occurrences.end()) {
          const auto* leaf = renderer.sceneGraph_.getNode(occurrence->first);
          if (leaf && !leaf->retired && leaf->renderable) frame = glm::dmat4(leaf->worldTransform);
        }
      }
    }
  } else {
    const auto& legacy = isBim ? legacyBim : legacyMesh;
    if (renderer.legacyReviewSceneSourceChanged(attachment.sourceKey) ||
        (legacy && legacy->sourceKey == attachment.sourceKey && legacy->fingerprint != attachment.revision))
      return {stale, {}, "The project source revision changed. Select the intended occurrence and rebind."};
    if (!legacy || legacy->sourceKey != attachment.sourceKey)
      return {unresolved, {}, "The recorded project source is unavailable."};
    if (isBim && manager) {
      frame = bimOccurrenceFrame(*manager, std::string_view(attachment.occurrence).substr(4));
    } else if (const auto found = legacyFrames.find(attachment.occurrence); found != legacyFrames.end()) {
      frame = found->second;
    }
  }
  if (!frame || !validOccurrenceFrame(*frame))
    return {unresolved, {}, "The recorded occurrence is not available in the verified scene."};
  return {AttachmentState::Resolved, frame, "Following the verified model occurrence."};
}

void RendererFrontend::AuthoredScene::refreshAttachments(const RendererFrontend& renderer) {
  if (std::ranges::none_of(document.nodes, [](const auto& node) { return node.attachment.has_value(); })) {
    attachments.clear();
    return;
  }
  bool needsMesh = false, needsBim = false;
  std::map<std::string, std::optional<glm::dmat4>, std::less<>> legacyFrames;
  for (const auto& node : document.nodes) {
    if (!node.attachment || node.attachment->instance) continue;
    if (node.attachment->occurrence.starts_with("bim/")) needsBim = true;
    else {
      needsMesh = true;
      legacyFrames.try_emplace(node.attachment->occurrence);
    }
  }
  const auto legacyMesh = needsMesh ? renderer.reviewMeasurementSourceIdentity(false) : std::nullopt;
  const auto legacyBim = needsBim ? renderer.reviewMeasurementSourceIdentity(true) : std::nullopt;
  if (legacyMesh) {
    std::set<std::string_view> ambiguous;
    for (const auto draw : renderer.sceneGraph_.renderableNodes()) {
      const auto found = legacyFrames.find(legacyMeshKey(renderer, draw));
      if (found == legacyFrames.end() || ambiguous.contains(found->first)) continue;
      const auto* leaf = renderer.sceneGraph_.getNode(draw);
      if (!leaf || leaf->retired || !renderer.sceneGraph_.isNodeActive(draw)) continue;
      if (found->second) {
        found->second.reset();
        ambiguous.insert(found->first);
      } else found->second = glm::dmat4(leaf->worldTransform);
    }
  }
  OccurrenceFrames frames;
  attachments.clear();
  for (const auto& node : document.nodes) {
    if (!node.attachment) continue;
    auto answer = resolve(renderer, *node.attachment, legacyMesh, legacyBim, legacyFrames);
    if (answer.frame && !validOccurrenceFrame(*answer.frame * matrix(node.localTransform)))
      answer = {AttachmentState::Unresolved, {}, "The occurrence placement exceeds the project coordinate range."};
    if (answer.frame) frames.emplace(node.id, *answer.frame);
    attachments.emplace(node.id, std::move(answer));
  }
  Placements placed;
  for (;;) {
    try {
      placed = placements(document, frames);
      break;
    } catch (const PlacementOutOfBounds& error) {
      const auto* affected = node(error.id);
      while (affected && !affected->attachment) affected = affected->parent ? node(*affected->parent) : nullptr;
      if (!affected || !frames.erase(affected->id)) throw;
      attachments.at(affected->id) =
          {AttachmentState::Unresolved, {}, "Following the occurrence would place a child outside the project range."};
    }
  }
  for (auto& node : document.nodes) {
    const auto& next = placed.at(node.id);
    if (node.attachment && frames.contains(node.id))
      session.observeFallback(nodeIndices.at(node.id), elements(next.world));
    if (node.kind == Kind::Model && next != world.at(node.id)) visualsDirty = true;
  }
  world = std::move(placed);
}

bool RendererFrontend::hasReviewSceneObjects() const {
  return authoredScene_ && !authoredScene_->document.nodes.empty();
}

const util::ReviewSceneAsset* RendererFrontend::findReviewCameraAsset(std::string_view id) const {
  if (!authoredScene_) return nullptr;
  const auto& assets = authoredScene_->document.assets;
  const auto found = std::ranges::find(assets, id, &Asset::id);
  return found == assets.end() || !recordingAsset(found->kind) ? nullptr : &*found;
}

void RendererFrontend::putReviewCameraAsset(util::ReviewSceneAsset asset) {
  if (!recordingAsset(asset.kind)) throw std::invalid_argument("Choose a recorded video or camera session.");
  if (!authoredScene_) authoredScene_ = std::make_shared<AuthoredScene>();
  auto& state = *authoredScene_;
  if (!state.apply({.operation = Operation::CommitRecording, .expectedRevision = state.session.revision(),
                    .asset = std::move(asset)}))
    throw std::invalid_argument(state.status);
}

bool RendererFrontend::reviewObjectsDirty() const {
  return authoredScene_ && authoredScene_->session.dirty();
}

void RendererFrontend::markReviewObjectsSaved() {
  if (authoredScene_) authoredScene_->session.markSaved();
}

void RendererFrontend::placeReviewCameraPanel(std::string_view assetId, const util::ReviewSceneVideo& settings,
                                              std::array<double, 2> dimensions) {
  const auto* asset = findReviewCameraAsset(assetId);
  if (!asset || !subs_.guiManager) throw std::invalid_argument("Open a recorded source before placing its video.");
  auto& state = *authoredScene_;
  auto& controls = subs_.guiManager->reviewSceneObjectControls();
  const auto& camera = buffers_.cameraData;
  const auto distance = std::max(2.5, 1.7 * std::max(dimensions[0], dimensions[1]));
  const auto forward = glm::normalize(glm::dvec3(camera.cameraForward));
  const auto preferredOrigin = glm::dvec3(camera.cameraWorldPosition) + distance * forward;
  const auto viewport = subs_.guiManager->workspaceLayout(
      !svc_.config.liveRobotSensorPath.empty(), bimTwin_.has_value()).center;
  const glm::dmat4 projection(camera.unjitteredViewProj);
  const auto pose = Projector(projection).fitPanel(viewport, preferredOrigin, dimensions);
  Node panel{.kind = Kind::Video, .asset = asset->id, .dimensions = dimensions, .video = settings};
  panel.name = settings.cameraId.empty() ? "Video panel" : settings.robotId + " / " + settings.cameraId;
  panel.localTransform = elements(pose);
  if (!state.session.select(controls.selectedNode()) ||
      !state.apply({.operation = Operation::Create, .expectedRevision = state.session.revision(),
                    .node = std::move(panel)}))
    throw std::invalid_argument(state.status.empty() ? "Select an authored object." : state.status);
  controls.select(state.session.selected());
  controls.setVisible(true);
}

void RendererFrontend::captureReviewSceneObjects(util::ReviewProject& project, bool samplePlayingPosition) const {
  if (!authoredScene_) return;
  project.sceneObjects = authoredScene_->document;
  for (auto& node : project.sceneObjects.nodes) {
    if (!node.video) continue;
    const auto panel = authoredScene_->videos.find(node.id);
    if (panel != authoredScene_->videos.end()) {
      if (const auto position = panel->second.positionForSave(*node.video, samplePlayingPosition))
        node.video->positionNs = *position;
    }
  }
}

void RendererFrontend::restoreReviewSceneObjects(const util::ReviewSceneObjects& objects) {
  if (!authoredScene_ && objects.nodes.empty() && objects.assets.empty()) return;
  if (!authoredScene_) authoredScene_ = std::make_shared<AuthoredScene>();
  auto& state = *authoredScene_;
  state.session.restore(objects);
  state.refreshDocument();
  state.directRequest.reset();
  state.lastOutcome.clear();
  state.lastRoute.clear();
  state.images.clear();
  state.videos.clear();
  state.assetStates.clear();
  state.relink.reset();
  state.attachments.clear();
  state.selectedBinding.reset();
  state.nextAssetCheck = {};
  state.status.clear();
  if (subs_.guiManager) {
    auto& controls = subs_.guiManager->reviewSceneObjectControls();
    controls.select(std::nullopt);
    controls.setHistoryState(false, false, state.session.revision());
  }
}

void RendererFrontend::applyCaptureReviewObject(const temporal::CaptureReviewObject& event) {
  using Request = temporal::CaptureReviewObject::Action;
  if (!subs_.guiManager) throw std::invalid_argument("Review object replay requires an editor session.");
  auto& gui = *subs_.guiManager;
  if (event.action == Request::MeasureDistance) {
    if (!gui.canStartDistanceMeasurement() || componentAlignmentPicking() || modelLoadPending())
      throw std::runtime_error("Distance measurement requires an idle two-point ruler and a loaded scene.");
    const auto extent = svc_.swapChainManager.extent();
    for (const auto& point : event.endpoints) {
      // The requested points determine rays only. Use the actual picked geometry
      // to populate the saved anchors, source identities and calibrated length.
      const auto pixel = ProjectMeasurementPoint(glm::dmat4(buffers_.cameraData.viewProj),
                                                 glm::dvec2(extent.width, extent.height), point);
      if (!pixel) {
        gui.cancelMeasurement();
        throw std::runtime_error("Distance measurement endpoint is outside the viewport.");
      }
      updateMeasurementAtCursor(pixel->screenPixels.x, pixel->screenPixels.y, true);
    }
    if (!gui.finishMeasurement()) {
      gui.cancelMeasurement();
      throw std::runtime_error("Distance measurement requires two visible geometry hits.");
    }
    return;
  }
  if (event.action == Request::InspectRelink || event.action == Request::ConfirmMatchingRelink) {
    const auto path = util::pathToUtf8(fs::absolute(event.path).lexically_normal());
    if (!gui.requestMatchingRelink(event.sourceKey, path, event.action == Request::ConfirmMatchingRelink))
      throw std::runtime_error("Finish loading and inspect a matching source before relinking " + event.sourceKey);
    return;
  }
  if (event.action == Request::RecoverCheckpoint) {
    // --save-review-project may have already written a separate copy. Match
    // the checkpoint's base against the explicit input, never a recent file.
    if (svc_.config.reviewRecoveryDirectory.empty() || svc_.config.reviewProjectPath.empty() ||
        !gui.requestCheckpointRecovery(event.checkpoint, util::pathToUtf8(
            fs::absolute(util::pathFromUtf8(svc_.config.reviewProjectPath)).lexically_normal())))
      throw std::runtime_error("Recovery requires --review-recovery-dir and an available checkpoint for the clean project.");
    return;
  }
  if (!authoredScene_) authoredScene_ = std::make_shared<AuthoredScene>();
  auto& state = *authoredScene_;
  auto& controls = subs_.guiManager->reviewSceneObjectControls();
  if (event.action == Request::SaveProject) {
    if (svc_.config.saveReviewProjectPath.empty())
      throw std::invalid_argument("Saving a review during replay requires --save-review-project.");
    saveReviewProject(util::pathFromUtf8(svc_.config.saveReviewProjectPath));
    return;
  }
  if (event.action == Request::AddRecording) {
    state.lastRoute = "direct";
    addCaptureReviewRecording(event.path);
    return;
  }
  if (controls.hasDraftEdits()) {
    state.lastRoute = event.viaControls ? "controls" : "direct";
    state.lastOutcome = "rejected";
    state.status = "Apply or reset the object draft before replaying another edit.";
    return;
  }
  ui::ReviewSceneObjectRequest request;
  request.expectedRevision = event.expectedRevision.value_or(state.session.revision());
  const auto selected = controls.selectedNode();
  if (event.expectedId && event.expectedId != selected) {
    state.lastRoute = event.viaControls ? "controls" : "direct";
    state.lastOutcome = "stale";
    state.status = "The selected object changed. Refresh before editing.";
    return;
  }
  if (selected) {
    if (const auto* node = state.node(*selected)) request.node = *node;
  }
  switch (event.action) {
    case Request::CreateNote:
      request.action = Action::Create;
      request.node = Node{.name = event.name, .kind = Kind::Note, .text = event.text};
      break;
    case Request::EditNote:
      request.action = Action::Update;
      request.node.kind = Kind::Note;
      request.node.text = event.text;
      break;
    case Request::Update:
      request.action = Action::Update;
      if (event.localTransform) request.node.localTransform = *event.localTransform;
      if (event.parent) request.node.parent = *event.parent ? event.parent : std::nullopt;
      break;
    case Request::Attach: request.action = Action::AttachToOccurrence; break;
    case Request::Rebind: request.action = Action::RebindToOccurrence; break;
    case Request::Detach: request.action = Action::DetachFromOccurrence; break;
    case Request::Duplicate: request.action = Action::Duplicate; break;
    case Request::Delete: request.action = Action::Delete; break;
    case Request::Undo: request.action = Action::Undo; break;
    case Request::Redo: request.action = Action::Redo; break;
    default: throw std::invalid_argument("Unknown review replay command.");
  }
  if (event.action == Request::Attach || event.action == Request::Rebind) {
    if (const auto binding = state.captureSelected(*this))
      request.occurrence = util::ReviewObjectOccurrence{binding->target, elements(binding->frame), sceneGraph_.identity()};
  }
  if (event.viaControls) {
    controls.setVisible(true);
    controls.submitRequest(std::move(request));
  } else {
    state.directRequest = std::move(request);
  }
}

void RendererFrontend::refreshReviewSceneModels() {
  if (authoredScene_) authoredScene_->visualsDirty = true;
}

void RendererFrontend::drawReviewSceneObjects(const ui::GuiPanelBounds& viewport, const glm::dmat4& projection) {
  auto* gui = subs_.guiManager.get();
  if (!gui) return;
  auto& controls = gui->reviewSceneObjectControls();
  if (!authoredScene_ && !controls.visible()) return;
  if (!authoredScene_) authoredScene_ = std::make_shared<AuthoredScene>();
  auto& state = *authoredScene_;
  if (!state.session.select(controls.selectedNode())) controls.select(state.session.selected());
  state.finishMediaRelink();
  state.refreshAssets();
  state.refreshVideoPanels();
  if (state.graphIdentity != sceneGraph_.identity()) {
    state.graphIdentity = sceneGraph_.identity();
    state.meshes.clear();
    state.visualsDirty = true;
  }
  state.selectedBinding = (controls.visible() || state.directRequest) ? state.captureSelected(*this) : std::nullopt;
  ui::ReviewSceneObjectContext context;
  if (const auto* selected = controls.selectedNode() ? state.node(*controls.selectedNode()) : nullptr) {
    context.nodeId = selected->id;
    if (state.selectedBinding) {
      context.occurrence = util::ReviewObjectOccurrence{state.selectedBinding->target,
          elements(state.selectedBinding->frame), state.graphIdentity};
      context.selectionLabel = state.selectedBinding->label;
    }
    if (const auto attachment = state.attachments.find(selected->id); attachment != state.attachments.end()) {
      context.attachment = attachment->second.state;
      context.attachmentDetail = attachment->second.detail;
    }
    if (selected->asset) {
      if (const auto* asset = state.assetState(*selected->asset)) {
        context.assetDetail = asset->media ? "Verifying" : assetStatusLabel(asset->inspection.status);
        if (asset->inspection.status != SourceStatus::Identical && !asset->inspection.message.empty())
          context.assetDetail += " · " + asset->inspection.message;
      }
      if (const auto key = state.modelKey(*selected)) {
        if (const auto mesh = state.meshes.find(*key); mesh != state.meshes.end() && !mesh->second.diagnostic.empty())
          context.assetDetail = mesh->second.diagnostic;
      }
      if (const auto bim = state.bimErrors.find(selected->id); bim != state.bimErrors.end())
        context.assetDetail = bim->second;
      if (const auto image = state.images.find(*selected->asset);
          image != state.images.end() && !image->second.error.empty())
        context.assetDetail = image->second.error;
      if (state.relink && state.relink->original.id == *selected->asset)
        context.candidate = {state.relink->token, state.relink->status, state.relink->detail};
    }
    if (selected->video) {
      if (const auto panel = state.videos.find(selected->id); panel != state.videos.end()) {
        const auto& player = panel->second;
        context.videoStatus = player.status;
        context.videoDetail = player.detail;
        context.videoPlaying = player.playing;
        context.canPlayVideo = player.canPlay;
        context.canSeekVideo = player.canSeek;
        if (player.presented) context.videoPresentedNs = player.presented->timeNs;
      } else {
        context.videoStatus = context.assetDetail.empty() ? "Preview inactive" : context.assetDetail;
      }
    }
  }
  context.revision = state.session.revision();
  controls.draw(state.document, state.status, state.session.canUndo(), state.session.canRedo(), context);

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
  const auto readSource = [&](std::string id, AssetKind type, const fs::path& path, const Asset* previous) {
    Asset source{.id = std::move(id), .kind = type, .path = path};
    if (type == AssetKind::Image) {
      auto image = readImage(path);
      source.fingerprint = std::move(image.fingerprint);
      source.width = image.width;
      source.height = image.height;
    } else if (type == AssetKind::Gltf) {
      auto prepared = prepareMesh(path);
      if (!prepared.sourceInventory || prepared.model.meshes().empty())
        throw std::runtime_error("Choose a drawable glTF source whose resources can be verified.");
      source.fingerprint = prepared.sourceInventory->primary;
      for (const auto& dependency : prepared.sourceInventory->dependencies)
        source.dependencies.push_back({dependency.relativePath, dependency.fingerprint});
      source.metresPerSourceUnit = previous ? previous->metresPerSourceUnit : std::optional{1.0};
      const auto scene = prepared.gltfModel.defaultScene;
      if (previous && previous->gltfScene &&
          *previous->gltfScene < std::max<size_t>(1, prepared.gltfModel.scenes.size())) source.gltfScene = previous->gltfScene;
      else if (scene >= 0) source.gltfScene = static_cast<std::uint32_t>(scene);
    } else {
      if (lowerExtension(path) == ".ifcx") {
        const auto snapshot = geometry::ifcx::PrepareSource(path);
        const auto root = fs::weakly_canonical(path);
        for (const auto& layer : snapshot.layers) {
          const auto resolved = fs::weakly_canonical(layer.path);
          if (resolved == root) source.fingerprint = layer.fingerprint;
          else source.dependencies.push_back({resolved.lexically_relative(root.parent_path()), layer.fingerprint});
        }
      } else {
        source.fingerprint = util::FingerprintFileContent(path);
      }
      if (previous) {
        source.metresPerSourceUnit = previous->metresPerSourceUnit;
        const auto prepared = BimManager::prepareScene(util::pathToUtf8(path), 1.0f);
        if (prepared.model.elements.empty())
          throw std::runtime_error("Choose a BIM source with drawable geometry.");
      }
    }
    return source;
  };
  auto requests = controls.consumeRequests();
  const auto controlCount = requests.size();
  if (state.directRequest) {
    requests.push_back(std::move(*state.directRequest));
    state.directRequest.reset();
  }
  for (size_t i = 0; i < requests.size(); ++i) {
    auto& request = requests[i];
    state.lastRoute = i < controlCount ? "controls" : "direct";
    try {
      if (!state.session.select(controls.selectedNode()) ||
          (request.expectedRevision && *request.expectedRevision != state.session.revision()) ||
          (request.action != Action::Create && request.action != Action::Undo && request.action != Action::Redo &&
           request.node.id != state.session.selected())) {
        state.status = "The selected object or review document changed. Refresh before editing.";
        state.lastOutcome = "stale";
        continue;
      }
      util::ReviewObjectCommand command{.expectedRevision = request.expectedRevision.value_or(state.session.revision())};
      if (request.action == Action::Undo || request.action == Action::Redo) {
        command.operation = request.action == Action::Undo ? Operation::Undo : Operation::Redo;
        if (state.apply(std::move(command))) {
          controls.select(state.session.selected());
          state.relink.reset();
        }
        continue;
      }

      if (request.action == Action::InspectAssetReplacement) {
        const auto* originalNode = state.node(request.node.id);
        const auto* asset = originalNode ? findAsset(state.document, *originalNode) : nullptr;
        if (!asset) throw std::invalid_argument("Select an authored object with a project asset.");
        auto& pending = state.relink.emplace();
        pending.original = *asset;
        pending.token = ++state.relinkSerial;
        state.status.clear();
        try {
          const auto path = fs::absolute(request.assetPath).lexically_normal();
          if (recordingAsset(asset->kind)) {
            pending.status = CandidateState::Inspecting;
            pending.detail = "Checking the recorded file or committed session contents.";
            pending.media = std::make_unique<ReviewMediaJob>(
                std::packaged_task<PreparedReviewCameraAsset(std::stop_token)>(
                    [path](std::stop_token stop) { return prepareReviewCameraAsset(path, stop); }));
            continue;
          }
          const auto type = inferAssetKind(originalNode->kind, path);
          if (type != asset->kind) throw std::invalid_argument("Choose a replacement of the same asset type.");
          pending.replacement = readSource(asset->id, type, path, asset);
          if (inspectAsset(pending.replacement).status != SourceStatus::Identical)
            throw std::runtime_error("The replacement files changed during inspection.");
          const bool identical = util::ReviewSceneAssetRevision(pending.replacement) == util::ReviewSceneAssetRevision(*asset);
          pending.status = identical ? CandidateState::Matching : CandidateState::Changed;
          pending.detail = identical ? "Matches the saved asset revision." :
              "Replacement content differs. Existing model attachments will keep their saved pose until rebound.";
        } catch (const std::exception& error) {
          pending.status = CandidateState::Unavailable;
          pending.detail = error.what();
        }
        continue;
      }

      if (request.action == Action::ToggleVideoPlayback) {
        const auto* node = state.node(request.node.id);
        const auto panel = state.videos.find(request.node.id);
        if (node && node->video && panel != state.videos.end()) panel->second.toggle(*node->video);
        continue;
      }

      std::optional<util::ReviewObjectOccurrence> current;
      auto& node = request.node;
      if (request.action == Action::Create) {
        command.operation = Operation::Create;
        if (!request.assetPath.empty()) {
          const auto path = fs::absolute(request.assetPath).lexically_normal();
          const auto type = inferAssetKind(node.kind, path);
          const auto existing = std::ranges::find_if(state.document.assets, [&](const Asset& asset) {
            return asset.path == path && asset.kind == type;
          });
          if (existing != state.document.assets.end()) node.asset = existing->id;
          else {
            auto asset = readSource({}, type, path, nullptr);
            if (type == AssetKind::Image) {
              const auto aspect = double(asset.width) / asset.height;
              node.dimensions = {std::max(1.0, aspect), std::max(1.0, 1.0 / aspect)};
            }
            command.asset = std::move(asset);
          }
        }
        if (node.kind != Kind::Model && matrix(node.localTransform) == glm::dmat4(1.0)) {
          const auto& camera = buffers_.cameraData;
          const auto ahead = glm::dvec3(camera.cameraWorldPosition) + 2.5 * glm::dvec3(camera.cameraForward);
          node.localTransform[12] = ahead.x;
          node.localTransform[13] = ahead.y;
          node.localTransform[14] = ahead.z;
        }
      } else {
        const auto* found = state.node(node.id);
        if (!found) throw std::invalid_argument("Select an authored object.");
        if (request.action == Action::RelinkMatchingAsset || request.action == Action::UseAssetRevision) {
          const auto expected = request.action == Action::RelinkMatchingAsset ? CandidateState::Matching : CandidateState::Changed;
          if (!state.relink || state.relink->token != request.candidateToken || state.relink->status != expected ||
              found->asset != state.relink->original.id)
            throw std::invalid_argument("Inspect the replacement before confirming it.");
          const auto replace = std::ranges::find(state.document.assets, *found->asset, &Asset::id);
          if (replace == state.document.assets.end() || *replace != state.relink->original)
            throw std::invalid_argument("The asset changed after inspection. Inspect the replacement again.");
          if (recordingAsset(replace->kind)) {
            state.relink->status = CandidateState::Inspecting;
            state.relink->detail = "Rechecking the inspected recording before relinking.";
            state.relink->confirming = true;
            state.relink->expectedRevision = command.expectedRevision;
            state.relink->expectedNode = node.id;
            state.relink->media = std::make_unique<ReviewMediaJob>(
                std::packaged_task<PreparedReviewCameraAsset(std::stop_token)>(
                    [replacement = state.relink->replacement](std::stop_token stop) {
                      return openReviewCameraAsset(replacement, stop);
                    }));
            continue;
          }
          if (inspectAsset(state.relink->replacement).status != SourceStatus::Identical) {
            state.relink.reset();
            throw std::runtime_error("The replacement files changed after inspection. Inspect them again.");
          }
          command.operation = Operation::ReplaceAsset;
          command.previousAsset = state.relink->original;
          command.asset = state.relink->replacement;
        } else if (request.action == Action::SeekVideoPanel) {
          const auto panel = state.videos.find(node.id);
          if (!found->video || panel == state.videos.end() || !panel->second.canSeek)
            throw std::invalid_argument("Open the recorded media before seeking.");
          command.operation = Operation::Update;
          node = *found;
          node.video->positionNs = request.videoPositionNs;
        } else if (request.action == Action::AttachToOccurrence || request.action == Action::RebindToOccurrence) {
          command.operation = request.action == Action::AttachToOccurrence ? Operation::Attach : Operation::Rebind;
          command.occurrence = std::move(request.occurrence);
          if (const auto live = state.captureSelected(*this))
            current = util::ReviewObjectOccurrence{live->target, elements(live->frame), sceneGraph_.identity()};
        } else if (request.action == Action::DetachFromOccurrence) command.operation = Operation::Detach;
        else if (request.action == Action::Update) command.operation = Operation::Update;
        else if (request.action == Action::Duplicate) command.operation = Operation::Duplicate;
        else if (request.action == Action::Delete) command.operation = Operation::Delete;
        else throw std::invalid_argument("Unknown object operation.");
      }
      command.node = std::move(node);
      const auto target = command.node.id;
      if (!state.apply(std::move(command), current)) continue;
      if (request.action == Action::SeekVideoPanel) {
        auto& panel = state.videos.at(target);
        panel.issuedPosition.reset();
        panel.presented.reset();
      }
      if (request.action == Action::RelinkMatchingAsset || request.action == Action::UseAssetRevision)
        state.relink.reset();
      if (request.action == Action::Update) controls.cancelDraft();
      controls.select(state.session.selected());
    } catch (const std::exception& error) {
      state.lastOutcome = "rejected";
      state.status = error.what();
    }
  }
  controls.setHistoryState(state.session.canUndo(), state.session.canRedo(), state.session.revision());

  state.refreshAssets();
  if (std::exchange(state.visualsDirty, false)) {
    std::vector<AuthoredBimInstance> bim;
    for (const auto& node : state.document.nodes) {
      if (node.kind != Kind::Model) continue;
      const auto* asset = findAsset(state.document, node);
      const auto& pose = state.world.at(node.id);
      const auto key = state.modelKey(node);
      if (!asset || !key) continue;
      if (asset->kind == AssetKind::Bim) {
        bim.push_back({node.id, asset, pose.world, pose.visible});
        continue;
      }
      const auto [binding, inserted] = state.meshes.try_emplace(*key);
      if (!inserted) continue;
      try {
        const auto source = std::ranges::find_if(state.meshes, [&](const auto& entry) {
          return std::get<1>(entry.first) == asset->id && std::get<2>(entry.first) == std::get<2>(*key) &&
                 entry.first != *key && entry.second.diagnostic.empty() &&
                 sceneGraph_.getNode(entry.second.graphNode) &&
                 meshOccurrences(sceneGraph_, entry.second.graphNode) == entry.second.occurrences;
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
        binding->second.occurrences = meshOccurrences(sceneGraph_, root);
      } catch (const std::exception& error) {
        binding->second.diagnostic = error.what();
      }
    }
    bool graphChanged = false;
    const auto projectMetresPerUnit = gltfMeasurementScale().value_or(1.0);
    for (const auto& [key, binding] : state.meshes) {
      const auto id = std::get<0>(key);
      const auto* placed = sceneGraph_.getNode(binding.graphNode);
      if (!placed || !binding.diagnostic.empty()) continue;
      const auto* saved = state.node(id);
      const auto target = state.world.find(id);
      const bool active = saved && state.modelKey(*saved) == key;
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

  try {
    state.refreshAttachments(*this);
  } catch (const std::exception& error) {
    state.status = error.what();
    for (auto& [id, answer] : state.attachments)
      if (answer.state == AttachmentState::Resolved)
        answer = {AttachmentState::Unresolved, {}, "The occurrence placement exceeds the project coordinate range."};
    state.world = placements(state.document);
  }

  state.displayed.clear();
  state.refreshVideoPanels();
  if (state.slots.empty()) state.slots.resize(svc_.config.maxFramesInFlight);
  auto& slots = state.slots.at(frame_.currentFrame);
  std::set<std::string_view> activeImages;
  std::set<std::string, std::less<>> activeVideoSlots;
  const bool drawOverlay = gui->editorOverlaysEnabled() && viewport.size.x > 0 && viewport.size.y > 0;
  if (drawOverlay) {
    for (const auto& node : state.document.nodes) {
      if (node.kind != Kind::Image || !node.asset || !state.world.at(node.id).visible) continue;
      const auto* asset = state.assetState(*node.asset);
      if (asset && asset->inspection.status == SourceStatus::Identical) activeImages.insert(*node.asset);
    }
    for (const auto& [id, video] : state.videos) if (video.frame) activeVideoSlots.insert(videoSlotKey(id));
  }
  std::erase_if(slots, [&](const auto& pair) {
    return !activeImages.contains(pair.first) && !activeVideoSlots.contains(pair.first);
  });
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
    } else if (node.kind == Kind::Video) {
      const auto item = state.videos.find(node.id);
      auto* panel = item == state.videos.end() ? nullptr : &item->second;
      const auto frame = panel ? panel->frame : nullptr;
      if (!frame) {
        const auto quad = projector.panel(pose, node.dimensions[0], node.dimensions[1]);
        if (!quad || !positiveQuadArea(*quad)) continue;
        const auto* asset = node.asset ? state.assetState(*node.asset) : nullptr;
        const char* status = panel ? panel->status.c_str() :
            (asset && asset->media ? "Verifying recording" :
             asset ? assetStatusLabel(asset->inspection.status) : "Video preview inactive");
        draw.AddQuadFilled((*quad)[0], (*quad)[1], (*quad)[2], (*quad)[3], backdrop);
        draw.AddQuad((*quad)[0], (*quad)[1], (*quad)[2], (*quad)[3], tint);
        draw.AddText((*quad)[0], tint, status);
        continue;
      }

      const auto degrees = std::isfinite(frame->rotationDegrees) ? frame->rotationDegrees : 0.0;
      const auto geometry = video::videoDisplayGeometry(frame->width, frame->height, frame->displayAspectRatio,
                                                        degrees);
      const auto scale = std::min(node.dimensions[0] / geometry.boundsWidth(),
                                  node.dimensions[1] / geometry.boundsHeight());
      const auto rotation = glm::rotate(pose, geometry.radians, glm::dvec3(0, 0, 1));
      const auto quad = projector.panel(rotation, geometry.width * scale, geometry.height * scale);
      if (!quad || !positiveQuadArea(*quad)) continue;
      const auto outside = [&](const auto& test) { return std::ranges::all_of(*quad, test); };
      if (outside([&](ImVec2 p) { return p.x < min.x; }) || outside([&](ImVec2 p) { return p.x > max.x; }) ||
          outside([&](ImVec2 p) { return p.y < min.y; }) || outside([&](ImVec2 p) { return p.y > max.y; })) continue;
      try {
        auto& slot = slots[videoSlotKey(node.id)];
        stageVideoPreview(slot, svc_.ctx.deviceWrapper->device(), *svc_.allocationManager.memoryManager(),
                          format, {frame->width, frame->height}, frame->rgba, panel->uploadSerial);
        draw.AddImageQuad(reinterpret_cast<ImTextureID>(slot->descriptor),
                          (*quad)[0], (*quad)[1], (*quad)[2], (*quad)[3]);
        if (selected) draw.AddQuad((*quad)[0], (*quad)[1], (*quad)[2], (*quad)[3], tint);
        panel->pending = ReviewVideoFrame{panel->uploadSerial, panel->frameTime, frame->width, frame->height,
                                          degrees, frame->displayAspectRatio};
        state.displayed[node.id] = "video";
      } catch (const std::exception& error) {
        panel->status = "Video preview unavailable";
        panel->detail = error.what();
      }
    } else {
      const auto* asset = findAsset(state.document, node);
      if (!asset || !activeImages.contains(asset->id)) continue;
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
  for (auto& [id, panel] : authoredScene_->videos)
    if (panel.pending) panel.presented = std::exchange(panel.pending, std::nullopt);
}

void RendererFrontend::appendReviewSceneObjectTelemetry(Json& json) const {
  if (!authoredScene_) return;
  const auto& state = *authoredScene_;
  Json assets = Json::array(), nodes = Json::array();
  const auto jsonAttachment = [](const Attachment& attachment) {
    return Json{{"instance", optionalValue(attachment.instance)}, {"sourceKey", attachment.sourceKey},
        {"revision", {{"sha256", attachment.revision.digest}, {"byteSize", attachment.revision.byteSize}}},
        {"occurrence", attachment.occurrence}, {"fallbackWorld", attachment.fallbackWorld}};
  };
  for (const auto& asset : state.document.assets) {
    Json row{{"id", asset.id}, {"kind", assetKindName(asset.kind)}, {"path", util::pathToUtf8(asset.path)},
        {"sha256", asset.fingerprint.digest}, {"width", asset.width}, {"height", asset.height}};
    if (const auto* observed = state.assetState(asset.id)) {
      row["status"] = assetStatusLabel(observed->inspection.status);
      row["detail"] = observed->inspection.message;
      row["revision"] = observed->revision.digest;
    }
    assets.push_back(std::move(row));
  }
  for (const auto& node : state.document.nodes) {
    const auto& pose = state.world.at(node.id);
    Json row{{"id", node.id}, {"kind", kindName(node.kind)}, {"name", node.name}, {"visible", node.visible},
        {"effectiveVisible", pose.visible}, {"parent", optionalValue(node.parent)}, {"asset", optionalValue(node.asset)},
        {"localTransform", node.localTransform}, {"worldTransform", elements(pose.world)}, {"vertices", node.vertices},
        {"text", node.text}, {"dimensions", node.dimensions}, {"overlayDrawn", state.displayed.contains(node.id)},
        {"runtimeState", "Ready"}, {"capturePolicy", node.kind == Kind::Model ? "sceneGeometry" : "reviewOverlay"},
        {"attachmentStatus", node.attachment ? "Unresolved" : "Free"},
        {"attachment", node.attachment ? jsonAttachment(*node.attachment) : Json(nullptr)}};
    if (const auto attachment = state.attachments.find(node.id); attachment != state.attachments.end()) {
      row["attachmentStatus"] = attachmentLabel(attachment->second.state);
      row["attachmentDetail"] = attachment->second.detail;
    }
    if (node.video) {
      const auto& settings = *node.video;
      row["video"] = {{"robotId", settings.robotId}, {"cameraId", settings.cameraId},
          {"positionNs", settings.positionNs}, {"sessionTime", settings.sessionTime}, {"speed", settings.speed},
          {"status", "Preview inactive"}, {"presentedTimeNs", nullptr}, {"presentedSerial", 0}};
      if (const auto panel = state.videos.find(node.id); panel != state.videos.end()) {
        const auto& player = panel->second;
        auto& result = row["video"];
        result["status"] = player.status;
        result["detail"] = player.detail;
        if (player.presented) {
          result["presentedTimeNs"] = optionalValue(player.presented->timeNs);
          result["presentedSerial"] = player.presented->serial;
          result["frameWidth"] = player.presented->width;
          result["frameHeight"] = player.presented->height;
          result["rotationDegrees"] = player.presented->rotationDegrees;
          result["displayAspectRatio"] = player.presented->displayAspectRatio;
        }
      }
    }
    if (const auto bim = state.bimErrors.find(node.id); bim != state.bimErrors.end()) {
      row["runtimeState"] = "Unavailable";
      row["error"] = bim->second;
    }
    if (node.asset) {
      if (const auto* asset = state.assetState(*node.asset)) {
        row["assetStatus"] = assetStatusLabel(asset->inspection.status);
        if (asset->inspection.status != SourceStatus::Identical) {
          row["runtimeState"] = "Unavailable";
          row["error"] = asset->inspection.message;
        }
      }
      if (const auto key = state.modelKey(node)) {
        if (const auto mesh = state.meshes.find(*key); mesh != state.meshes.end()) {
          if (mesh->second.diagnostic.empty()) row["graphNode"] = mesh->second.graphNode;
          else {
            row["runtimeState"] = "Unavailable";
            row["error"] = mesh->second.diagnostic;
          }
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
      {"selected", optionalValue(selected)}, {"undoAvailable", state.session.canUndo()},
      {"redoAvailable", state.session.canRedo()}, {"status", state.status},
      {"revision", state.session.revision()}, {"dirty", state.session.dirty()},
      {"lastOutcome", state.lastOutcome}, {"lastRoute", state.lastRoute},
      {"selectedAttachmentTarget", state.selectedBinding ? jsonAttachment(state.selectedBinding->target) : Json(nullptr)}};
}

} // namespace container::renderer
