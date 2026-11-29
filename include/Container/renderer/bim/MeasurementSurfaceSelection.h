#pragma once

#include <algorithm>
#include <compare>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace container::renderer {

enum class MeasurementSurfaceOperation { Replace, Add, Remove };

class MeasurementSurfaceSelection {
public:
  struct Occurrence {
    bool bim{};
    uint32_t index{};
    auto operator<=>(const Occurrence&) const = default;
  };
  using FaceIds = std::vector<uint32_t>;
  using Picks = std::map<Occurrence, FaceIds>;
  // Undo snapshots share unchanged sets, including large selected shells.
  using Selection = std::map<Occurrence, std::shared_ptr<const FaceIds>>;

  [[nodiscard]] const Selection& selected() const { return selected_; }
  [[nodiscard]] bool canUndo() const { return !history_.empty(); }

  // Pick results are sorted, unique source face IDs within this occurrence.
  bool apply(Occurrence occurrence, FaceIds picked, MeasurementSurfaceOperation operation) {
    if (picked.empty()) return false;
    Picks batch;
    batch.emplace(occurrence, std::move(picked));
    return apply(std::move(batch), operation);
  }

  // A region can hit several occurrences. Publish one undo snapshot per region.
  bool apply(Picks picked, MeasurementSurfaceOperation operation) {
    auto next = operation == MeasurementSurfaceOperation::Replace ? Selection{} : selected_;
    for (auto& [occurrence, faces] : picked) {
      if (faces.empty()) continue;
      const auto existing = selected_.find(occurrence);
      if (operation != MeasurementSurfaceOperation::Replace) {
        if (existing != selected_.end()) {
          const auto& previous = *existing->second;
          FaceIds edited;
          if (operation == MeasurementSurfaceOperation::Add)
            std::set_union(previous.begin(), previous.end(), faces.begin(), faces.end(), std::back_inserter(edited));
          else
            std::set_difference(previous.begin(), previous.end(), faces.begin(), faces.end(), std::back_inserter(edited));
          faces = std::move(edited);
        } else if (operation == MeasurementSurfaceOperation::Remove) {
          continue;
        }
      }
      if (faces.empty()) {
        next.erase(occurrence);
      } else if (existing != selected_.end() && faces == *existing->second) {
        next.insert_or_assign(occurrence, existing->second);
      } else {
        next.insert_or_assign(occurrence, std::make_shared<const FaceIds>(std::move(faces)));
      }
    }
    return commit(std::move(next));
  }

  bool commit(Selection next) {
    if (selected_ == next) return false;
    history_.push_back(std::move(selected_));
    selected_ = std::move(next);
    return true;
  }

  bool undo() {
    if (!canUndo()) return false;
    selected_ = std::move(history_.back());
    history_.pop_back();
    return true;
  }

private:
  Selection selected_;
  std::vector<Selection> history_;
};

} // namespace container::renderer
