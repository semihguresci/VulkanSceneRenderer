#pragma once

#include "Container/robotics/TwinEquipment.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace container::ui {

struct BimEquipmentBindingRow {
  robotics::TwinEquipmentBinding binding;
  robotics::TwinEquipmentResolution resolution;
};

struct BimEquipmentReadingRow {
  std::string source, channel, name, unit;
  robotics::TwinMeasurementType type{};
  std::optional<robotics::TwinEvent> event;
  bool stale{};
};

struct BimEquipmentState {
  std::filesystem::path bindingsPath, recordingPath;
  std::string status, recordingStatus, sourceNamespace, clockId, selectedLabel;
  std::optional<robotics::TwinEquipmentAsset> selectedAsset;
  std::shared_ptr<const std::vector<BimEquipmentBindingRow>> bindings;
  std::shared_ptr<const std::vector<BimEquipmentReadingRow>> readings;
  std::optional<uint64_t> sampleTimestampNanoseconds;
  bool busy{}, dirty{}, following{};
};

struct BimEquipmentRequest {
  enum class Command { OpenBindings, SaveBindings, Upsert, Remove, OpenRecording };
  Command command{};
  std::filesystem::path path;
  robotics::TwinEquipmentBinding binding;
  std::string originalSource, originalChannel;
  bool bindSelected{}, discardChanges{}, follow{};
};

struct BimEquipmentPanelState;

} // namespace container::ui
