#pragma once

#include "Container/renderer/lighting/LightEditTypes.h"

#include <cstdint>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace container::ui {

struct LightReceiverCollectionRow {
  container::renderer::LightReceiverCollectionId id{};
  std::string name;
  std::vector<std::string> memberLabels;
};

struct LightReceiverEditorContext {
  uint64_t graphIdentity{}, hierarchyRevision{}, bimIdentity{}, collectionRevision{};
  std::optional<container::renderer::LightReceiverMember> selectedReceiver;
  uint64_t nodeIncarnation{};
  std::string selectedReceiverLabel;
  bool bimModelAvailable{};
};

enum class LightReceiverEditKind { Create, Rename, AddSelection, AddBimModel, AddFilteredBim, RemoveMember };

struct LightReceiverEditRequest {
  LightReceiverEditKind kind{};
  container::renderer::LightReceiverCollectionId collection{};
  size_t memberIndex{};
  std::string name;
  LightReceiverEditorContext context;
};

// Weak UI state only. Renderer-owned lifetimes and history stay in the
// coordinator; drawing never changes light buffers, clocks or source records.
class LightEditControls {
public:
  static constexpr size_t maxPendingRequests=32;
  static constexpr size_t maxDisplayBytes=512;
  void setSnapshot(container::renderer::LightEditSnapshot snapshot);
  [[nodiscard]] const container::renderer::LightEditSnapshot& snapshot() const noexcept {return snapshot_;}
  void queue(container::renderer::LightEditRequest request);
  [[nodiscard]] std::vector<container::renderer::LightEditRequest> consume();
  void queueAdd(container::renderer::EditableLightType);
  [[nodiscard]] std::optional<container::renderer::EditableLightType> consumeAdd() noexcept;
  void finishGesture(bool cancel=false);
  [[nodiscard]] bool gestureActive() const noexcept {return active_.has_value();}
  [[nodiscard]] bool hasPending() const noexcept {return !requests_.empty() || add_.has_value() || receiverEdit_.has_value();}
  void processInput();
  void drawAddButtons();
  void draw();
  void drawReceiverCollections();
  void setReceiverContext(LightReceiverEditorContext context);
  [[nodiscard]] const LightReceiverEditorContext& receiverContext() const noexcept { return receiverContext_; }
  void setReceiverRows(std::vector<LightReceiverCollectionRow> rows);
  [[nodiscard]] std::optional<LightReceiverEditRequest> consumeReceiverEdit();

private:
  struct Gesture {
    container::renderer::LightEditTarget target;
    uint64_t id{};
    uint32_t item{},field{};
    bool started{};
  };
  void track(uint32_t item, container::renderer::LightEditField field,
             bool changed, bool activated, bool active);
  void drawReceiverAssignment();
  container::renderer::LightEditSnapshot snapshot_{};
  container::renderer::LightEditValues draft_{};
  std::optional<Gesture> active_{};
  uint64_t nextGesture_{};
  std::vector<container::renderer::LightEditRequest> requests_{};
  std::optional<container::renderer::EditableLightType> add_{};
  std::string error_{};
  int cancelledFrame_{-1};
  LightReceiverEditorContext receiverContext_{};
  std::vector<LightReceiverCollectionRow> receiverRows_;
  std::optional<LightReceiverEditRequest> receiverEdit_;
  container::renderer::LightReceiverCollectionId activeCollection_{};
  std::string collectionName_;
};

} // namespace container::ui
