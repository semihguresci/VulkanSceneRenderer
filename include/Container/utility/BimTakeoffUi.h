#pragma once

#include "Container/utility/BimTakeoff.h"

#include <cstdint>
#include <memory>

namespace container::ui {

struct BimTakeoffChoice {
  std::string set;
  std::string name;
  util::BimQuantityKind kind{};
  auto operator<=>(const BimTakeoffChoice&) const = default;
};

struct BimTakeoffUiState {
  uint64_t generation{};
  bool available{}, federated{}, busy{}, stale{}, dirty{};
  std::string diagnostic;
  std::string unavailable;
  std::optional<util::BimTakeoffOccurrence> picked;
  std::shared_ptr<const std::vector<BimTakeoffChoice>> choices;
  std::shared_ptr<const util::BimTakeoffRecord> saved;
  std::shared_ptr<const util::BimTakeoffResult> result;
};

struct BimTakeoffCommand {
  enum class Action { Scan, Compute, Cancel, Clear, Locate, ExportCsv, ExportJson };
  Action action{};
  uint64_t generation{};
  util::BimTakeoffDefinition definition;
  util::BimTakeoffOccurrence target;
  std::filesystem::path destination;
};

} // namespace container::ui
