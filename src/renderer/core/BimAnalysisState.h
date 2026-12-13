#pragma once

#include "Container/renderer/bim/BimGeometryAnalysis.h"
#include "Container/renderer/bim/BimManager.h"

#include <nlohmann/json.hpp>

namespace container::renderer {

inline std::optional<BimAnalysisRevision> bimAnalysisRevision(const BimManager* model) {
  if (!model || !model->hasScene()) return std::nullopt;
  return BimAnalysisRevision{model->geometryAssetId().value(), model->geometryRevision(),
                             model->metadataRevision(), model->transformRevision()};
}

template<class Check>
void appendBimAnalysisState(nlohmann::json& state, const BimGeometryAnalysis<Check>& study) {
  using Status = typename BimGeometryAnalysis<Check>::Status;
  const auto status = [&] {
    switch (study.status()) {
    case Status::Running: return "running";
    case Status::Complete: return "complete";
    case Status::Cancelled: return "cancelled";
    case Status::Failed: return "failed";
    default: return "idle";
    }
  };
  const auto revision = [](const BimAnalysisRevision& value) {
    return nlohmann::json{{"asset", value.asset}, {"geometry", value.geometry},
                          {"metadata", value.metadata}, {"transform", value.transform}};
  };
  state["status"] = status();
  state["message"] = study.message();
  state["stopping"] = study.stopping();
  state["requestId"] = study.lastRequestId();
  state["admittedRequestId"] = study.admitted() ? study.admitted()->requestId : 0;
  if (study.source()) state["sourceRevision"] = revision(*study.source());
  if (study.admitted()) state["admittedSourceRevision"] = revision(study.admitted()->witness);
}

} // namespace container::renderer
