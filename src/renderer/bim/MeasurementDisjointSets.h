#pragma once

#include <cstddef>
#include <cstdint>
#include <numeric>
#include <utility>
#include <vector>

namespace container::renderer::detail {

class MeasurementDisjointSets {
public:
  explicit MeasurementDisjointSets(size_t count) : parent_(count), rank_(count) {
    std::iota(parent_.begin(), parent_.end(), size_t{0});
  }

  size_t find(size_t node) {
    while (parent_[node] != node) {
      parent_[node] = parent_[parent_[node]];
      node = parent_[node];
    }
    return node;
  }

  void join(size_t a, size_t b) {
    a = find(a);
    b = find(b);
    if (a == b) return;
    if (rank_[a] < rank_[b]) std::swap(a, b);
    parent_[b] = a;
    if (rank_[a] == rank_[b]) ++rank_[a];
  }

private:
  std::vector<size_t> parent_;
  std::vector<uint8_t> rank_;
};

} // namespace container::renderer::detail
