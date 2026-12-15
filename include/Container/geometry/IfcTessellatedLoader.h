#pragma once

#include "Container/geometry/DotBimLoader.h"
#include "Container/utility/BimTakeoff.h"

#include <filesystem>
#include <optional>
#include <stop_token>
#include <string_view>

namespace container::geometry::ifc {

// Reuses the BIM mesh/interior instance representation while parsing IFC STEP
// files with triangulated/polygonal face sets, planar faceted BReps, and
// polyline-profile extrusions. Model::importReport records omitted shapes.
using Model = container::geometry::dotbim::Model;

// Display may retain readable shell faces and lightly warped polygonal
// surfaces. Recovered geometry stays incomplete and cannot be a solid
// operand. With a drawable body, omit alternate 2D drafting linework.
enum class SurfaceRecovery { Strict, Display };

struct RevisionSourceEvidence {
  struct Product {
    uint32_t stepId{};
    std::string objectType;
    std::string storey;
    std::string material;
    std::vector<dotbim::ElementProperty> properties;
    bool implicitPlacement{};
    bool expectsGeometry{};
  };
  // Entries correspond to Model::semanticProducts and Model::elements.
  std::vector<Product> products;
  std::vector<glm::mat4> productFromDrawable;
  glm::dmat4 commonFromProjectMeters{1.0};
  std::string coordinateReference;
  std::string coordinateDiagnostic;
  // Plain normalized identifiers for a usable level map conversion. An empty
  // vertical reference means the file supplied no usable datum evidence.
  std::string horizontalReference;
  std::string verticalReference;
  std::optional<double> mapMetresPerUnit;
};

[[nodiscard]] Model LoadFromFile(const std::filesystem::path& path,
                                 float importScale = 1.0f,
                                 std::stop_token stop = {},
                                 util::ContentFingerprint* sourceFingerprint = nullptr,
                                 SurfaceRecovery recovery = SurfaceRecovery::Strict);
[[nodiscard]] Model LoadFromStep(std::string_view stepText,
                                 float importScale = 1.0f,
                                 std::stop_token stop = {},
                                 SurfaceRecovery recovery = SurfaceRecovery::Strict);

// Retains authored product evidence even when no drawable row exists.
[[nodiscard]] Model LoadRevisionFromStep(std::string_view stepText,
                                         RevisionSourceEvidence& evidence,
                                         std::stop_token stop = {},
                                         SurfaceRecovery recovery = SurfaceRecovery::Strict);

// Reads authored scalar quantities once per STEP product, including products
// without a mesh. Source identity and revision belong to the caller.
[[nodiscard]] std::vector<util::IfcQuantityProduct> LoadQuantityProductsFromStep(
    std::string_view stepText, std::stop_token stop = {});

}  // namespace container::geometry::ifc
