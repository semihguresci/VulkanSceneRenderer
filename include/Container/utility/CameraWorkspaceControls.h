#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace container::ui {

inline constexpr char kCameraWorkspaceWindow[] = "Camera player";

enum class CameraWorkspaceSource { Live, File, Archive };
enum class CameraWorkspaceAction {
  AddLive, OpenFile, OpenSession, AddArchive, Remove, HoldLive, ReturnToLive, Reconnect,
  TogglePlay, Previous, Next, Seek, Speed, FollowSession, GroupToggle, GroupSeek, GroupSpeed,
  PlaceInScene, RelinkMedia
};

struct CameraWorkspaceRequest {
  CameraWorkspaceAction action{};
  std::uint64_t tile{};
  std::size_t index{};
  std::filesystem::path path;
  std::int64_t timeNs{};
  double speed{1.0};
  bool enabled{};
};

struct CameraWorkspaceSourceOption {
  std::size_t index{};
  std::string label;
  bool added{};
};

struct CameraWorkspaceTileView {
  std::uint64_t id{};
  CameraWorkspaceSource source{};
  std::string robotId, cameraId, status, detail, streamDetails;
  std::uint64_t textureId{};
  std::uint32_t width{}, height{};
  // Counterclockwise display rotation of the borrowed, unrotated texture.
  double rotationDegrees{};
  std::optional<std::int64_t> frameTimeNs, requestedTimeNs, sessionTimeNs;
  std::optional<double> ageMs, skewMs;
  double speed{1.0};
  bool playing{}, canTogglePlayback{}, canSeek{}, followsSession{}, sessionEligible{}, sessionUnavailable{};
  bool liveHeld{};
  bool canPlace{}, canRelink{}, hasLiveProfile{true};
  double displayAspectRatio{};
};

struct CameraWorkspaceView {
  std::vector<CameraWorkspaceTileView> tiles;
  std::vector<CameraWorkspaceSourceOption> liveOptions, archiveOptions;
  bool sessionLoading{}, sessionAvailable{}, groupPlaying{};
  std::int64_t groupTimeNs{}, groupStartNs{}, groupEndNs{};
  double groupSpeed{1.0};
  std::string message;
};

// Draws an immutable owner snapshot. The owner processes intents after drawing
// and owns every decoder and texture behind the displayed tiles.
class CameraWorkspaceControls {
public:
  void draw(const CameraWorkspaceView& view, bool& open, bool requestFocus);
  void restoreLayout(int columns, std::optional<std::uint64_t> pinned);
  void setPinnedTile(std::optional<std::uint64_t> tile) noexcept { pinned_ = tile; }
  [[nodiscard]] std::vector<CameraWorkspaceRequest> consumeRequests();
  [[nodiscard]] std::optional<std::uint64_t> pinnedTile() const noexcept { return pinned_; }
  [[nodiscard]] int columns() const noexcept { return columns_; }
  [[nodiscard]] const std::vector<std::uint64_t>& drawnTiles() const noexcept { return drawnTiles_; }

private:
  void drawSources(const CameraWorkspaceView& view);
  void drawGroup(const CameraWorkspaceView& view);
  void drawTile(const CameraWorkspaceTileView& tile);
  void drawRelink();
  void openPath(const std::filesystem::path& path, CameraWorkspaceAction action);

  std::vector<CameraWorkspaceRequest> requests_;
  std::vector<std::uint64_t> drawnTiles_;
  std::map<std::uint64_t, std::string> tileSeekDrafts_;
  std::optional<std::size_t> liveSource_, archiveSource_;
  std::optional<std::uint64_t> pinned_;
  std::optional<std::string> groupSeekDraft_;
  std::string recordingPath_, sessionPath_, pathError_;
  double groupScrubPercent_{};
  int columns_{2};
  bool groupScrubbing_{};
  std::optional<std::uint64_t> relinkTile_;
  std::string relinkPath_;
  bool openRelink_{}, relinkSession_{};
};

} // namespace container::ui
