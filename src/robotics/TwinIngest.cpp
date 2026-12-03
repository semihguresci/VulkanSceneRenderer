#include "Container/robotics/TwinIngest.h"

#include "Container/robotics/RoboticsScene.h"
#include "TwinTelemetryLimits.h"
#include "TwinTelemetryValidation.h"

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace container::robotics {
namespace {

using twin_telemetry_limits::maxEvents;
using twin_telemetry_limits::maxIdentityBytes;
using twin_telemetry_limits::maxLabelBytes;
using twin_telemetry_limits::maxTotalOccupancyCells;
using twin_telemetry_limits::maxTotalPlanPoints;
using twin_telemetry_validation::EventGeometrySize;
using twin_telemetry_validation::eventOrder;
using twin_telemetry_validation::trackKey;
using twin_telemetry_validation::validateEvent;
using twin_telemetry_validation::validateRecordingMetadata;

std::vector<TwinEquipmentAsset> equipmentAssets(const RoboticsScene& scene) {
  std::vector<TwinEquipmentAsset> result;
  result.reserve(scene.entities.size());
  for (const auto& entity : scene.entities) result.push_back({entity.id, entity.guid});
  return result;
}

TwinIngestReceipt unresolved(const TwinEquipmentResolution& resolution) {
  using enum TwinEquipmentResolution::Status;
  const auto code = resolution.status == Ambiguous ? TwinIngestCode::AmbiguousAsset :
      resolution.status == Mismatch ? TwinIngestCode::Conflict : TwinIngestCode::UnknownAsset;
  return {code, resolution.diagnostic};
}

auto channelKey(std::string_view source, std::string_view channel) {
  return std::pair{source, channel};
}

} // namespace

std::string_view twinIngestCodeName(TwinIngestCode code) noexcept {
  using enum TwinIngestCode;
  switch (code) {
    case Accepted: return "accepted";
    case AcceptedOutOfOrder: return "accepted-out-of-order";
    case Duplicate: return "duplicate";
    case ClockMismatch: return "clock-mismatch";
    case ReceiptTimeRegression: return "receipt-time-regression";
    case FutureObservation: return "future-observation";
    case StaleObservation: return "stale-observation";
    case InvalidEvent: return "invalid-event";
    case UnknownAsset: return "unknown-asset";
    case AmbiguousAsset: return "ambiguous-asset";
    case Conflict: return "conflict";
    case LimitExceeded: return "limit-exceeded";
    case UnknownChannel: return "unknown-channel";
  }
  return "invalid-code";
}

TwinIngest::TwinIngest(const RoboticsScene& scene, std::vector<util::ContentFingerprint> layers,
                       std::string clockId, uint64_t staleAfterNanoseconds)
    : metadata_{.sourceNamespace = scene.sourceNamespace,
                .sceneSource = makeBimSceneSource(std::move(layers), scene.frame),
                .clockId = std::move(clockId), .staleAfterNanoseconds = staleAfterNanoseconds},
      assets_(equipmentAssets(scene)) {
  validateRecordingMetadata(metadata_);
}

std::optional<TwinIngestReceipt> TwinIngest::checkTime(std::string_view clock, uint64_t received, uint64_t timestamp) {
  using enum TwinIngestCode;
  if (clock != metadata_.clockId)
    return TwinIngestReceipt{ClockMismatch, "Observation clock differs from the ingest session clock"};
  if (receiptWatermark_ && received < *receiptWatermark_)
    return TwinIngestReceipt{ReceiptTimeRegression, "Receipt timestamp precedes the last matching-clock receipt"};
  receiptWatermark_ = received;
  if (timestamp > received)
    return TwinIngestReceipt{FutureObservation, "Observation timestamp is later than its receipt"};
  if (received - timestamp > metadata_.staleAfterNanoseconds)
    return TwinIngestReceipt{StaleObservation, "Observation age exceeds the ingest freshness window"};
  return std::nullopt;
}

TwinIngestReceipt TwinIngest::ingest(TwinIngestMessage message) {
  using enum TwinIngestCode;
  auto& event = message.event;
  if (auto rejected = checkTime(message.clockId, message.receivedTimestampNanoseconds, event.timestampNanoseconds))
    return std::move(*rejected);
  if (std::holds_alternative<TwinEquipmentMeasurement>(event.payload))
    return {InvalidEvent, "Equipment readings require the mapped channel ingest API"};

  EventGeometrySize geometry;
  try {
    geometry = validateEvent(event);
  } catch (const std::invalid_argument& error) {
    return {InvalidEvent, error.what()};
  }

  std::optional<std::string> guid;
  if (std::holds_alternative<TwinAssetState>(event.payload)) {
    TwinEquipmentBinding address;
    if (message.assetReference == TwinAssetReference::IfcGuid) {
      address.ifcGuid = event.entityId;
    } else if (message.assetReference == TwinAssetReference::EntityId) {
      address.entityId = event.entityId;
    } else {
      return {InvalidEvent, "Unknown BIM asset reference kind"};
    }
    auto resolution = assets_.resolve(address);
    if (resolution.status != TwinEquipmentResolution::Status::Resolved) return unresolved(resolution);
    if (!resolution.ifcGuid.empty()) guid = std::move(resolution.ifcGuid);
    if (message.assetReference == TwinAssetReference::IfcGuid) {
      event.entityId = std::move(resolution.entityId);
      try { (void)validateEvent(event); }
      catch (const std::invalid_argument& error) { return {InvalidEvent, error.what()}; }
    }
  } else if (message.assetReference != TwinAssetReference::EntityId) {
    return {InvalidEvent, "IFC GUID addressing applies only to BIM asset-state events"};
  }
  return retain(std::move(event), std::move(guid), geometry.planPoints, geometry.occupancyCells);
}

void TwinIngest::setEquipmentBindings(TwinEquipmentBindings bindings) {
  validateTwinEquipmentBindings(bindings);
  if (bindings.sourceNamespace != metadata_.sourceNamespace)
    throw std::invalid_argument("BIM equipment bindings namespace differs from the ingest BIM namespace");
  std::vector<EquipmentBinding> sorted;
  sorted.reserve(bindings.bindings.size());
  for (auto& binding : bindings.bindings) {
    auto resolution = assets_.resolve(binding);
    sorted.push_back({std::move(binding), std::move(resolution)});
  }
  std::ranges::sort(sorted, {}, [](const auto& row) {
    return channelKey(row.binding.source, row.binding.channel);
  });
  equipment_ = std::move(sorted);
}

TwinIngestReceipt TwinIngest::ingestEquipment(TwinEquipmentObservation observation) {
  using enum TwinIngestCode;
  if (auto rejected = checkTime(observation.clockId, observation.receivedTimestampNanoseconds,
                               observation.timestampNanoseconds)) return std::move(*rejected);
  const auto validIdentifier = [](std::string_view text, size_t limit) {
    return text.size() <= limit && text.find_first_not_of(' ') != std::string_view::npos &&
        std::ranges::none_of(text, [](unsigned char ch) { return ch < 32 || ch == 127; });
  };
  if (!validIdentifier(observation.source, maxLabelBytes) || !validIdentifier(observation.channel, maxIdentityBytes))
    return {InvalidEvent, "Equipment reading requires bounded source and channel identifiers"};
  const auto key = channelKey(observation.source, observation.channel);
  const auto keyOf = [](const EquipmentBinding& row) { return channelKey(row.binding.source, row.binding.channel); };
  const auto found = std::ranges::lower_bound(equipment_, key, {}, keyOf);
  if (found == equipment_.end() || keyOf(*found) != key)
    return {UnknownChannel, "No BIM equipment binding for source '" + observation.source +
                                "' and channel '" + observation.channel + "'"};
  const auto& [binding, asset] = *found;
  if (asset.status != TwinEquipmentResolution::Status::Resolved) return unresolved(asset);
  TwinEvent event{.timestampNanoseconds = observation.timestampNanoseconds, .entityId = asset.entityId,
      .source = std::move(observation.source),
      .payload = TwinEquipmentMeasurement{.channel = std::move(observation.channel), .name = binding.name,
          .unit = binding.unit, .type = binding.type, .quality = observation.quality,
          .value = std::move(observation.value)},
      .receivedTimestampNanoseconds = observation.receivedTimestampNanoseconds};
  try { (void)validateEvent(event); }
  catch (const std::invalid_argument& error) { return {InvalidEvent, error.what()}; }
  std::optional<std::string> guid;
  if (!asset.ifcGuid.empty()) guid = asset.ifcGuid;
  return retain(std::move(event), std::move(guid), 0, 0);
}

TwinIngestReceipt TwinIngest::retain(TwinEvent event, std::optional<std::string> guid,
                                   size_t planPoints, size_t occupancyCells) {
  using enum TwinIngestCode;
  const auto timestamp = event.timestampNanoseconds;
  const auto key = trackKey(event);
  auto track = tracks_.find(key);
  if (track != tracks_.end()) {
    const auto sameTime = track->second.find(timestamp);
    if (sameTime != track->second.end()) {
      // Receipt time describes the first accepted transmission. A later
      // delivery of the same observation is still an idempotent retry.
      if (sameTime->second.source == event.source && sameTime->second.payload == event.payload)
        return {Duplicate, "Identical observation already recorded", event.entityId, std::move(guid)};
      return {Conflict, "A different observation already exists for this track and timestamp",
              event.entityId, std::move(guid)};
    }
  }
  if (eventCount_ == maxEvents || planPoints > maxTotalPlanPoints - planPoints_)
    return {LimitExceeded, "The ingest session has reached its observation or planned-point limit",
            event.entityId, std::move(guid)};
  if (occupancyCells > maxTotalOccupancyCells - occupancyCells_)
    return {LimitExceeded, "The ingest session has reached its occupancy-cell limit",
            event.entityId, std::move(guid)};
  const bool older = track != tracks_.end() && timestamp < track->second.rbegin()->first;
  TwinIngestReceipt receipt{older ? AcceptedOutOfOrder : Accepted,
      older ? "Accepted into history while retaining the newer track observation" : "Observation accepted",
      event.entityId, std::move(guid)};
  if (track == tracks_.end()) {
    TrackKey ownedKey(key);
    TrackEvents events;
    events.emplace(timestamp, std::move(event));
    tracks_.emplace(std::move(ownedKey), std::move(events));
  } else {
    track->second.emplace(timestamp, std::move(event));
  }
  ++eventCount_;
  planPoints_ += planPoints;
  occupancyCells_ += occupancyCells;
  return receipt;
}

TwinRecording TwinIngest::recording() const {
  auto result = metadata_;
  result.events.reserve(eventCount_);
  for (const auto& [key, track] : tracks_)
    for (const auto& [time, event] : track)
      result.events.push_back(event);
  std::ranges::sort(result.events, [](const auto& a, const auto& b) {
    return eventOrder(a) < eventOrder(b);
  });
  return result;
}

TwinReplaySample TwinIngest::latest(uint64_t nowNanoseconds) const {
  TwinReplaySample sample{.timestampNanoseconds = nowNanoseconds};
  sample.tracks.reserve(tracks_.size());
  for (const auto& [key, track] : tracks_) {
    const auto next = track.upper_bound(nowNanoseconds);
    if (next == track.begin())
      continue;
    const auto& [time, event] = *std::prev(next);
    sample.tracks.push_back({.event = event, .stale = nowNanoseconds - time > metadata_.staleAfterNanoseconds});
  }
  return sample;
}

} // namespace container::robotics
