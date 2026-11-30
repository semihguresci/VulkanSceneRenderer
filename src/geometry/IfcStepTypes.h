#pragma once

#include <cstdint>
#include <stop_token>
#include <string_view>
#include <unordered_map>
#include <string>
#include <vector>

namespace container::geometry::ifc::detail {
struct StepValue {
  enum class Kind { Omitted, Number, String, Enum, Ref, Text, List };
  Kind kind{Kind::Omitted};
  double number{0};
  uint32_t ref{0};
  std::string text{};
  std::vector<StepValue> list{};
};
struct Entity {
  uint32_t id{0};
  std::string type{};
  StepValue args{};
};
struct SemanticStep {
  std::string schema;
  std::unordered_map<uint32_t, Entity> entities;
};
using RetainSemanticStepEntity = bool (*)(std::string_view schema, std::string_view entity);

// Parse the complete STEP envelope and retain arguments only for the selected entities.
// The consumer supplies its own source byte limit before calling this entry point.
[[nodiscard]] SemanticStep ReadSemanticStep(std::string_view text,
                                            RetainSemanticStepEntity retain,
                                            std::stop_token stop = {});

} // namespace container::geometry::ifc::detail
