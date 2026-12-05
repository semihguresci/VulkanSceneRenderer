#pragma once

#include <cstdint>
#include <limits>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace container::geometry::dotbim {
struct SemanticProduct;
struct SemanticRelationship;
} // namespace container::geometry::dotbim

namespace container::renderer {

struct BimHierarchyOccurrence {
  uint32_t objectIndex;
  std::string_view sourceId;
  std::string_view name;
  std::string_view type;
  std::string_view storeyId;
  std::string_view storeyName;
};

class BimSpatialHierarchy {
public:
  static constexpr uint32_t kInvalid = std::numeric_limits<uint32_t>::max();

  struct Node {
    std::string label;
    std::string type;
    std::string sourceId;
    uint32_t objectIndex{kInvalid};
    uint32_t parent{kInvalid};
    std::vector<uint32_t> children;
    bool sourceGroup{false};
  };

  void
  build(std::span<const geometry::dotbim::SemanticProduct> products,
        std::span<const geometry::dotbim::SemanticRelationship> relationships,
        std::span<const BimHierarchyOccurrence> occurrences,
        std::stop_token stop = {});

  [[nodiscard]] std::span<const Node> nodes() const { return nodes_; }
  [[nodiscard]] std::span<const uint32_t> roots() const { return roots_; }
  [[nodiscard]] uint32_t nodeForObject(uint32_t objectIndex) const;

private:
  std::vector<Node> nodes_;
  std::vector<uint32_t> roots_;
  std::unordered_map<uint32_t, uint32_t> objectNodes_;
};

class BimSpatialHierarchyRows {
public:
  struct Row {
    uint32_t nodeIndex;
    uint32_t depth;
    bool hasChildren;
    bool expanded;
  };

  // Rebuild only on publication, query or expansion changes.
  void refresh(const BimSpatialHierarchy *hierarchy, uint64_t revision,
               std::string_view query);
  void setExpanded(uint32_t nodeIndex, bool expanded);
  void reveal(uint32_t nodeIndex);
  [[nodiscard]] std::span<const Row> rows() const { return rows_; }

private:
  const BimSpatialHierarchy *hierarchy_{};
  uint64_t revision_{};
  std::string query_;
  std::vector<uint8_t> expanded_;
  std::vector<Row> rows_;
  bool dirty_{true};
};

} // namespace container::renderer
