#include "Container/utility/BcfViewpoint.h"
#include "BcfArchiveInternal.h"

#include "Container/renderer/bim/BimCoordinationOverlay.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/ContentFingerprint.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <format>
#include <iomanip>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <glm/geometric.hpp>
#include <glm/trigonometric.hpp>
#include <miniz/miniz.h>

namespace container::ui::bcf {

struct BcfArchiveSource {
  std::vector<std::pair<std::string, std::string>> rootFiles;
};

struct BcfArchiveTopicSource {
  struct Viewpoint {
    std::string xml;
    std::string canonicalXml;
    std::string sidecar;
    std::string canonicalSidecar;
  };

  std::shared_ptr<const BcfArchiveSource> archive;
  std::string folder;
  std::string markupXml;
  std::string markupSidecar;
  std::string canonicalMarkupXml;
  std::vector<Viewpoint> viewpoints;
};

namespace {

constexpr uint32_t kInvalidIndex = std::numeric_limits<uint32_t>::max();
constexpr std::string_view kViewpointSidecarSuffix = ".container.xml";
constexpr std::string_view kTopicSidecarName = "markup.bcf.container.xml";
constexpr uint64_t kMergeArchiveBytes = 256ull * 1024 * 1024;
constexpr uint64_t kMergeZipBytes = kMergeArchiveBytes + 64ull * 1024 * 1024;
constexpr size_t kMergeArchiveEntries = 16384;
constexpr size_t kMergePathBytes = 1024;
constexpr std::string_view kVersionXml =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<Version VersionId=\"3.0\"/>\n";

struct ViewpointFiles {
  std::string visualization;
  std::string sidecar;
};

ViewpointFiles exportViewpointFiles(const ViewpointSnapshotState& snapshot,
                                    const BcfViewpointMarkup& markup,
                                    std::string_view standardGuid = {});
std::optional<BcfVisualizationInfo> importViewpointFiles(
    std::string_view visualization, std::string_view sidecar,
    std::string_view topicGuid = {});

std::string escapeXml(std::string_view value) {
  std::string escaped;
  escaped.reserve(value.size());
  for (char c : value) {
    switch (c) {
    case '&':
      escaped += "&amp;";
      break;
    case '<':
      escaped += "&lt;";
      break;
    case '>':
      escaped += "&gt;";
      break;
    case '"':
      escaped += "&quot;";
      break;
    case '\'':
      escaped += "&apos;";
      break;
    default:
      escaped.push_back(c);
      break;
    }
  }
  return escaped;
}

std::string unescapeXml(std::string value) {
  auto replaceAll = [](std::string& text, std::string_view from,
                       std::string_view to) {
    size_t offset = 0;
    while ((offset = text.find(from, offset)) != std::string::npos) {
      text.replace(offset, from.size(), to);
      offset += to.size();
    }
  };
  replaceAll(value, "&quot;", "\"");
  replaceAll(value, "&apos;", "'");
  replaceAll(value, "&gt;", ">");
  replaceAll(value, "&lt;", "<");
  replaceAll(value, "&amp;", "&");
  return value;
}

template <std::floating_point Scalar>
std::string scalar(Scalar value) {
  std::ostringstream stream;
  stream.imbue(std::locale::classic());
  stream << std::setprecision(std::numeric_limits<Scalar>::max_digits10) << value;
  return stream.str();
}

std::string scalar(uint32_t value) {
  return value == kInvalidIndex ? "" : std::to_string(value);
}

std::string scalar(bool value) { return value ? "true" : "false"; }

uint64_t appendFnv1a(uint64_t hash, std::string_view value) {
  constexpr uint64_t kFnvPrime = 1099511628211ull;
  for (const char c : value) {
    hash ^= static_cast<unsigned char>(c);
    hash *= kFnvPrime;
  }
  return hash;
}

std::string hex64(uint64_t value) {
  std::ostringstream stream;
  stream << std::hex << std::setfill('0') << std::setw(16) << value;
  return stream.str();
}

std::string pinGuid(const BcfPin& pin, std::string_view topicGuid) {
  if (!pin.guid.empty()) {
    return pin.guid;
  }
  return StablePinGuid(pin.ifcGuid, pin.sourceId, topicGuid);
}

glm::vec3 cameraDirection(const TransformControls& camera) {
  const float yaw = glm::radians(camera.rotationDegrees.y);
  const float pitch = glm::radians(camera.rotationDegrees.x);
  glm::vec3 forward{};
  forward.x = std::cos(yaw) * std::cos(pitch);
  forward.y = std::sin(pitch);
  forward.z = -std::sin(yaw) * std::cos(pitch);
  const float length = glm::length(forward);
  return length > 0.0f ? forward / length : glm::vec3{0.0f, 0.0f, -1.0f};
}

glm::vec3 cameraUp(const glm::vec3& forward) {
  const glm::vec3 worldUp{0.0f, 1.0f, 0.0f};
  glm::vec3 right = glm::cross(forward, worldUp);
  if (glm::length(right) <= 1.0e-6f) {
    right = {1.0f, 0.0f, 0.0f};
  } else {
    right = glm::normalize(right);
  }
  return glm::normalize(glm::cross(right, forward));
}

// IFC and BCF use Z-up local model coordinates. The renderer uses Y-up.
glm::dvec3 toBcfAxes(const glm::dvec3& vector) {
  return {vector.x, -vector.z, vector.y};
}

glm::dvec3 fromBcfAxes(const glm::dvec3& vector) {
  return {vector.x, vector.z, -vector.y};
}

template <glm::length_t Length, std::floating_point Scalar>
bool finiteVector(const glm::vec<Length, Scalar>& value) {
  for (glm::length_t index = 0; index < Length; ++index) {
    if (!std::isfinite(value[index])) return false;
  }
  return true;
}

std::optional<ViewpointCameraBasis> normalizedCameraBasis(const glm::dvec3& direction, const glm::dvec3& up) {
  const double directionLength = std::hypot(direction.x, direction.y, direction.z);
  const double upLength = std::hypot(up.x, up.y, up.z);
  if (!std::isfinite(directionLength) || directionLength <= 0.0 ||
      !std::isfinite(upLength) || upLength <= 0.0)
    return std::nullopt;
  const glm::dvec3 forward = direction / directionLength;
  const glm::dvec3 right = glm::cross(forward, up / upLength);
  const double rightLength = glm::length(right);
  if (rightLength <= 1.0e-6) return std::nullopt;
  return ViewpointCameraBasis{glm::vec3(forward), glm::vec3(glm::cross(right / rightLength, forward))};
}

bool nonDefaultVector(const glm::vec3& value) {
  return value.x != 0.0f || value.y != 0.0f || value.z != 0.0f;
}

std::string lowerAscii(std::string_view value) {
  std::string lowered(value);
  std::ranges::transform(lowered, lowered.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return lowered;
}

std::string_view disciplinePresetName(
    container::renderer::BimDisciplinePreset preset) {
  switch (preset) {
  case container::renderer::BimDisciplinePreset::None:
    return "None";
  case container::renderer::BimDisciplinePreset::Architecture:
    return "Architecture";
  case container::renderer::BimDisciplinePreset::MepXray:
    return "MepXray";
  }
  return "None";
}

container::renderer::BimDisciplinePreset disciplinePresetFromString(
    std::string_view value,
    container::renderer::BimDisciplinePreset fallback) {
  const std::string lowered = lowerAscii(value);
  if (lowered == "none" || lowered == "0") {
    return container::renderer::BimDisciplinePreset::None;
  }
  if (lowered == "architecture" || lowered == "1") {
    return container::renderer::BimDisciplinePreset::Architecture;
  }
  if (lowered == "mepxray" || lowered == "mep-xray" ||
      lowered == "mep_xray" || lowered == "2") {
    return container::renderer::BimDisciplinePreset::MepXray;
  }
  return fallback;
}

template <std::floating_point Scalar>
void writeVector(std::ostringstream& stream, std::string_view tag,
                 const glm::vec<3, Scalar>& value, int indent) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << '<' << tag << ">\n";
  stream << spaces << "  <X>" << scalar(value.x) << "</X>\n";
  stream << spaces << "  <Y>" << scalar(value.y) << "</Y>\n";
  stream << spaces << "  <Z>" << scalar(value.z) << "</Z>\n";
  stream << spaces << "</" << tag << ">\n";
}

void writeTextElement(std::ostringstream& stream, std::string_view tag,
                      std::string_view value, int indent) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << '<' << tag << '>' << escapeXml(value) << "</" << tag
         << ">\n";
}

void writeTextElements(std::ostringstream& stream, std::string_view groupTag,
                       std::string_view itemTag,
                       const std::vector<std::string>& values, int indent) {
  if (values.empty()) {
    return;
  }
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << '<' << groupTag << ">\n";
  for (const std::string& value : values) {
    writeTextElement(stream, itemTag, value, indent + 2);
  }
  stream << spaces << "</" << groupTag << ">\n";
}

void writeAttribute(std::ostringstream& stream, std::string_view name,
                    std::string_view value) {
  stream << ' ' << name << "=\"" << escapeXml(value) << '"';
}

void writeOptionalAttribute(std::ostringstream& stream, std::string_view name,
                            std::string_view value) {
  if (!value.empty()) {
    writeAttribute(stream, name, value);
  }
}

void writeAttribute(std::ostringstream& stream, std::string_view name,
                    bool value) {
  writeAttribute(stream, name, scalar(value));
}

void writeAttribute(std::ostringstream& stream, std::string_view name,
                    float value) {
  writeAttribute(stream, name, scalar(value));
}

void writeAttribute(std::ostringstream& stream, std::string_view name,
                    double value) {
  writeAttribute(stream, name, scalar(value));
}

void writeAttribute(std::ostringstream& stream, std::string_view name,
                    uint32_t value) {
  writeAttribute(stream, name, scalar(value));
}

std::string textDigest(std::string_view text) {
  return container::util::FingerprintContent(
      {reinterpret_cast<const unsigned char*>(text.data()), text.size()}).digest;
}

bool isHexDigit(char digit) {
  return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
}

bool isBcfUuid(std::string_view value) {
  if (value.size() != 36) return false;
  for (size_t i = 0; i < value.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (value[i] != '-') return false;
    } else if (!isHexDigit(value[i])) {
      return false;
    }
  }
  return true;
}

std::string bcfUuid(std::string_view preferred, std::string_view identity) {
  const std::string normalized = lowerAscii(preferred);
  if (isBcfUuid(normalized)) return normalized;
  std::string hex = textDigest(identity).substr(0, 32);
  // The UUIDv8 variant lets a stable content identity stand in for a missing ID.
  hex[12] = '8';
  hex[16] = '8';
  for (const size_t index : {20, 16, 12, 8}) hex.insert(index, 1, '-');
  return hex;
}

bool hasContainerMarkup(const BcfViewpointMarkup& markup) {
  return !markup.guid.empty() || !markup.viewpointFile.empty() ||
         !markup.snapshotFile.empty() || !markup.pins.empty() ||
         !markup.lines.empty();
}

void writePin(std::ostringstream& stream, const BcfPin& pin, int indent,
              std::string_view topicGuid) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  const bool writeLocation =
      finiteVector(pin.location) &&
      (pin.hasLocation || nonDefaultVector(pin.location));
  stream << spaces << "<Pin";
  writeOptionalAttribute(stream, "Guid", pinGuid(pin, topicGuid));
  writeOptionalAttribute(stream, "Label", pin.label);
  writeOptionalAttribute(stream, "IfcGuid", pin.ifcGuid);
  writeOptionalAttribute(stream, "AuthoringToolId", pin.sourceId);
  if (!writeLocation) {
    stream << "/>\n";
    return;
  }
  stream << ">\n";
  writeVector(stream, "Location", pin.location, indent + 2);
  stream << spaces << "</Pin>\n";
}

void writeMarkupLine(std::ostringstream& stream, const BcfMarkupLine& line,
                     int indent) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << "<MarkupLine";
  writeOptionalAttribute(stream, "Guid", line.guid);
  writeOptionalAttribute(stream, "Label", line.label);
  writeAttribute(stream, "ColorR", line.color.r);
  writeAttribute(stream, "ColorG", line.color.g);
  writeAttribute(stream, "ColorB", line.color.b);
  stream << ">\n";
  writeVector(stream, "Start", line.start, indent + 2);
  writeVector(stream, "End", line.end, indent + 2);
  stream << spaces << "</MarkupLine>\n";
}

void writeContainerMarkup(std::ostringstream& stream,
                          const BcfViewpointMarkup& markup, int indent,
                          std::string_view topicGuid = {}) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << "<ContainerMarkup";
  writeOptionalAttribute(stream, "Guid", markup.guid);
  writeOptionalAttribute(stream, "Viewpoint", markup.viewpointFile);
  writeOptionalAttribute(stream, "Snapshot", markup.snapshotFile);
  if (markup.pins.empty() && markup.lines.empty()) {
    stream << "/>\n";
    return;
  }
  stream << ">\n";
  for (const BcfPin& pin : markup.pins) {
    writePin(stream, pin, indent + 2, topicGuid);
  }
  for (const BcfMarkupLine& line : markup.lines) {
    writeMarkupLine(stream, line, indent + 2);
  }
  stream << spaces << "</ContainerMarkup>\n";
}

void writeFilter(std::ostringstream& stream, const BimFilterState& filter) {
  stream << "    <BimFilter";
  writeAttribute(stream, "TypeEnabled", filter.typeFilterEnabled);
  writeAttribute(stream, "Type", filter.type);
  writeAttribute(stream, "StoreyEnabled", filter.storeyFilterEnabled);
  writeAttribute(stream, "Storey", filter.storey);
  writeOptionalAttribute(stream, "StoreyId", filter.storeyId);
  writeAttribute(stream, "MaterialEnabled", filter.materialFilterEnabled);
  writeAttribute(stream, "Material", filter.material);
  writeAttribute(stream, "DisciplineEnabled", filter.disciplineFilterEnabled);
  writeAttribute(stream, "Discipline", filter.discipline);
  writeAttribute(stream, "DisciplinePreset",
                 disciplinePresetName(filter.disciplinePreset));
  writeAttribute(stream, "PhaseEnabled", filter.phaseFilterEnabled);
  writeAttribute(stream, "Phase", filter.phase);
  writeAttribute(stream, "FireRatingEnabled", filter.fireRatingFilterEnabled);
  writeAttribute(stream, "FireRating", filter.fireRating);
  writeAttribute(stream, "LoadBearingEnabled", filter.loadBearingFilterEnabled);
  writeAttribute(stream, "LoadBearing", filter.loadBearing);
  writeAttribute(stream, "StatusEnabled", filter.statusFilterEnabled);
  writeAttribute(stream, "Status", filter.status);
  writeAttribute(stream, "DrawBudgetEnabled", filter.drawBudgetEnabled);
  writeAttribute(stream, "DrawBudgetMaxObjects", filter.drawBudgetMaxObjects);
  writeAttribute(stream, "IsolateSelection", filter.isolateSelection);
  writeAttribute(stream, "HideSelection", filter.hideSelection);
  stream << "/>\n";
}

void writePhaseTimeline(std::ostringstream& stream,
                        const BimPhaseTimelineUiState& timeline) {
  stream << "    <PhaseTimeline";
  writeAttribute(stream, "Enabled", timeline.enabled);
  writeAttribute(stream, "ActivePhaseIndex", timeline.activePhaseIndex);
  writeAttribute(stream, "ShowExisting", timeline.showExisting);
  writeAttribute(stream, "ShowNew", timeline.showNew);
  writeAttribute(stream, "ShowDemolished", timeline.showDemolished);
  writeAttribute(stream, "GhostFuture", timeline.ghostFuture);
  stream << "/>\n";
}

bool isIfcGuid(std::string_view guid) {
  return guid.size() == 22 && std::ranges::all_of(guid, [](char value) {
    return (value >= '0' && value <= '9') || (value >= 'A' && value <= 'Z') ||
           (value >= 'a' && value <= 'z') || value == '_' || value == '$';
  });
}

void writeComponent(std::ostringstream& stream, std::string_view guid,
                    std::string_view sourceId, int indent, bool standard) {
  if (standard && !isIfcGuid(guid)) {
    if (sourceId.empty()) sourceId = guid;
    guid = {};
  }
  if (guid.empty() && sourceId.empty()) return;
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << "<Component";
  writeOptionalAttribute(stream, "IfcGuid", guid);
  if (standard && !sourceId.empty()) {
    stream << ">\n";
    writeTextElement(stream, "AuthoringToolId", sourceId, indent + 2);
    stream << spaces << "</Component>\n";
  } else {
    writeOptionalAttribute(stream, "AuthoringToolId", sourceId);
    stream << "/>\n";
  }
}

void writeComponentVisibility(std::ostringstream& stream, std::string_view tag,
                              const ViewpointComponentVisibility& visibility,
                              int indent, bool standard) {
  const std::string spaces(static_cast<size_t>(indent), ' ');
  stream << spaces << '<' << tag;
  writeAttribute(stream, "DefaultVisibility", visibility.defaultVisibility);
  if (visibility.exceptions.empty()) {
    stream << "/>\n";
    return;
  }
  stream << ">\n" << spaces << "  <Exceptions>\n";
  for (const auto& component : visibility.exceptions)
    writeComponent(stream, component.guid, component.sourceId, indent + 4, standard);
  stream << spaces << "  </Exceptions>\n" << spaces << "</" << tag << ">\n";
}

void writeVectorAttributes(std::ostringstream& stream, std::string_view name,
                           const glm::vec3& value) {
  const std::string prefix(name);
  writeAttribute(stream, prefix + "X", value.x);
  writeAttribute(stream, prefix + "Y", value.y);
  writeAttribute(stream, prefix + "Z", value.z);
}

void writePresentation(std::ostringstream& stream,
                       const ViewpointPresentationState& presentation) {
  stream << "    <ViewpointPresentation>\n";
  const auto& section = presentation.sectionPlane;
  stream << "      <SectionPlane";
  writeAttribute(stream, "Enabled", section.enabled);
  writeVectorAttributes(stream, "Normal", section.normal);
  writeAttribute(stream, "Offset", section.offset);
  writeAttribute(stream, "GridVisible", section.visualPlaneVisible);
  writeAttribute(stream, "GridEditable", section.visualPlaneEditable);
  writeAttribute(stream, "GridSize", section.visualPlaneSize);
  writeVectorAttributes(stream, "GridColor", section.visualPlaneColor);
  writeAttribute(stream, "GridOpacity", section.visualPlaneOpacity);
  writeAttribute(stream, "GridLineWidth", section.visualPlaneLineWidth);
  stream << "/>\n";

  const auto& box = presentation.boxClip;
  stream << "      <BoxClip";
  writeAttribute(stream, "Enabled", box.enabled);
  writeAttribute(stream, "Invert", box.invert);
  writeVectorAttributes(stream, "Min", box.min);
  writeVectorAttributes(stream, "Max", box.max);
  stream << "/>\n";

  const auto& plan = presentation.floorPlan;
  stream << "      <FloorPlan";
  writeAttribute(stream, "Enabled", plan.enabled);
  writeAttribute(stream, "DepthTest", plan.depthTest);
  writeAttribute(stream, "SourceElevation",
                 plan.elevationMode == BimFloorPlanElevationMode::SourceElevation);
  writeVectorAttributes(stream, "Color", plan.color);
  writeAttribute(stream, "Opacity", plan.opacity);
  writeAttribute(stream, "LineWidth", plan.lineWidth);
  stream << "/>\n";

  if (presentation.serviceRoutes) {
    const auto& routes = *presentation.serviceRoutes;
    stream << "      <ServiceRoutes";
    writeAttribute(stream, "Enabled", routes.enabled);
    writeAttribute(stream, "Plumbing", routes.plumbing);
    writeAttribute(stream, "Electrical", routes.electrical);
    writeAttribute(stream, "Projection",
                   container::renderer::bimServiceRouteProjectionName(routes.projection));
    stream << "/>\n";
  }

  const auto& cap = presentation.clipCapHatching;
  stream << "      <ClipCapHatching";
  writeAttribute(stream, "CapPreview", cap.capPreview);
  writeAttribute(stream, "HatchingPreview", cap.hatchingPreview);
  writeVectorAttributes(stream, "CapColor", cap.capColor);
  writeAttribute(stream, "CapOpacity", cap.capOpacity);
  writeAttribute(stream, "HatchSpacing", cap.hatchSpacing);
  writeAttribute(stream, "HatchAngleDegrees", cap.hatchAngleDegrees);
  writeAttribute(stream, "HatchLineWidth", cap.hatchLineWidth);
  writeVectorAttributes(stream, "HatchColor", cap.hatchColor);
  writeAttribute(stream, "PerMaterialCutStyles", cap.perMaterialCutStyles);
  writeAttribute(stream, "ConcreteMaterialIndex", cap.concreteMaterialIndex);
  writeAttribute(stream, "ConcreteHatchSpacing", cap.concreteHatchSpacing);
  writeAttribute(stream, "GlassMaterialIndex", cap.glassMaterialIndex);
  writeAttribute(stream, "GlassHatchSpacing", cap.glassHatchSpacing);
  writeAttribute(stream, "SectionMarkersPreview", cap.sectionMarkersPreview);
  writeVectorAttributes(stream, "SectionMarkerColor", cap.sectionMarkerColor);
  writeAttribute(stream, "SectionMarkerLineWidth", cap.sectionMarkerLineWidth);
  stream << "/>\n";

  const auto& layers = presentation.layers;
  stream << "      <Layers";
  writeAttribute(stream, "PointCloudVisible", layers.pointCloudVisible);
  writeAttribute(stream, "CurvesVisible", layers.curvesVisible);
  writeAttribute(stream, "SpaceLayerVisible", layers.spaceLayerVisible);
  writeAttribute(stream, "XrayLayerVisible", layers.xrayLayerVisible);
  writeAttribute(stream, "ClashLayerVisible", layers.clashLayerVisible);
  writeAttribute(stream, "MarkupLayerVisible", layers.markupLayerVisible);
  stream << "/>\n";
  if (presentation.componentVisibility)
    writeComponentVisibility(stream, "EditorVisibility",
                             *presentation.componentVisibility, 6, false);
  stream << "    </ViewpointPresentation>\n";
}

std::optional<std::string_view> openTag(std::string_view xml,
                                        std::string_view tag) {
  const std::string opening = "<" + std::string(tag);
  size_t begin = 0;
  while ((begin = xml.find(opening, begin)) != std::string_view::npos) {
    const size_t afterName = begin + opening.size();
    if (afterName >= xml.size() || xml[afterName] == '>' ||
        xml[afterName] == '/' ||
        std::isspace(static_cast<unsigned char>(xml[afterName])) != 0) {
      const size_t end = xml.find('>', begin);
      if (end == std::string_view::npos) {
        return std::nullopt;
      }
      return xml.substr(begin, end - begin + 1u);
    }
    begin = afterName;
  }
  return std::nullopt;
}

std::string trim(std::string_view value) {
  size_t begin = 0;
  while (begin < value.size() &&
         std::isspace(static_cast<unsigned char>(value[begin])) != 0) {
    ++begin;
  }
  size_t end = value.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(value[end - 1u])) != 0) {
    --end;
  }
  return std::string(value.substr(begin, end - begin));
}

std::optional<std::string> attribute(std::string_view tag,
                                     std::string_view name) {
  constexpr std::string_view whitespace = " \t\r\n";
  size_t position = tag.find_first_of(whitespace);
  while ((position = tag.find_first_not_of(whitespace, position)) !=
         std::string_view::npos) {
    if (tag[position] == '/' || tag[position] == '>') {
      break;
    }
    const size_t nameEnd = tag.find_first_of(" \t\r\n=/>", position);
    if (nameEnd == std::string_view::npos) {
      break;
    }
    const std::string_view foundName = tag.substr(position, nameEnd - position);
    const size_t equals = tag.find_first_not_of(whitespace, nameEnd);
    if (equals == std::string_view::npos || tag[equals] != '=') {
      break;
    }
    const size_t quote = tag.find_first_not_of(whitespace, equals + 1u);
    if (quote == std::string_view::npos ||
        (tag[quote] != '"' && tag[quote] != '\'')) {
      break;
    }
    const size_t end = tag.find(tag[quote], quote + 1u);
    if (end == std::string_view::npos) {
      break;
    }
    if (foundName == name) {
      return unescapeXml(std::string(tag.substr(quote + 1u, end - quote - 1u)));
    }
    position = end + 1u;
  }
  return std::nullopt;
}

float floatAttribute(std::string_view tag, std::string_view name,
                     float fallback) {
  const auto value = attribute(tag, name);
  if (!value || value->empty()) {
    return fallback;
  }
  char* end = nullptr;
  const double parsed = std::strtod(value->c_str(), &end);
  if (end == value->c_str() || end == nullptr || *end != '\0' ||
      !std::isfinite(parsed) ||
      std::abs(parsed) > std::numeric_limits<float>::max()) {
    return fallback;
  }
  return static_cast<float>(parsed);
}

uint32_t uintAttribute(std::string_view tag, std::string_view name,
                       uint32_t fallback) {
  const auto value = attribute(tag, name);
  if (!value || value->empty()) {
    return fallback;
  }
  try {
    const unsigned long parsed = std::stoul(*value);
    if (parsed <= std::numeric_limits<uint32_t>::max()) {
      return static_cast<uint32_t>(parsed);
    }
  } catch (...) {
  }
  return fallback;
}

bool boolAttribute(std::string_view tag, std::string_view name,
                   bool fallback) {
  auto value = attribute(tag, name);
  if (!value) {
    return fallback;
  }
  std::ranges::transform(*value, value->begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  if (*value == "true" || *value == "1") {
    return true;
  }
  if (*value == "false" || *value == "0") {
    return false;
  }
  return fallback;
}

std::string stringAttribute(std::string_view tag, std::string_view name) {
  return attribute(tag, name).value_or("");
}

std::string firstStringAttribute(std::string_view tag,
                                 std::initializer_list<std::string_view> names) {
  for (std::string_view name : names) {
    if (auto value = attribute(tag, name)) {
      return *value;
    }
  }
  return {};
}

void readFilter(std::string_view tag, BimFilterState& filter) {
  filter.typeFilterEnabled = boolAttribute(tag, "TypeEnabled", false);
  filter.type = stringAttribute(tag, "Type");
  filter.storeyFilterEnabled = boolAttribute(tag, "StoreyEnabled", false);
  filter.storey = stringAttribute(tag, "Storey");
  filter.storeyId = stringAttribute(tag, "StoreyId");
  filter.materialFilterEnabled = boolAttribute(tag, "MaterialEnabled", false);
  filter.material = stringAttribute(tag, "Material");
  filter.disciplineFilterEnabled =
      boolAttribute(tag, "DisciplineEnabled", false);
  filter.discipline = stringAttribute(tag, "Discipline");
  filter.disciplinePreset = disciplinePresetFromString(
      stringAttribute(tag, "DisciplinePreset"), filter.disciplinePreset);
  filter.phaseFilterEnabled = boolAttribute(tag, "PhaseEnabled", false);
  filter.phase = stringAttribute(tag, "Phase");
  filter.fireRatingFilterEnabled =
      boolAttribute(tag, "FireRatingEnabled", false);
  filter.fireRating = stringAttribute(tag, "FireRating");
  filter.loadBearingFilterEnabled =
      boolAttribute(tag, "LoadBearingEnabled", false);
  filter.loadBearing = stringAttribute(tag, "LoadBearing");
  filter.statusFilterEnabled = boolAttribute(tag, "StatusEnabled", false);
  filter.status = stringAttribute(tag, "Status");
  filter.drawBudgetEnabled = boolAttribute(tag, "DrawBudgetEnabled", false);
  filter.drawBudgetMaxObjects = uintAttribute(tag, "DrawBudgetMaxObjects", 0u);
  filter.isolateSelection = boolAttribute(tag, "IsolateSelection", false);
  filter.hideSelection = boolAttribute(tag, "HideSelection", false);
}

void readPhaseTimeline(std::string_view tag,
                       BimPhaseTimelineUiState& timeline) {
  timeline.enabled = boolAttribute(tag, "Enabled", false);
  timeline.activePhaseIndex =
      uintAttribute(tag, "ActivePhaseIndex", timeline.activePhaseIndex);
  timeline.showExisting = boolAttribute(tag, "ShowExisting", true);
  timeline.showNew = boolAttribute(tag, "ShowNew", true);
  timeline.showDemolished = boolAttribute(tag, "ShowDemolished", false);
  timeline.ghostFuture = boolAttribute(tag, "GhostFuture", false);
}

std::optional<std::string_view> tagBody(std::string_view xml,
                                        std::string_view tag) {
  const std::string opening = "<" + std::string(tag);
  size_t begin = 0;
  while ((begin = xml.find(opening, begin)) != std::string_view::npos) {
    const size_t afterName = begin + opening.size();
    if (afterName < xml.size() && xml[afterName] != '>' &&
        xml[afterName] != '/' &&
        std::isspace(static_cast<unsigned char>(xml[afterName])) == 0) {
      begin = afterName;
      continue;
    }
    const size_t openEnd = xml.find('>', begin);
    if (openEnd == std::string_view::npos || xml[openEnd - 1u] == '/') {
      return std::nullopt;
    }
    const std::string closing = "</" + std::string(tag) + ">";
    const size_t closeBegin = xml.find(closing, openEnd + 1u);
    if (closeBegin == std::string_view::npos) {
      return std::nullopt;
    }
    return xml.substr(openEnd + 1u, closeBegin - openEnd - 1u);
  }
  return std::nullopt;
}

std::string stringElement(std::string_view xml, std::string_view tag) {
  const auto body = tagBody(xml, tag);
  return body ? unescapeXml(trim(*body)) : std::string{};
}

struct XmlElementView {
  std::string_view tag;
  std::string_view body;
};

bool tagNameBoundary(std::string_view xml, size_t afterName) {
  return afterName >= xml.size() || xml[afterName] == '>' ||
         xml[afterName] == '/' ||
         std::isspace(static_cast<unsigned char>(xml[afterName])) != 0;
}

std::vector<XmlElementView> elements(std::string_view xml,
                                     std::string_view tag) {
  std::vector<XmlElementView> views;
  const std::string opening = "<" + std::string(tag);
  const std::string closing = "</" + std::string(tag) + ">";
  size_t begin = 0;
  while ((begin = xml.find(opening, begin)) != std::string_view::npos) {
    const size_t afterName = begin + opening.size();
    if (!tagNameBoundary(xml, afterName)) {
      begin = afterName;
      continue;
    }
    const size_t openEnd = xml.find('>', begin);
    if (openEnd == std::string_view::npos) {
      break;
    }

    const std::string_view tagView = xml.substr(begin, openEnd - begin + 1u);
    if (openEnd > begin && xml[openEnd - 1u] == '/') {
      views.push_back({tagView, {}});
      begin = openEnd + 1u;
      continue;
    }

    size_t search = openEnd + 1u;
    size_t closeBegin = std::string_view::npos;
    uint32_t depth = 1u;
    while (depth > 0u) {
      size_t nextOpen = xml.find(opening, search);
      while (nextOpen != std::string_view::npos &&
             !tagNameBoundary(xml, nextOpen + opening.size())) {
        nextOpen = xml.find(opening, nextOpen + opening.size());
      }
      const size_t nextClose = xml.find(closing, search);
      if (nextClose == std::string_view::npos) {
        closeBegin = std::string_view::npos;
        break;
      }
      if (nextOpen != std::string_view::npos && nextOpen < nextClose) {
        ++depth;
        search = nextOpen + opening.size();
        continue;
      }
      --depth;
      if (depth == 0u) {
        closeBegin = nextClose;
      }
      search = nextClose + closing.size();
    }
    if (closeBegin == std::string_view::npos) {
      break;
    }
    views.push_back(
        {tagView, xml.substr(openEnd + 1u, closeBegin - openEnd - 1u)});
    begin = closeBegin + closing.size();
  }
  return views;
}

std::vector<std::string> stringElements(std::string_view xml,
                                        std::string_view tag) {
  std::vector<std::string> values;
  for (const XmlElementView element : elements(xml, tag)) {
    values.push_back(unescapeXml(trim(element.body)));
  }
  return values;
}

std::vector<std::string> groupedStringElements(std::string_view xml,
                                               std::string_view groupTag,
                                               std::string_view itemTag) {
  const auto body = tagBody(xml, groupTag);
  return body ? stringElements(*body, itemTag) : std::vector<std::string>{};
}

std::optional<glm::vec3> vectorElement(std::string_view xml,
                                       std::string_view tag);

std::vector<BcfPin> readPins(std::string_view xml) {
  std::vector<BcfPin> pins;
  for (const XmlElementView pinElement : elements(xml, "Pin")) {
    BcfPin pin{};
    pin.guid = stringAttribute(pinElement.tag, "Guid");
    pin.label = stringAttribute(pinElement.tag, "Label");
    pin.ifcGuid = firstStringAttribute(pinElement.tag, {"IfcGuid", "ifcGuid"});
    pin.sourceId = firstStringAttribute(
        pinElement.tag, {"AuthoringToolId", "SourceId", "OriginatingSystem"});
    if (const auto location = vectorElement(pinElement.body, "Location")) {
      pin.hasLocation = true;
      pin.location = *location;
    } else if (const auto point = vectorElement(pinElement.body, "Point")) {
      pin.hasLocation = true;
      pin.location = *point;
    }
    pins.push_back(std::move(pin));
  }
  return pins;
}

std::vector<BcfMarkupLine> readMarkupLines(std::string_view xml) {
  std::vector<BcfMarkupLine> lines;
  for (const XmlElementView lineElement : elements(xml, "MarkupLine")) {
    const auto start = vectorElement(lineElement.body, "Start");
    const auto end = vectorElement(lineElement.body, "End");
    if (!start || !end) {
      continue;
    }

    BcfMarkupLine line{};
    line.guid = stringAttribute(lineElement.tag, "Guid");
    line.label = stringAttribute(lineElement.tag, "Label");
    line.start = *start;
    line.end = *end;
    line.color.r = floatAttribute(lineElement.tag, "ColorR", 1.0f);
    line.color.g = floatAttribute(lineElement.tag, "ColorG", 1.0f);
    line.color.b = floatAttribute(lineElement.tag, "ColorB", 1.0f);
    lines.push_back(std::move(line));
  }
  return lines;
}

BcfViewpointMarkup readViewpointMarkup(std::string_view tag,
                                       std::string_view body) {
  BcfViewpointMarkup markup{};
  markup.guid = stringAttribute(tag, "Guid");
  markup.viewpointFile = stringAttribute(tag, "Viewpoint");
  markup.snapshotFile = stringAttribute(tag, "Snapshot");
  if (markup.viewpointFile.empty()) {
    markup.viewpointFile = stringElement(body, "Viewpoint");
  }
  if (markup.snapshotFile.empty()) {
    markup.snapshotFile = stringElement(body, "Snapshot");
  }
  if (const auto containerBody = tagBody(body, "ContainerMarkup")) {
    if (const auto containerTag = openTag(body, "ContainerMarkup")) {
      if (markup.guid.empty()) {
        markup.guid = stringAttribute(*containerTag, "Guid");
      }
      if (markup.viewpointFile.empty()) {
        markup.viewpointFile = stringAttribute(*containerTag, "Viewpoint");
      }
      if (markup.snapshotFile.empty()) {
        markup.snapshotFile = stringAttribute(*containerTag, "Snapshot");
      }
    }
    markup.pins = readPins(*containerBody);
    markup.lines = readMarkupLines(*containerBody);
  } else {
    markup.pins = readPins(body);
    markup.lines = readMarkupLines(body);
  }
  return markup;
}

void ensurePinGuids(BcfMarkup& markup) {
  for (BcfViewpointMarkup& viewpoint : markup.viewpoints) {
    for (BcfPin& pin : viewpoint.pins) {
      if (pin.guid.empty()) {
        pin.guid = StablePinGuid(pin.ifcGuid, pin.sourceId, markup.topic.guid);
      }
    }
  }
}

std::optional<double> doubleElement(std::string_view xml,
                                   std::string_view tag) {
  const auto body = tagBody(xml, tag);
  if (!body) {
    return std::nullopt;
  }
  const std::string text = trim(*body);
  const char* begin = text.data() + (text.starts_with('+') ? 1 : 0);
  const char* end = text.data() + text.size();
  double value = 0.0;
  const auto result = std::from_chars(begin, end, value);
  if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(value))
    return std::nullopt;
  return value;
}

std::optional<float> floatElement(std::string_view xml,
                                  std::string_view tag) {
  const auto value = doubleElement(xml, tag);
  if (!value || std::abs(*value) > std::numeric_limits<float>::max())
    return std::nullopt;
  return static_cast<float>(*value);
}

std::optional<glm::vec3> vectorElement(std::string_view xml,
                                       std::string_view tag) {
  const auto body = tagBody(xml, tag);
  if (!body) {
    return std::nullopt;
  }
  const auto x = floatElement(*body, "X");
  const auto y = floatElement(*body, "Y");
  const auto z = floatElement(*body, "Z");
  if (!x || !y || !z) {
    return std::nullopt;
  }
  return glm::vec3{*x, *y, *z};
}

std::optional<glm::dvec3> doubleVectorElement(std::string_view xml,
                                              std::string_view tag) {
  const auto body = tagBody(xml, tag);
  if (!body) return std::nullopt;
  const auto x = doubleElement(*body, "X");
  const auto y = doubleElement(*body, "Y");
  const auto z = doubleElement(*body, "Z");
  if (!x || !y || !z) return std::nullopt;
  return glm::dvec3{*x, *y, *z};
}

bool readStandardCamera(std::string_view xml, ViewpointSnapshotState& snapshot) {
  ViewpointProjectionState projection{};
  auto cameraBody = tagBody(xml, "PerspectiveCamera");
  if (!cameraBody) {
    cameraBody = tagBody(xml, "OrthogonalCamera");
    projection.orthographic = true;
  }
  if (!cameraBody) {
    return false;
  }
  const auto position = vectorElement(*cameraBody, "CameraViewPoint");
  const auto direction = doubleVectorElement(*cameraBody, "CameraDirection");
  if (!position || !direction) {
    return false;
  }

  const double directionLength = std::hypot(direction->x, direction->y, direction->z);
  if (!std::isfinite(directionLength) || directionLength <= 1.0e-6f) {
    return false;
  }
  const auto aspectRatio = floatElement(*cameraBody, "AspectRatio");
  if (openTag(*cameraBody, "AspectRatio") &&
      (!aspectRatio || *aspectRatio <= 0.0f)) {
    return false;
  }
  projection.aspectRatio = aspectRatio.value_or(projection.aspectRatio);
  if (projection.orthographic) {
    const auto height = floatElement(*cameraBody, "ViewToWorldScale");
    if (!height || *height <= 0.0f) {
      return false;
    }
    projection.orthographicViewHeight = *height;
  } else {
    const auto fov = floatElement(*cameraBody, "FieldOfView");
    if (openTag(*cameraBody, "FieldOfView") &&
        (!fov || *fov <= 0.0f || *fov >= 180.0f)) {
      return false;
    }
    projection.verticalFieldOfViewDegrees =
        fov.value_or(projection.verticalFieldOfViewDegrees);
  }

  TransformControls& camera = snapshot.camera;
  const glm::dvec3 forward = fromBcfAxes(*direction / directionLength);
  glm::dvec3 heading = forward;
  const auto up = doubleVectorElement(*cameraBody, "CameraUpVector");
  if (std::hypot(forward.x, forward.z) <= 1.0e-6 && up)
    heading = -std::copysign(1.0, forward.y) * fromBcfAxes(*up);
  camera.position = glm::vec3(fromBcfAxes(*position));
  camera.rotationDegrees.x =
      static_cast<float>(glm::degrees(std::asin(std::clamp(forward.y, -1.0, 1.0))));
  camera.rotationDegrees.y =
      static_cast<float>(glm::degrees(std::atan2(-heading.z, heading.x)));
  camera.rotationDegrees.z = 0.0f;
  camera.scale = {1.0f, 1.0f, 1.0f};
  if (up) {
    if (const auto basis = normalizedCameraBasis(forward, fromBcfAxes(*up));
        basis && (std::abs(camera.rotationDegrees.x) > 89.0f ||
                  glm::length(basis->up - cameraUp(basis->direction)) > 1.0e-5f))
      snapshot.cameraBasis = *basis;
  }
  snapshot.projection = projection;
  snapshot.standardMetricCoordinates = true;
  return true;
}

ViewpointBimComponent readComponent(const XmlElementView& component) {
  ViewpointBimComponent identity;
  identity.guid = firstStringAttribute(component.tag, {"IfcGuid", "ifcGuid"});
  identity.sourceId = stringAttribute(component.tag, "AuthoringToolId");
  if (identity.sourceId.empty()) {
    identity.sourceId = stringElement(component.body, "AuthoringToolId");
  }
  return identity;
}

void readStandardComponentSelection(std::string_view xml,
                                    ViewpointSnapshotState& snapshot) {
  const auto selection = tagBody(xml, "Selection");
  if (!selection) {
    return;
  }
  for (const auto& component : elements(*selection, "Component")) {
    ViewpointBimComponent identity = readComponent(component);
    if (identity.guid.empty() && identity.sourceId.empty()) continue;
    if (snapshot.selectedBimGuid.empty() && snapshot.selectedBimSourceId.empty()) {
      snapshot.selectedBimGuid = std::move(identity.guid);
      snapshot.selectedBimSourceId = std::move(identity.sourceId);
    } else if (snapshot.selectedBimGuid != identity.guid || snapshot.selectedBimSourceId != identity.sourceId) {
      snapshot.additionalBimSelections.push_back(std::move(identity));
    }
  }
}

std::optional<ViewpointComponentVisibility> readComponentVisibility(
    std::string_view xml, std::string_view name) {
  const auto tag = openTag(xml, name);
  if (!tag) return std::nullopt;
  ViewpointComponentVisibility visibility{
      .defaultVisibility = boolAttribute(*tag, "DefaultVisibility", false)};
  if (const auto body = tagBody(xml, name)) {
    if (const auto exceptions = tagBody(*body, "Exceptions")) {
      for (const auto& element : elements(*exceptions, "Component")) {
        auto component = readComponent(element);
        if (!component.guid.empty() || !component.sourceId.empty())
          visibility.exceptions.push_back(std::move(component));
      }
    }
  }
  return visibility;
}

bool readClippingPlanes(std::string_view xml, ViewpointSnapshotState& snapshot) {
  snapshot.clippingPlanes.emplace();
  const auto body = tagBody(xml, "ClippingPlanes");
  if (!body) {
    const auto tag = openTag(xml, "ClippingPlanes");
    return !tag || tag->ends_with("/>");
  }
  for (const auto& plane : elements(*body, "ClippingPlane")) {
    const auto location = doubleVectorElement(plane.body, "Location");
    const auto direction = doubleVectorElement(plane.body, "Direction");
    if (!location || !direction) return false;
    const double length = std::hypot(direction->x, direction->y, direction->z);
    if (!std::isfinite(length) || length <= 0.0) return false;
    // BCF's direction enters the clipped half-space. Vulkan keeps the side
    // where the inward plane equation is positive.
    const glm::dvec3 inward = -fromBcfAxes(*direction) / length;
    const double offset = -glm::dot(inward, fromBcfAxes(*location));
    if (!std::isfinite(offset)) return false;
    snapshot.clippingPlanes->emplace_back(inward, offset);
  }
  return true;
}

glm::vec3 readVectorAttributes(std::string_view tag, std::string_view name,
                              glm::vec3 fallback) {
  const std::string prefix(name);
  return {floatAttribute(tag, prefix + "X", fallback.x),
          floatAttribute(tag, prefix + "Y", fallback.y),
          floatAttribute(tag, prefix + "Z", fallback.z)};
}

std::optional<ViewpointPresentationState> readPresentation(std::string_view xml) {
  ViewpointPresentationState presentation;
  if (const auto tag = openTag(xml, "SectionPlane")) {
    auto& section = presentation.sectionPlane;
    section.enabled = boolAttribute(*tag, "Enabled", section.enabled);
    section.normal = readVectorAttributes(*tag, "Normal", section.normal);
    section.offset = floatAttribute(*tag, "Offset", section.offset);
    section.visualPlaneVisible = boolAttribute(*tag, "GridVisible", section.visualPlaneVisible);
    section.visualPlaneEditable = boolAttribute(*tag, "GridEditable", section.visualPlaneEditable);
    section.visualPlaneSize = floatAttribute(*tag, "GridSize", section.visualPlaneSize);
    section.visualPlaneColor = readVectorAttributes(*tag, "GridColor", section.visualPlaneColor);
    section.visualPlaneOpacity = floatAttribute(*tag, "GridOpacity", section.visualPlaneOpacity);
    section.visualPlaneLineWidth = floatAttribute(*tag, "GridLineWidth", section.visualPlaneLineWidth);
  }
  if (const auto tag = openTag(xml, "BoxClip")) {
    auto& box = presentation.boxClip;
    box.enabled = boolAttribute(*tag, "Enabled", box.enabled);
    box.invert = boolAttribute(*tag, "Invert", box.invert);
    box.min = readVectorAttributes(*tag, "Min", box.min);
    box.max = readVectorAttributes(*tag, "Max", box.max);
  }
  if (const auto tag = openTag(xml, "FloorPlan")) {
    auto& plan = presentation.floorPlan;
    plan.enabled = boolAttribute(*tag, "Enabled", plan.enabled);
    plan.depthTest = boolAttribute(*tag, "DepthTest", plan.depthTest);
    plan.elevationMode = boolAttribute(*tag, "SourceElevation", false)
                             ? BimFloorPlanElevationMode::SourceElevation
                             : BimFloorPlanElevationMode::ProjectedGround;
    plan.color = readVectorAttributes(*tag, "Color", plan.color);
    plan.opacity = floatAttribute(*tag, "Opacity", plan.opacity);
    plan.lineWidth = floatAttribute(*tag, "LineWidth", plan.lineWidth);
  }
  if (const auto tag = openTag(xml, "ServiceRoutes")) {
    container::renderer::BimServiceRouteOverlaySettings routes;
    const auto projection = stringAttribute(*tag, "Projection");
    if (projection == "source-elevation") {
      routes.projection = container::renderer::BimServiceRouteProjection::SourceElevation;
    } else if (projection == "projected-plan") {
      routes.projection = container::renderer::BimServiceRouteProjection::ProjectedPlan;
    } else {
      return std::nullopt;
    }
    routes.enabled = boolAttribute(*tag, "Enabled", routes.enabled);
    routes.plumbing = boolAttribute(*tag, "Plumbing", routes.plumbing);
    routes.electrical = boolAttribute(*tag, "Electrical", routes.electrical);
    presentation.serviceRoutes = routes;
  }
  if (const auto tag = openTag(xml, "ClipCapHatching")) {
    auto& cap = presentation.clipCapHatching;
    cap.capPreview = boolAttribute(*tag, "CapPreview", cap.capPreview);
    cap.hatchingPreview = boolAttribute(*tag, "HatchingPreview", cap.hatchingPreview);
    cap.capColor = readVectorAttributes(*tag, "CapColor", cap.capColor);
    cap.capOpacity = floatAttribute(*tag, "CapOpacity", cap.capOpacity);
    cap.hatchSpacing = floatAttribute(*tag, "HatchSpacing", cap.hatchSpacing);
    cap.hatchAngleDegrees = floatAttribute(*tag, "HatchAngleDegrees", cap.hatchAngleDegrees);
    cap.hatchLineWidth = floatAttribute(*tag, "HatchLineWidth", cap.hatchLineWidth);
    cap.hatchColor = readVectorAttributes(*tag, "HatchColor", cap.hatchColor);
    cap.perMaterialCutStyles = boolAttribute(*tag, "PerMaterialCutStyles", cap.perMaterialCutStyles);
    cap.concreteMaterialIndex = uintAttribute(*tag, "ConcreteMaterialIndex", cap.concreteMaterialIndex);
    cap.concreteHatchSpacing = floatAttribute(*tag, "ConcreteHatchSpacing", cap.concreteHatchSpacing);
    cap.glassMaterialIndex = uintAttribute(*tag, "GlassMaterialIndex", cap.glassMaterialIndex);
    cap.glassHatchSpacing = floatAttribute(*tag, "GlassHatchSpacing", cap.glassHatchSpacing);
    cap.sectionMarkersPreview = boolAttribute(*tag, "SectionMarkersPreview", cap.sectionMarkersPreview);
    cap.sectionMarkerColor = readVectorAttributes(*tag, "SectionMarkerColor", cap.sectionMarkerColor);
    cap.sectionMarkerLineWidth = floatAttribute(*tag, "SectionMarkerLineWidth", cap.sectionMarkerLineWidth);
  }
  if (const auto tag = openTag(xml, "Layers")) {
    auto& layers = presentation.layers;
    layers.pointCloudVisible = boolAttribute(*tag, "PointCloudVisible", layers.pointCloudVisible);
    layers.curvesVisible = boolAttribute(*tag, "CurvesVisible", layers.curvesVisible);
    layers.spaceLayerVisible = boolAttribute(*tag, "SpaceLayerVisible", layers.spaceLayerVisible);
    layers.xrayLayerVisible = boolAttribute(*tag, "XrayLayerVisible", layers.xrayLayerVisible);
    layers.clashLayerVisible = boolAttribute(*tag, "ClashLayerVisible", layers.clashLayerVisible);
    layers.markupLayerVisible = boolAttribute(*tag, "MarkupLayerVisible", layers.markupLayerVisible);
  }
  presentation.componentVisibility = readComponentVisibility(xml, "EditorVisibility");
  return presentation;
}

void writeNativeSnapshot(std::ostringstream& stream,
                         const ViewpointSnapshotState& snapshot) {
  stream << "  <ContainerSnapshot";
  writeAttribute(stream, "StandardMetricCoordinates", snapshot.standardMetricCoordinates);
  writeAttribute(stream, "MetresPerRendererUnit", snapshot.metresPerRendererUnit);
  writeAttribute(stream, "HasClippingPlanes", snapshot.clippingPlanes.has_value());
  stream << ">\n";
  stream << "    <Label Value=\"" << escapeXml(snapshot.label) << "\"/>\n";
  stream << "    <Camera";
  writeVectorAttributes(stream, "Position", snapshot.camera.position);
  writeVectorAttributes(stream, "Rotation", snapshot.camera.rotationDegrees);
  writeVectorAttributes(stream, "Scale", snapshot.camera.scale);
  stream << "/>\n";
  if (snapshot.cameraBasis) {
    stream << "    <CameraBasis";
    writeVectorAttributes(stream, "Direction", snapshot.cameraBasis->direction);
    writeVectorAttributes(stream, "Up", snapshot.cameraBasis->up);
    stream << "/>\n";
  }
  if (snapshot.projection) {
    const auto& projection = *snapshot.projection;
    stream << "    <Projection";
    writeAttribute(stream, "Orthographic", projection.orthographic);
    writeAttribute(stream, "VerticalFieldOfView", projection.verticalFieldOfViewDegrees);
    writeAttribute(stream, "OrthographicViewHeight", projection.orthographicViewHeight);
    writeAttribute(stream, "AspectRatio", projection.aspectRatio);
    if (projection.clipRange) {
      writeAttribute(stream, "NearPlane", projection.clipRange->nearPlane);
      writeAttribute(stream, "FarPlane", projection.clipRange->farPlane);
      writeAttribute(stream, "InfiniteFar", projection.clipRange->infiniteFar);
    }
    if (projection.fixedAspect) writeAttribute(stream, "FixedAspect", true);
    stream << "/>\n";
  }
  stream << "    <SelectionState";
  writeAttribute(stream, "MeshNode", snapshot.selectedMeshNode);
  writeAttribute(stream, "BimObjectIndex", snapshot.selectedBimObjectIndex);
  writeAttribute(stream, "BimGuid", snapshot.selectedBimGuid);
  writeAttribute(stream, "BimType", snapshot.selectedBimType);
  writeAttribute(stream, "BimSourceId", snapshot.selectedBimSourceId);
  writeAttribute(stream, "BimModelPath", snapshot.bimModelPath);
  stream << "/>\n";
  stream << "    <AdditionalBimSelections>\n";
  for (const auto& component : snapshot.additionalBimSelections)
    writeComponent(stream, component.guid, component.sourceId, 6, false);
  stream << "    </AdditionalBimSelections>\n";
  for (const auto& proof : snapshot.bimModelSourceFingerprints) {
    stream << "    <BimModelSource";
    writeAttribute(stream, "Sha256", proof.digest);
    writeAttribute(stream, "ByteSize", std::to_string(proof.byteSize));
    stream << "/>\n";
  }
  if (snapshot.presentation) writePresentation(stream, *snapshot.presentation);
  writeFilter(stream, snapshot.bimFilter);
  writePhaseTimeline(stream, snapshot.phaseTimeline);
  stream << "  </ContainerSnapshot>\n";
}

std::optional<double> doubleAttribute(std::string_view tag, std::string_view name) {
  const auto text = attribute(tag, name);
  if (!text || text->empty()) return std::nullopt;
  double value = 0.0;
  const auto end = text->data() + text->size();
  const auto result = std::from_chars(text->data(), end, value);
  if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(value))
    return std::nullopt;
  return value;
}

bool readNativeSnapshot(std::string_view body, std::string_view metadataTag,
                        ViewpointSnapshotState& snapshot, bool sidecar) {
  const double scale = doubleAttribute(metadataTag, "MetresPerRendererUnit").value_or(1.0);
  if (scale <= 0.0) return false;
  snapshot.metresPerRendererUnit = scale;
  snapshot.standardMetricCoordinates = boolAttribute(metadataTag, "StandardMetricCoordinates", false);
  if (sidecar && !boolAttribute(metadataTag, "HasClippingPlanes", false)) {
    snapshot.clippingPlanes.reset();
  } else if (snapshot.clippingPlanes && !snapshot.standardMetricCoordinates) {
    for (auto& plane : *snapshot.clippingPlanes) {
      plane.w /= scale;
      if (!std::isfinite(plane.w)) return false;
    }
  }
  if (const auto tag = openTag(body, "Label"))
    snapshot.label = stringAttribute(*tag, "Value");
  const auto cameraTag = openTag(body, "Camera");
  if (!cameraTag) return false;
  snapshot.camera.position = readVectorAttributes(*cameraTag, "Position", glm::vec3(0.0f));
  snapshot.camera.rotationDegrees = readVectorAttributes(*cameraTag, "Rotation", glm::vec3(0.0f));
  snapshot.camera.scale = readVectorAttributes(*cameraTag, "Scale", glm::vec3(1.0f));
  // An older companion supplies the legacy pose and has no separate camera basis.
  snapshot.cameraBasis.reset();
  const float missingNumber = std::numeric_limits<float>::quiet_NaN();
  if (const auto tag = openTag(body, "CameraBasis")) {
    const ViewpointCameraBasis basis{
        readVectorAttributes(*tag, "Direction", glm::vec3(missingNumber)),
        readVectorAttributes(*tag, "Up", glm::vec3(missingNumber))};
    if (!normalizedCameraBasis(glm::dvec3(basis.direction), glm::dvec3(basis.up))) return false;
    snapshot.cameraBasis = basis;
  }
  snapshot.projection.reset();
  if (const auto tag = openTag(body, "Projection")) {
    ViewpointProjectionState projection{};
    projection.orthographic = boolAttribute(*tag, "Orthographic", projection.orthographic);
    projection.verticalFieldOfViewDegrees = floatAttribute(
        *tag, "VerticalFieldOfView", projection.verticalFieldOfViewDegrees);
    projection.orthographicViewHeight = floatAttribute(
        *tag, "OrthographicViewHeight", projection.orthographicViewHeight);
    projection.aspectRatio = floatAttribute(*tag, "AspectRatio", projection.aspectRatio);
    if (projection.verticalFieldOfViewDegrees <= 0.0f ||
        projection.verticalFieldOfViewDegrees >= 180.0f ||
        projection.orthographicViewHeight <= 0.0f || projection.aspectRatio <= 0.0f)
      return false;
    const auto infiniteFar = attribute(*tag, "InfiniteFar");
    if (infiniteFar || attribute(*tag, "NearPlane") || attribute(*tag, "FarPlane")) {
      if (!infiniteFar || (*infiniteFar != "true" && *infiniteFar != "false")) return false;
      const ViewpointClipRange range{floatAttribute(*tag, "NearPlane", missingNumber),
                                     floatAttribute(*tag, "FarPlane", missingNumber),
                                     *infiniteFar == "true"};
      if (!std::isfinite(range.nearPlane) || !std::isfinite(range.farPlane) ||
          range.nearPlane < 0.0f || range.farPlane <= range.nearPlane ||
          (projection.orthographic ? range.infiniteFar : range.nearPlane == 0.0f))
        return false;
      projection.clipRange = range;
    }
    projection.fixedAspect = boolAttribute(*tag, "FixedAspect", false);
    snapshot.projection = projection;
  }
  if (const auto tag = openTag(body, "SelectionState")) {
    snapshot.selectedMeshNode = uintAttribute(*tag, "MeshNode", kInvalidIndex);
    snapshot.selectedBimObjectIndex = uintAttribute(*tag, "BimObjectIndex", kInvalidIndex);
    snapshot.selectedBimGuid = stringAttribute(*tag, "BimGuid");
    snapshot.selectedBimType = stringAttribute(*tag, "BimType");
    snapshot.selectedBimSourceId = stringAttribute(*tag, "BimSourceId");
    snapshot.bimModelPath = stringAttribute(*tag, "BimModelPath");
  }
  if (const auto selections = tagBody(body, "AdditionalBimSelections")) {
    snapshot.additionalBimSelections.clear();
    for (const auto& component : elements(*selections, "Component"))
      snapshot.additionalBimSelections.push_back(readComponent(component));
  }
  for (const auto& element : elements(body, "BimModelSource")) {
    auto hash = stringAttribute(element.tag, "Sha256");
    const auto size = stringAttribute(element.tag, "ByteSize");
    if (hash.size() != 64 || !std::ranges::all_of(hash, isHexDigit) || size.empty())
      return false;
    uint64_t byteSize = 0;
    const auto end = size.data() + size.size();
    const auto result = std::from_chars(size.data(), end, byteSize);
    if (result.ec != std::errc{} || result.ptr != end) return false;
    snapshot.bimModelSourceFingerprints.push_back({std::move(hash), byteSize});
  }
  if (const auto presentation = tagBody(body, "ViewpointPresentation")) {
    snapshot.presentation = readPresentation(*presentation);
    if (!snapshot.presentation) return false;
  }
  if (const auto tag = openTag(body, "BimFilter")) readFilter(*tag, snapshot.bimFilter);
  if (const auto tag = openTag(body, "PhaseTimeline")) readPhaseTimeline(*tag, snapshot.phaseTimeline);
  return true;
}

std::optional<std::string> readTextFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return std::nullopt;
  }
  try {
    return std::string((std::istreambuf_iterator<char>(file)),
                       std::istreambuf_iterator<char>());
  } catch (const std::ios_base::failure&) {
    return std::nullopt;
  }
}

bool safeRelativePath(const std::filesystem::path& path) {
  if (path.empty() || path.is_absolute()) {
    return false;
  }
  for (const std::filesystem::path& part : path) {
    if (part == "..") {
      return false;
    }
  }
  return true;
}

std::string defaultViewpointFile(size_t index) {
  std::ostringstream stream;
  stream << "viewpoint-" << std::setfill('0') << std::setw(4)
         << (index + 1u) << ".bcfv";
  return stream.str();
}

BcfViewpointMarkup mergedViewpointMarkup(const BcfViewpointMarkup& markup,
                                         const BcfViewpointMarkup& fallback,
                                         size_t index) {
  BcfViewpointMarkup result = markup;
  if (result.guid.empty()) {
    result.guid = fallback.guid.empty()
                      ? "viewpoint-" + std::to_string(index + 1u)
                      : fallback.guid;
  }
  if (result.viewpointFile.empty()) {
    result.viewpointFile =
        fallback.viewpointFile.empty() ? defaultViewpointFile(index)
                                       : fallback.viewpointFile;
  }
  if (result.snapshotFile.empty()) {
    result.snapshotFile = fallback.snapshotFile;
  }
  if (result.pins.empty()) {
    result.pins = fallback.pins;
  }
  if (result.lines.empty()) {
    result.lines = fallback.lines;
  }
  return result;
}

std::optional<std::string> archiveRelativePath(std::string_view path) {
  std::string value(path);
  std::replace(value.begin(), value.end(), '\\', '/');
  if (value.empty() || value.front() == '/' ||
      value.find(':') != std::string::npos ||
      std::any_of(value.begin(), value.end(), [](unsigned char c) {
        return c < 0x20u || c == 0x7fu;
      })) {
    return std::nullopt;
  }

  size_t begin = 0;
  while (begin <= value.size()) {
    const size_t end = value.find('/', begin);
    const std::string_view part =
        end == std::string::npos
            ? std::string_view(value).substr(begin)
            : std::string_view(value).substr(begin, end - begin);
    if (part.empty() || part == "." || part == "..") {
      return std::nullopt;
    }
    if (end == std::string::npos) {
      break;
    }
    begin = end + 1u;
  }

  return value;
}

std::string archiveEntryKey(std::string_view name) {
  std::string key(name);
  for (char& c : key) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return key;
}

std::string archiveTopicFolderName(std::string_view topicGuid) {
  return bcfUuid(topicGuid, "topic:" + std::string(topicGuid));
}

std::string archiveJoin(std::string_view folder, std::string_view relativePath) {
  if (folder.empty()) {
    return std::string(relativePath);
  }
  return std::string(folder) + "/" + std::string(relativePath);
}

BcfMarkup normalizedTopicMarkup(const BcfTopicFolder& topic, bool project) {
  BcfMarkup markup = topic.markup;
  const size_t viewpointCount =
      std::max(markup.viewpoints.size(), topic.viewpoints.size());
  markup.viewpoints.resize(viewpointCount);
  for (size_t i = 0; i < viewpointCount; ++i) {
    const BcfViewpointMarkup& fallback =
        i < topic.viewpoints.size() ? topic.viewpoints[i].markup
                                    : BcfViewpointMarkup{};
    BcfViewpointMarkup& viewpoint = markup.viewpoints[i];
    const bool hasCamera =
        i < topic.viewpoints.size() && topic.viewpoints[i].snapshot;
    const bool hasReference =
        !viewpoint.viewpointFile.empty() || !fallback.viewpointFile.empty();
    viewpoint = mergedViewpointMarkup(viewpoint, fallback, i);
    if (project && !hasCamera && !hasReference) {
      viewpoint.viewpointFile.clear();
    }
    if (const auto path = archiveRelativePath(viewpoint.viewpointFile)) {
      viewpoint.viewpointFile = *path;
    }
    if (const auto path = archiveRelativePath(viewpoint.snapshotFile)) {
      viewpoint.snapshotFile = *path;
    }
  }
  ensurePinGuids(markup);
  return markup;
}

struct StandardTopicMarkup {
  std::string xml;
  std::vector<std::string> viewpointGuids;
};

std::string standardViewpointGuid(const BcfMarkup& markup, size_t index) {
  const std::string& guid = markup.viewpoints[index].guid;
  return bcfUuid(guid, archiveTopicFolderName(markup.topic.guid) +
                          "/viewpoint/" + std::to_string(index) + "/" + guid);
}

StandardTopicMarkup exportStandardMarkup(const BcfMarkup& markup) {
  const std::string topicGuid = archiveTopicFolderName(markup.topic.guid);
  const std::string creationDate = markup.topic.creationDate.empty()
      ? std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()))
      : markup.topic.creationDate;
  const std::string creationAuthor = trim(markup.topic.creationAuthor).empty()
      ? "Container" : markup.topic.creationAuthor;
  StandardTopicMarkup result;
  result.viewpointGuids.reserve(markup.viewpoints.size());
  std::unordered_map<std::string, std::string_view> viewpointIds;
  for (size_t i = 0; i < markup.viewpoints.size(); ++i) {
    const auto& viewpoint = markup.viewpoints[i];
    result.viewpointGuids.push_back(standardViewpointGuid(markup, i));
    if (!viewpoint.guid.empty()) viewpointIds.try_emplace(viewpoint.guid, result.viewpointGuids.back());
  }

  std::ostringstream stream;
  stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Markup>\n  <Topic";
  writeAttribute(stream, "Guid", topicGuid);
  writeAttribute(stream, "TopicType", trim(markup.topic.type).empty() ? "Issue" : markup.topic.type);
  writeAttribute(stream, "TopicStatus", trim(markup.topic.status).empty() ? "Open" : markup.topic.status);
  stream << ">\n";
  writeTextElement(stream, "Title", trim(markup.topic.title).empty() ? "BIM issue" : markup.topic.title, 4);
  if (!trim(markup.topic.priority).empty()) writeTextElement(stream, "Priority", markup.topic.priority, 4);
  if (std::ranges::any_of(markup.topic.labels, [](const auto& value) { return !trim(value).empty(); })) {
    stream << "    <Labels>\n";
    for (const auto& label : markup.topic.labels) {
      if (!trim(label).empty()) writeTextElement(stream, "Label", label, 6);
    }
    stream << "    </Labels>\n";
  }
  writeTextElement(stream, "CreationDate", creationDate, 4);
  writeTextElement(stream, "CreationAuthor", creationAuthor, 4);
  if (!markup.comments.empty()) {
    stream << "    <Comments>\n";
    for (size_t i = 0; i < markup.comments.size(); ++i) {
      const auto& comment = markup.comments[i];
      stream << "      <Comment";
      writeAttribute(stream, "Guid", bcfUuid(comment.guid,
          topicGuid + "/comment/" + std::to_string(i) + "/" + comment.guid));
      stream << ">\n";
      writeTextElement(stream, "Date", comment.date.empty() ? creationDate : comment.date, 8);
      writeTextElement(stream, "Author", trim(comment.author).empty() ? creationAuthor : comment.author, 8);
      if (!trim(comment.text).empty()) writeTextElement(stream, "Comment", comment.text, 8);
      if (const auto viewpoint = viewpointIds.find(comment.viewpointGuid); viewpoint != viewpointIds.end()) {
        stream << "        <Viewpoint";
        writeAttribute(stream, "Guid", viewpoint->second);
        stream << "/>\n";
      }
      stream << "      </Comment>\n";
    }
    stream << "    </Comments>\n";
  }
  if (!markup.viewpoints.empty()) {
    stream << "    <Viewpoints>\n";
    for (size_t i = 0; i < markup.viewpoints.size(); ++i) {
      const auto& viewpoint = markup.viewpoints[i];
      stream << "      <ViewPoint";
      writeAttribute(stream, "Guid", result.viewpointGuids[i]);
      stream << ">\n";
      if (!viewpoint.viewpointFile.empty()) writeTextElement(stream, "Viewpoint", viewpoint.viewpointFile, 8);
      if (!viewpoint.snapshotFile.empty()) writeTextElement(stream, "Snapshot", viewpoint.snapshotFile, 8);
      stream << "      </ViewPoint>\n";
    }
    stream << "    </Viewpoints>\n";
  }
  stream << "  </Topic>\n</Markup>\n";
  result.xml = std::move(stream).str();
  return result;
}

std::string exportTopicSidecar(std::string_view standard, const BcfMarkup& native) {
  const std::string legacyMarkup = ExportMarkup(native);
  const size_t root = legacyMarkup.find("<Markup>");
  return "<ContainerTopic Version=\"1\" MarkupSha256=\"" + textDigest(standard) +
         "\">\n" + legacyMarkup.substr(root) + "</ContainerTopic>\n";
}

std::optional<BcfMarkup> importTopicMarkup(std::string_view standard, std::string_view sidecar) {
  if (const auto tag = openTag(sidecar, "ContainerTopic")) {
    if (stringAttribute(*tag, "Version") == "1" &&
        stringAttribute(*tag, "MarkupSha256") == textDigest(standard)) {
      if (auto native = ImportMarkup(sidecar)) return native;
    }
  }
  return ImportMarkup(standard);
}

void archiveError(std::string* error, std::string message) {
  if (error) {
    *error = std::move(message);
  }
}

bool addArchiveEntry(mz_zip_archive& zip, const std::string& name,
                     std::string_view data, std::string* error) {
  if (!mz_zip_writer_add_mem(&zip, name.c_str(), data.data(), data.size(),
                             MZ_BEST_COMPRESSION)) {
    archiveError(error, "Cannot write archive entry '" + name + "'.");
    return false;
  }
  return true;
}

bool writeArchiveTopic(mz_zip_archive& zip, const BcfTopicFolder& topic,
                       std::string_view folder, bool project,
                       bool preserveSourceMarkup, std::string* error) {
  BcfMarkup markup = normalizedTopicMarkup(topic, project);
  const std::string markupName = archiveJoin(folder, "markup.bcf");
  std::unordered_map<std::string, std::optional<std::string_view>> files;
  files.emplace("markup.bcf", std::nullopt);
  files.emplace(kTopicSidecarName, std::nullopt);
  for (size_t i = 0; i < markup.viewpoints.size(); ++i) {
    BcfViewpointMarkup& viewpoint = markup.viewpoints[i];
    const BcfTopicViewpoint* entry =
        i < topic.viewpoints.size() ? &topic.viewpoints[i] : nullptr;

    if (!viewpoint.viewpointFile.empty()) {
      const auto relativePath = archiveRelativePath(viewpoint.viewpointFile);
      if (!relativePath) {
        archiveError(error, markupName + ": invalid viewpoint path '" +
                                viewpoint.viewpointFile + "'.");
        return false;
      }
      viewpoint.viewpointFile = *relativePath;
      if (entry && entry->snapshot) {
        if (!files.try_emplace(archiveEntryKey(*relativePath)).second) {
          archiveError(error, markupName + ": duplicate archive entry '" +
                                  *relativePath + "'.");
          return false;
        }
        const auto generated = preserveSourceMarkup
            ? exportViewpointFiles(*entry->snapshot, viewpoint)
            : exportViewpointFiles(*entry->snapshot, viewpoint, standardViewpointGuid(markup, i));
        std::string_view data = generated.visualization;
        std::string_view sidecar = generated.sidecar;
        if (preserveSourceMarkup && i < topic.archiveSource->viewpoints.size()) {
          const auto& source = topic.archiveSource->viewpoints[i];
          if (source.canonicalXml == generated.visualization &&
              source.canonicalSidecar == generated.sidecar) {
            data = source.xml;
            sidecar = source.sidecar;
          }
        }
        if (data.empty()) {
          archiveError(error, markupName + ": cannot represent the viewpoint in '" +
                                  *relativePath + "'.");
          return false;
        }
        if (!addArchiveEntry(zip, archiveJoin(folder, *relativePath), data, error)) {
          return false;
        }
        if (!sidecar.empty()) {
          const std::string sidecarPath = *relativePath + std::string(kViewpointSidecarSuffix);
          if (!files.try_emplace(archiveEntryKey(sidecarPath)).second) {
            archiveError(error, markupName + ": duplicate archive entry '" + sidecarPath + "'.");
            return false;
          }
          if (!addArchiveEntry(zip, archiveJoin(folder, sidecarPath), sidecar, error))
            return false;
        }
      } else if (project) {
        archiveError(error, markupName + ": missing viewpoint data for '" +
                                *relativePath + "'.");
        return false;
      }
    }

    const bool hasImage = entry && entry->snapshotImage;
    if (viewpoint.snapshotFile.empty() && !hasImage) {
      continue;
    }
    if (!hasImage && !project) {
      continue;
    }
    const auto relativePath = archiveRelativePath(viewpoint.snapshotFile);
    if (!relativePath) {
      archiveError(error, markupName + ": invalid snapshot path '" +
                              viewpoint.snapshotFile + "'.");
      return false;
    }
    viewpoint.snapshotFile = *relativePath;
    if (!hasImage || entry->snapshotImage->empty()) {
      archiveError(error, markupName + ": missing snapshot data for '" +
                              *relativePath + "'.");
      return false;
    }
    const std::string_view image = *entry->snapshotImage;
    const auto [file, inserted] =
        files.try_emplace(archiveEntryKey(*relativePath), image);
    if (!inserted) {
      if (file->second != image) {
        archiveError(error, markupName + ": duplicate archive entry '" +
                                *relativePath + "'.");
        return false;
      }
      continue;
    }
    if (!addArchiveEntry(zip, archiveJoin(folder, *relativePath), image, error)) {
      return false;
    }
  }

  if (preserveSourceMarkup) {
    return addArchiveEntry(zip, markupName, topic.archiveSource->markupXml, error) &&
           (topic.archiveSource->markupSidecar.empty() ||
            addArchiveEntry(zip, archiveJoin(folder, kTopicSidecarName),
                            topic.archiveSource->markupSidecar, error));
  }
  const auto standard = exportStandardMarkup(markup);
  return addArchiveEntry(zip, markupName, standard.xml, error) &&
         addArchiveEntry(zip, archiveJoin(folder, kTopicSidecarName),
                         exportTopicSidecar(standard.xml, markup), error);
}

std::optional<std::string> extractArchiveText(mz_zip_archive& zip,
                                              mz_uint fileIndex) {
  size_t size = 0u;
  const std::unique_ptr<void, decltype(&mz_free)> data(
      mz_zip_reader_extract_to_heap(&zip, fileIndex, &size, 0), mz_free);
  if (!data) {
    return std::nullopt;
  }
  return std::string(static_cast<const char*>(data.get()), size);
}

struct BcfArchiveIndex {
  std::unordered_map<std::string, mz_uint> files;
  std::vector<std::string> markups;
};

std::optional<std::string> zipEntryName(mz_zip_archive& zip, mz_uint index,
                                       std::string* error) {
  const mz_uint size = mz_zip_reader_get_filename(&zip, index, nullptr, 0);
  std::string name(size, '\0');
  if (size == 0 ||
      mz_zip_reader_get_filename(&zip, index, name.data(), size) != size) {
    archiveError(error, "Cannot read a ZIP entry name.");
    return std::nullopt;
  }
  name.pop_back();
  auto path = archiveRelativePath(name);
  if (!path) archiveError(error, "Invalid ZIP entry path '" + name + "'.");
  return path;
}

std::optional<BcfArchiveIndex> indexBcfArchive(mz_zip_archive& zip,
                                               std::string* error) {
  BcfArchiveIndex index;
  const mz_uint entryCount = mz_zip_reader_get_num_files(&zip);
  index.files.reserve(entryCount);
  for (mz_uint i = 0; i < entryCount; ++i) {
    if (mz_zip_reader_is_file_a_directory(&zip, i)) {
      continue;
    }
    const auto path = zipEntryName(zip, i, error);
    if (!path) return std::nullopt;
    const std::string key = archiveEntryKey(*path);
    if (!index.files.try_emplace(key, i).second) {
      archiveError(error, "Duplicate ZIP entry '" + *path + "'.");
      return std::nullopt;
    }
    if (key == "markup.bcf" || key.ends_with("/markup.bcf")) {
      index.markups.push_back(*path);
    }
  }
  return index;
}

std::string_view archiveParentFolder(std::string_view name) {
  const size_t slash = name.rfind('/');
  return slash == std::string_view::npos ? std::string_view{}
                                         : name.substr(0, slash);
}

std::shared_ptr<const BcfArchiveSource> readArchiveSource(
    mz_zip_archive& zip, const BcfArchiveIndex& index) {
  const auto versionFile = index.files.find("bcf.version");
  if (versionFile == index.files.end()) {
    return {};
  }
  auto versionXml = extractArchiveText(zip, versionFile->second);
  const auto versionTag = versionXml ? openTag(*versionXml, "Version") : std::nullopt;
  const auto version = versionTag ? attribute(*versionTag, "VersionId") : std::nullopt;
  if (version != "2.1" && version != "3.0") {
    return {};
  }

  auto source = std::make_shared<BcfArchiveSource>();
  source->rootFiles.emplace_back("bcf.version", std::move(*versionXml));
  for (const std::string_view name : {"project.bcfp", "extensions.xml", "extensions.xsd"}) {
    const auto file = index.files.find(std::string(name));
    if (file != index.files.end()) {
      if (auto data = extractArchiveText(zip, file->second)) {
        source->rootFiles.emplace_back(name, std::move(*data));
      } else {
        return {};
      }
    }
  }
  return source;
}

bool archiveTopicIsUnchanged(const BcfTopicFolder& topic) {
  const auto& source = topic.archiveSource;
  if (!source || !source->archive ||
      source->viewpoints.size() != topic.viewpoints.size()) {
    return false;
  }
  const BcfMarkup markup = normalizedTopicMarkup(topic, true);
  if (ExportMarkup(markup) != source->canonicalMarkupXml) {
    return false;
  }
  for (size_t i = 0; i < topic.viewpoints.size(); ++i) {
    const auto& viewpoint = topic.viewpoints[i];
    const auto& original = source->viewpoints[i];
    if (viewpoint.snapshot) {
      const auto files = exportViewpointFiles(*viewpoint.snapshot, markup.viewpoints[i]);
      if (files.visualization != original.canonicalXml || files.sidecar != original.canonicalSidecar) {
        return false;
      }
    } else if (!original.xml.empty()) {
      return false;
    }
  }
  return true;
}

std::optional<std::string> readArchiveReference(
    mz_zip_archive& zip, const BcfArchiveIndex& index,
    std::string_view markupName, const std::string& path,
    std::string_view kind, std::string* error) {
  const auto relativePath = archiveRelativePath(path);
  const std::string prefix = std::string(markupName) + ": ";
  if (!relativePath) {
    archiveError(error, prefix + "invalid " + std::string(kind) +
                            " path '" + path + "'.");
    return std::nullopt;
  }
  const std::string name =
      archiveJoin(archiveParentFolder(markupName), *relativePath);
  const auto file = index.files.find(archiveEntryKey(name));
  if (file == index.files.end()) {
    archiveError(error, prefix + "missing " + std::string(kind) +
                            " file '" + path + "'.");
    return std::nullopt;
  }
  auto data = extractArchiveText(zip, file->second);
  if (!data || data->empty()) {
    archiveError(error, prefix + "cannot read " + std::string(kind) +
                            " file '" + path + "'.");
    return std::nullopt;
  }
  return data;
}

std::optional<BcfTopicFolder> readArchiveTopic(
    mz_zip_archive& zip, const BcfArchiveIndex& index,
    const std::string& markupName,
    const std::shared_ptr<const BcfArchiveSource>& archive, bool project,
    std::string* error) {
  auto markupText =
      extractArchiveText(zip, index.files.at(archiveEntryKey(markupName)));
  std::optional<std::string> markupSidecar;
  const std::string markupSidecarName = archiveJoin(archiveParentFolder(markupName), kTopicSidecarName);
  if (const auto file = index.files.find(archiveEntryKey(markupSidecarName)); file != index.files.end())
    markupSidecar = extractArchiveText(zip, file->second);
  auto markup = markupText
      ? importTopicMarkup(*markupText, markupSidecar ? *markupSidecar : std::string_view{})
      : std::nullopt;
  if (!markup) {
    archiveError(error, markupName + ": cannot read BCF topic markup.");
    return std::nullopt;
  }

  BcfTopicFolder topic{};
  std::shared_ptr<BcfArchiveTopicSource> source;
  if (project) {
    source = std::make_shared<BcfArchiveTopicSource>();
    source->archive = archive;
    source->folder = archiveParentFolder(markupName);
    if (archive) {
      source->markupXml = std::move(*markupText);
      source->markupSidecar = markupSidecar ? std::move(*markupSidecar) : std::string{};
    }
    source->viewpoints.resize(markup->viewpoints.size());
  }
  topic.markup = std::move(*markup);
  topic.viewpoints.reserve(topic.markup.viewpoints.size());
  for (BcfViewpointMarkup& viewpoint : topic.markup.viewpoints) {
    BcfTopicViewpoint entry{.markup = viewpoint};
    if (!viewpoint.viewpointFile.empty()) {
      auto text = readArchiveReference(
          zip, index, markupName, viewpoint.viewpointFile, "viewpoint", error);
      if (text) {
        std::optional<std::string> sidecar;
        if (const auto relativePath = archiveRelativePath(viewpoint.viewpointFile)) {
          const std::string name = archiveJoin(archiveParentFolder(markupName),
              *relativePath + std::string(kViewpointSidecarSuffix));
          if (const auto file = index.files.find(archiveEntryKey(name)); file != index.files.end())
            sidecar = extractArchiveText(zip, file->second);
        }
        if (auto imported = importViewpointFiles(*text, sidecar ? *sidecar : std::string_view{},
                                                 topic.markup.topic.guid)) {
          entry.snapshot = std::move(imported->snapshot);
          entry.markup = mergedViewpointMarkup(viewpoint, imported->markup,
                                               topic.viewpoints.size());
          entry.markup.snapshotFile = viewpoint.snapshotFile;
        }
        if (project && !entry.snapshot) {
          archiveError(error, markupName + ": cannot parse viewpoint file '" +
                                  viewpoint.viewpointFile + "'.");
          return std::nullopt;
        }
        if (source) {
          auto& original = source->viewpoints[topic.viewpoints.size()];
          original.xml = std::move(*text);
          original.sidecar = sidecar ? std::move(*sidecar) : std::string{};
        }
      } else if (project) {
        return std::nullopt;
      }
    }
    if (!viewpoint.snapshotFile.empty()) {
      entry.snapshotImage = readArchiveReference(
          zip, index, markupName, viewpoint.snapshotFile, "snapshot", error);
      if (project && !entry.snapshotImage) {
        return std::nullopt;
      }
    }
    viewpoint = entry.markup;
    topic.viewpoints.push_back(std::move(entry));
  }
  if (source) {
    const BcfMarkup canonical = normalizedTopicMarkup(topic, true);
    if (archive) {
      source->canonicalMarkupXml = ExportMarkup(canonical);
    }
    for (size_t i = 0; i < topic.viewpoints.size(); ++i) {
      if (topic.viewpoints[i].snapshot) {
        auto files = exportViewpointFiles(*topic.viewpoints[i].snapshot, canonical.viewpoints[i]);
        source->viewpoints[i].canonicalXml = std::move(files.visualization);
        source->viewpoints[i].canonicalSidecar = std::move(files.sidecar);
      }
    }
    topic.archiveSource = std::move(source);
  }
  return topic;
}

}  // namespace

std::string StablePinGuid(std::string_view ifcGuid, std::string_view sourceId,
                          std::string_view topicGuid) {
  if (ifcGuid.empty() && sourceId.empty() && topicGuid.empty()) {
    return {};
  }

  constexpr uint64_t kFnvOffset = 14695981039346656037ull;
  uint64_t hash = appendFnv1a(kFnvOffset, "topic:");
  hash = appendFnv1a(hash, topicGuid);
  hash = appendFnv1a(hash, "\nifc:");
  hash = appendFnv1a(hash, ifcGuid);
  hash = appendFnv1a(hash, "\nsource:");
  hash = appendFnv1a(hash, sourceId);
  return "container-pin-" + hex64(hash);
}

namespace {

std::string exportStandardVisualization(const ViewpointSnapshotState& snapshot,
                                        const BcfViewpointMarkup& markup,
                                        std::string_view standardGuid = {}) {
  if (snapshot.presentation &&
      ((snapshot.presentation->boxClip.enabled && snapshot.presentation->boxClip.invert) ||
       ((snapshot.presentation->sectionPlane.enabled || snapshot.presentation->boxClip.enabled) &&
        (!snapshot.clippingPlanes || snapshot.clippingPlanes->empty()))))
    return {};

  const double scale = snapshot.standardMetricCoordinates ? 1.0 : snapshot.metresPerRendererUnit;
  const glm::dvec3 position = toBcfAxes(glm::dvec3(snapshot.camera.position) * scale);
  const auto basis = snapshot.cameraBasis ? normalizedCameraBasis(glm::dvec3(snapshot.cameraBasis->direction),
                                                                  glm::dvec3(snapshot.cameraBasis->up))
                                         : std::nullopt;
  if (snapshot.cameraBasis && !basis) return {};
  const auto direction = basis ? basis->direction : cameraDirection(snapshot.camera);
  const auto up = basis ? basis->up : cameraUp(direction);
  const auto projection = snapshot.projection.value_or(ViewpointProjectionState{});
  const double viewHeight = projection.orthographicViewHeight * scale;
  if (!std::isfinite(scale) || scale <= 0.0 || !finiteVector(position) ||
      !finiteVector(snapshot.camera.rotationDegrees) ||
      !std::isfinite(projection.aspectRatio) || projection.aspectRatio <= 0.0f ||
      (projection.orthographic ? !std::isfinite(viewHeight) || viewHeight <= 0.0
                              : !std::isfinite(projection.verticalFieldOfViewDegrees) ||
                                    projection.verticalFieldOfViewDegrees <= 0.0f ||
                                    projection.verticalFieldOfViewDegrees >= 180.0f))
    return {};

  std::ostringstream body;
  body << "  <Components>\n";
  body << "    <Selection>\n";
  writeComponent(body, snapshot.selectedBimGuid, snapshot.selectedBimSourceId, 6, true);
  for (const auto& component : snapshot.additionalBimSelections)
    writeComponent(body, component.guid, component.sourceId, 6, true);
  body << "    </Selection>\n";
  if (snapshot.visibility)
    writeComponentVisibility(body, "Visibility", *snapshot.visibility, 4, true);
  else
    body << "    <Visibility DefaultVisibility=\"true\"/>\n";
  body << "  </Components>\n";

  const std::string_view cameraTag =
      projection.orthographic ? "OrthogonalCamera" : "PerspectiveCamera";
  body << "  <" << cameraTag << ">\n";
  writeVector(body, "CameraViewPoint", position, 4);
  writeVector(body, "CameraDirection", toBcfAxes(direction), 4);
  writeVector(body, "CameraUpVector", toBcfAxes(up), 4);
  if (projection.orthographic) {
    body << "    <ViewToWorldScale>" << scalar(viewHeight)
         << "</ViewToWorldScale>\n";
  } else {
    body << "    <FieldOfView>" << scalar(projection.verticalFieldOfViewDegrees)
         << "</FieldOfView>\n";
  }
  body << "    <AspectRatio>" << scalar(projection.aspectRatio) << "</AspectRatio>\n";
  body << "  </" << cameraTag << ">\n";

  if (!markup.lines.empty()) {
    body << "  <Lines>\n";
    for (const auto& line : markup.lines) {
      const glm::dvec3 start = toBcfAxes(glm::dvec3(line.start) * scale);
      const glm::dvec3 end = toBcfAxes(glm::dvec3(line.end) * scale);
      if (!finiteVector(start) || !finiteVector(end)) continue;
      body << "    <Line>\n";
      writeVector(body, "StartPoint", start, 6);
      writeVector(body, "EndPoint", end, 6);
      body << "    </Line>\n";
    }
    body << "  </Lines>\n";
  }
  if (snapshot.clippingPlanes && !snapshot.clippingPlanes->empty()) {
    body << "  <ClippingPlanes>\n";
    for (const auto& plane : *snapshot.clippingPlanes) {
      const double length = std::hypot(plane.x, plane.y, plane.z);
      if (!std::isfinite(length) || length <= 0.0 || !std::isfinite(plane.w))
        return {};
      const glm::dvec3 inward = glm::dvec3(plane) / length;
      const glm::dvec3 location = toBcfAxes(inward * (-plane.w / length * scale));
      if (!finiteVector(location)) return {};
      body << "    <ClippingPlane>\n";
      writeVector(body, "Location", location, 6);
      writeVector(body, "Direction", -toBcfAxes(inward), 6);
      body << "    </ClippingPlane>\n";
    }
    body << "  </ClippingPlanes>\n";
  }

  const std::string payload = std::move(body).str();
  const std::string guid = standardGuid.empty()
      ? bcfUuid(markup.guid, markup.guid + "\n" + payload) : std::string(standardGuid);
  return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
         "<VisualizationInfo Guid=\"" + guid + "\">\n" + payload +
         "</VisualizationInfo>\n";
}

ViewpointFiles exportViewpointFiles(const ViewpointSnapshotState& snapshot,
                                    const BcfViewpointMarkup& markup,
                                    std::string_view standardGuid) {
  ViewpointFiles files{.visualization = exportStandardVisualization(snapshot, markup, standardGuid)};
  if (!files.visualization.empty()) {
    std::ostringstream sidecar;
    sidecar << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            << "<ContainerViewpoint Version=\"1\" VisualizationSha256=\""
            << textDigest(files.visualization) << "\">\n";
    writeNativeSnapshot(sidecar, snapshot);
    if (hasContainerMarkup(markup)) writeContainerMarkup(sidecar, markup, 2);
    sidecar << "</ContainerViewpoint>\n";
    files.sidecar = std::move(sidecar).str();
  }
  return files;
}

}  // namespace

std::string ExportVisualizationInfo(const ViewpointSnapshotState& snapshot) {
  return ExportVisualizationInfo(snapshot, BcfViewpointMarkup{});
}

std::string ExportVisualizationInfo(const ViewpointSnapshotState& snapshot,
                                    const BcfViewpointMarkup& markup) {
  return exportStandardVisualization(snapshot, markup);
}

std::string ExportNativeViewpoint(const ViewpointSnapshotState& snapshot) {
  std::ostringstream xml;
  xml << "<VisualizationInfo>\n";
  writeNativeSnapshot(xml, snapshot);
  xml << "</VisualizationInfo>\n";
  return std::move(xml).str();
}

std::optional<ViewpointSnapshotState> ImportVisualizationInfo(
    std::string_view xml) {
  const auto visualization = tagBody(xml, "VisualizationInfo");
  if (!visualization) return std::nullopt;

  ViewpointSnapshotState snapshot;
  if (!readClippingPlanes(*visualization, snapshot)) return std::nullopt;
  snapshot.visibility = readComponentVisibility(*visualization, "Visibility");
  if (const auto native = tagBody(*visualization, "ContainerSnapshot")) {
    if (!openTag(*visualization, "ClippingPlanes")) snapshot.clippingPlanes.reset();
    const auto nativeTag = openTag(*visualization, "ContainerSnapshot");
    if (!readNativeSnapshot(*native, *nativeTag, snapshot, false)) return std::nullopt;
  } else if (!readStandardCamera(*visualization, snapshot)) {
    return std::nullopt;
  }
  readStandardComponentSelection(*visualization, snapshot);
  return snapshot;
}

std::optional<BcfViewpointMarkup> ImportVisualizationInfoMarkup(
    std::string_view xml) {
  return ImportVisualizationInfoMarkup(xml, std::string_view{});
}

namespace {

std::optional<BcfViewpointMarkup> readContainerViewpointMarkup(
    std::string_view xml, std::string_view topicGuid) {
  const auto markupTag = openTag(xml, "ContainerMarkup");
  if (!markupTag) {
    return std::nullopt;
  }

  const auto markupBody = tagBody(xml, "ContainerMarkup");
  BcfViewpointMarkup markup = readViewpointMarkup(
      *markupTag, markupBody ? *markupBody : std::string_view{});
  for (BcfPin& pin : markup.pins) {
    if (pin.guid.empty()) {
      pin.guid = StablePinGuid(pin.ifcGuid, pin.sourceId, topicGuid);
    }
  }
  return markup;
}

std::optional<BcfVisualizationInfo> importViewpointFiles(
    std::string_view visualization, std::string_view sidecar,
    std::string_view topicGuid) {
  auto snapshot = ImportVisualizationInfo(visualization);
  if (!snapshot) return std::nullopt;
  auto markup = ImportVisualizationInfoMarkup(visualization, topicGuid);
  // The standards document remains authoritative if an independent viewer
  // changed it, or if publishing one of the two files was interrupted.
  if (const auto tag = openTag(sidecar, "ContainerViewpoint")) {
    if (stringAttribute(*tag, "Version") == "1" &&
        stringAttribute(*tag, "VisualizationSha256") == textDigest(visualization)) {
      const auto sidecarBody = tagBody(sidecar, "ContainerViewpoint");
      if (sidecarBody) {
        const auto payload = tagBody(*sidecarBody, "ContainerSnapshot");
        if (payload) {
          auto native = *snapshot;
          const auto metadataTag = openTag(*sidecarBody, "ContainerSnapshot");
          if (readNativeSnapshot(*payload, *metadataTag, native, true)) {
            snapshot = std::move(native);
            if (auto nativeMarkup = readContainerViewpointMarkup(*sidecarBody, topicGuid))
              markup = std::move(nativeMarkup);
          }
        }
      }
    }
  }
  return BcfVisualizationInfo{std::move(*snapshot), markup.value_or(BcfViewpointMarkup{})};
}

std::filesystem::path viewpointSidecarPath(std::filesystem::path path) {
  path += kViewpointSidecarSuffix;
  return path;
}

bool savePairedXml(const std::filesystem::path& path, std::string_view xml,
                   const std::filesystem::path& sidecarPath, std::string_view sidecar) {
  if (xml.empty()) return false;
  static std::mutex publicationMutex;
  const std::lock_guard lock(publicationMutex);
  std::error_code stateError;
  const bool hadSidecar = std::filesystem::exists(sidecarPath, stateError);
  const auto previousSidecar = hadSidecar ? readTextFile(sidecarPath) : std::nullopt;
  bool publishedSidecar = false;
  try {
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
    container::util::writeFileAtomically(sidecarPath, sidecar);
    publishedSidecar = true;
    container::util::writeFileAtomically(path, xml);
  } catch (const std::runtime_error&) {
    if (publishedSidecar) {
      const auto current = readTextFile(sidecarPath);
      if (current && *current == sidecar) {
        try {
          if (previousSidecar) {
            container::util::writeFileAtomically(sidecarPath, *previousSidecar);
          } else if (!hadSidecar && !stateError) {
            std::filesystem::remove(sidecarPath);
          }
        } catch (const std::runtime_error&) {
          // The unchanged standard XML still rejects an unmatched companion.
        }
      }
    }
    return false;
  }
  return true;
}

}  // namespace

std::optional<BcfViewpointMarkup> ImportVisualizationInfoMarkup(
    std::string_view xml, std::string_view topicGuid) {
  if (const auto visualization = tagBody(xml, "VisualizationInfo"))
    return readContainerViewpointMarkup(*visualization, topicGuid);
  return std::nullopt;
}

bool SaveVisualizationInfo(const ViewpointSnapshotState& snapshot,
                           const std::filesystem::path& path) {
  return SaveVisualizationInfo(snapshot, BcfViewpointMarkup{}, path);
}

bool SaveVisualizationInfo(const ViewpointSnapshotState& snapshot,
                           const BcfViewpointMarkup& markup,
                           const std::filesystem::path& path) {
  const auto files = exportViewpointFiles(snapshot, markup);
  return savePairedXml(path, files.visualization, viewpointSidecarPath(path), files.sidecar);
}

std::optional<ViewpointSnapshotState> LoadVisualizationInfo(
    const std::filesystem::path& path) {
  auto viewpoint = LoadVisualizationInfoWithMarkup(path);
  return viewpoint ? std::optional(std::move(viewpoint->snapshot)) : std::nullopt;
}

std::optional<BcfVisualizationInfo> LoadVisualizationInfoWithMarkup(
    const std::filesystem::path& path) {
  const auto xml = readTextFile(path);
  if (!xml) {
    return std::nullopt;
  }
  const auto sidecar = readTextFile(viewpointSidecarPath(path));
  return importViewpointFiles(*xml, sidecar ? *sidecar : std::string_view{});
}

std::string ExportMarkup(const BcfMarkup& markup) {
  std::ostringstream stream;
  stream << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
  stream << "<Markup>\n";
  stream << "  <Topic";
  writeOptionalAttribute(stream, "Guid", markup.topic.guid);
  writeOptionalAttribute(stream, "TopicType", markup.topic.type);
  writeOptionalAttribute(stream, "TopicStatus", markup.topic.status);
  stream << ">\n";
  writeTextElement(stream, "Title", markup.topic.title, 4);
  if (!markup.topic.priority.empty()) {
    writeTextElement(stream, "Priority", markup.topic.priority, 4);
  }
  writeTextElements(stream, "Labels", "Label", markup.topic.labels, 4);
  writeTextElements(stream, "ContainerTags", "Tag", markup.topic.tags, 4);
  if (!markup.topic.creationDate.empty())
    writeTextElement(stream, "CreationDate", markup.topic.creationDate, 4);
  if (!markup.topic.creationAuthor.empty())
    writeTextElement(stream, "CreationAuthor", markup.topic.creationAuthor, 4);
  stream << "  </Topic>\n";

  for (const BcfComment& comment : markup.comments) {
    stream << "  <Comment";
    writeOptionalAttribute(stream, "Guid", comment.guid);
    stream << ">\n";
    if (!comment.date.empty()) {
      writeTextElement(stream, "Date", comment.date, 4);
    }
    if (!comment.author.empty()) {
      writeTextElement(stream, "Author", comment.author, 4);
    }
    writeTextElement(stream, "Text", comment.text, 4);
    if (!comment.viewpointGuid.empty()) {
      stream << "    <Viewpoint";
      writeAttribute(stream, "Guid", comment.viewpointGuid);
      stream << "/>\n";
    }
    stream << "  </Comment>\n";
  }

  if (!markup.viewpoints.empty()) {
    stream << "  <Viewpoints>\n";
    for (const BcfViewpointMarkup& viewpoint : markup.viewpoints) {
      stream << "    <ViewPoint";
      writeOptionalAttribute(stream, "Guid", viewpoint.guid);
      writeOptionalAttribute(stream, "Viewpoint", viewpoint.viewpointFile);
      writeOptionalAttribute(stream, "Snapshot", viewpoint.snapshotFile);
      if (viewpoint.pins.empty() && viewpoint.lines.empty()) {
        stream << "/>\n";
      } else {
        stream << ">\n";
        writeContainerMarkup(stream, viewpoint, 6, markup.topic.guid);
        stream << "    </ViewPoint>\n";
      }
    }
    stream << "  </Viewpoints>\n";
  }

  stream << "</Markup>\n";
  return stream.str();
}

std::optional<BcfMarkup> ImportMarkup(std::string_view xml) {
  if (xml.find("<Markup") == std::string_view::npos) {
    return std::nullopt;
  }

  const auto markupBody = tagBody(xml, "Markup");
  if (!markupBody) {
    return std::nullopt;
  }

  BcfMarkup markup{};
  const std::vector<XmlElementView> topicElements =
      elements(*markupBody, "Topic");
  if (topicElements.size() != 1) {
    return std::nullopt;
  }
  const XmlElementView topicElement = topicElements.front();
  markup.topic.guid = stringAttribute(topicElement.tag, "Guid");
  markup.topic.status =
      firstStringAttribute(topicElement.tag, {"TopicStatus", "Status"});
  markup.topic.type = stringAttribute(topicElement.tag, "TopicType");
  markup.topic.creationDate = stringElement(topicElement.body, "CreationDate");
  markup.topic.creationAuthor = stringElement(topicElement.body, "CreationAuthor");
  markup.topic.title = stringElement(topicElement.body, "Title");
  if (markup.topic.title.empty()) {
    markup.topic.title = stringAttribute(topicElement.tag, "Title");
  }
  markup.topic.priority = stringElement(topicElement.body, "Priority");
  if (markup.topic.priority.empty()) {
    markup.topic.priority = stringAttribute(topicElement.tag, "Priority");
  }
  for (const XmlElementView labels : elements(topicElement.body, "Labels")) {
    if (const auto values = stringElements(labels.body, "Label");
        !values.empty()) {
      markup.topic.labels.insert(markup.topic.labels.end(), values.begin(),
                                 values.end());
    } else if (const auto label = trim(labels.body); !label.empty()) {
      markup.topic.labels.push_back(unescapeXml(label));
    }
  }
  markup.topic.tags =
      groupedStringElements(topicElement.body, "ContainerTags", "Tag");

  for (const XmlElementView commentElement : elements(*markupBody, "Comment")) {
    BcfComment comment{};
    comment.guid = stringAttribute(commentElement.tag, "Guid");
    comment.date = stringElement(commentElement.body, "Date");
    comment.author = stringElement(commentElement.body, "Author");
    comment.text = stringElement(commentElement.body, "Text");
    if (comment.text.empty()) {
      comment.text = stringElement(commentElement.body, "Comment");
    }
    comment.viewpointGuid = firstStringAttribute(
        commentElement.tag, {"ViewpointGuid", "Viewpoint"});
    if (comment.viewpointGuid.empty()) {
      if (const auto viewpointTag = openTag(commentElement.body, "Viewpoint")) {
        comment.viewpointGuid = stringAttribute(*viewpointTag, "Guid");
      }
    }
    markup.comments.push_back(std::move(comment));
  }

  for (const XmlElementView group : elements(*markupBody, "Viewpoints")) {
    const auto viewpoints = elements(group.body, "ViewPoint");
    for (const XmlElementView viewpointElement : viewpoints) {
      markup.viewpoints.push_back(
          readViewpointMarkup(viewpointElement.tag, viewpointElement.body));
    }
    // BCF 2.1 uses a separate Viewpoints element for each viewpoint.
    if (viewpoints.empty() && attribute(group.tag, "Guid")) {
      markup.viewpoints.push_back(readViewpointMarkup(group.tag, group.body));
    }
  }

  ensurePinGuids(markup);
  return markup;
}

bool SaveMarkup(const BcfMarkup& markup, const std::filesystem::path& path) {
  const auto files = exportStandardMarkup(markup);
  return savePairedXml(path, files.xml, viewpointSidecarPath(path),
                       exportTopicSidecar(files.xml, markup));
}

std::optional<BcfMarkup> LoadMarkup(const std::filesystem::path& path) {
  const auto standard = readTextFile(path);
  if (!standard) return std::nullopt;
  const auto sidecar = readTextFile(viewpointSidecarPath(path));
  return importTopicMarkup(*standard, sidecar ? *sidecar : std::string_view{});
}

bool SaveTopicFolder(const BcfTopicFolder& topic,
                     const std::filesystem::path& folder) {
  std::error_code ec;
  std::filesystem::create_directories(folder, ec);
  if (ec) {
    return false;
  }

  BcfMarkup markup = topic.markup;
  const size_t viewpointCount =
      std::max(markup.viewpoints.size(), topic.viewpoints.size());
  markup.viewpoints.resize(viewpointCount);
  for (size_t i = 0; i < viewpointCount; ++i) {
    const BcfViewpointMarkup fallback =
        i < topic.viewpoints.size() ? topic.viewpoints[i].markup
                                    : BcfViewpointMarkup{};
    markup.viewpoints[i] =
        mergedViewpointMarkup(markup.viewpoints[i], fallback, i);
    if (!safeRelativePath(markup.viewpoints[i].viewpointFile)) {
      return false;
    }
  }
  ensurePinGuids(markup);

  if (!SaveMarkup(markup, folder / "markup.bcf")) {
    return false;
  }

  for (size_t i = 0; i < topic.viewpoints.size(); ++i) {
    if (!topic.viewpoints[i].snapshot) {
      continue;
    }
    const BcfViewpointMarkup& viewpoint = markup.viewpoints[i];
    const std::filesystem::path viewpointPath = folder / viewpoint.viewpointFile;
    const auto files = exportViewpointFiles(*topic.viewpoints[i].snapshot, viewpoint,
                                           standardViewpointGuid(markup, i));
    if (!savePairedXml(viewpointPath, files.visualization, viewpointSidecarPath(viewpointPath),
                       files.sidecar)) {
      return false;
    }
  }

  return true;
}

std::optional<BcfTopicFolder> LoadTopicFolder(
    const std::filesystem::path& folder) {
  auto markup = LoadMarkup(folder / "markup.bcf");
  if (!markup) {
    return std::nullopt;
  }

  BcfTopicFolder topic{};
  topic.markup = std::move(*markup);
  topic.viewpoints.reserve(topic.markup.viewpoints.size());

  for (BcfViewpointMarkup& viewpoint : topic.markup.viewpoints) {
    BcfTopicViewpoint entry{};
    entry.markup = viewpoint;
    if (!entry.markup.viewpointFile.empty() &&
        safeRelativePath(entry.markup.viewpointFile)) {
      const std::filesystem::path viewpointPath =
          folder / entry.markup.viewpointFile;
      if (const auto text = readTextFile(viewpointPath)) {
        const auto sidecar = readTextFile(viewpointSidecarPath(viewpointPath));
        if (auto imported = importViewpointFiles(*text, sidecar ? *sidecar : std::string_view{},
                                                 topic.markup.topic.guid)) {
          entry.snapshot = std::move(imported->snapshot);
          entry.markup = mergedViewpointMarkup(entry.markup, imported->markup,
                                               topic.viewpoints.size());
        }
      }
    }
    for (BcfPin& pin : entry.markup.pins) {
      if (pin.guid.empty()) {
        pin.guid =
            StablePinGuid(pin.ifcGuid, pin.sourceId, topic.markup.topic.guid);
      }
    }
    viewpoint = entry.markup;
    topic.viewpoints.push_back(std::move(entry));
  }

  return topic;
}

namespace {

bool publishBcfZip(
    std::unique_ptr<mz_zip_archive, decltype(&mz_zip_writer_end)>& writer,
    const std::filesystem::path& path,
    container::util::AtomicFilePublication publication, std::string* error,
    const container::util::ContentFingerprint* expected = nullptr) {
  void* buffer = nullptr;
  size_t size = 0;
  if (!mz_zip_writer_finalize_heap_archive(writer.get(), &buffer, &size)) {
    archiveError(error, "Cannot finalize the BCF ZIP archive.");
    return false;
  }
  const std::unique_ptr<void, decltype(&mz_free)> contents(buffer, mz_free);
  if (!mz_zip_writer_end(writer.release())) {
    archiveError(error, "Cannot close the BCF ZIP writer.");
    return false;
  }
  try {
    if (path.has_parent_path()) {
      std::filesystem::create_directories(path.parent_path());
    }
    container::util::streamFileAtomically(path, [&](const auto& append) {
      append(std::string_view(static_cast<const char*>(contents.get()), size));
      if (expected && container::util::FingerprintFileContent(path) != *expected)
        throw std::runtime_error("BCF archive changed during update. Reload before retrying.");
    }, publication);
  } catch (const std::runtime_error& failure) {
    archiveError(error, std::string("Cannot publish BCF archive. ") +
                            failure.what());
    return false;
  }
  return true;
}

bool saveBcfArchive(std::span<const BcfTopicFolder* const> topics,
                    const std::filesystem::path& path, bool project,
                    std::string* error) {
  if (error) {
    error->clear();
  }
  if (topics.empty()) {
    archiveError(error, "No BCF topics to export.");
    return false;
  }

  mz_zip_archive zip{};
  if (!mz_zip_writer_init_heap(&zip, 0, 0)) {
    archiveError(error, "Cannot create the BCF ZIP archive.");
    return false;
  }
  std::unique_ptr<mz_zip_archive, decltype(&mz_zip_writer_end)> writer(
      &zip, mz_zip_writer_end);
  std::shared_ptr<const BcfArchiveSource> source;
  if (project && topics.front() && topics.front()->archiveSource) {
    source = topics.front()->archiveSource->archive;
  }
  if (source && !std::ranges::all_of(topics, [&source](const auto* topic) {
        return topic && topic->archiveSource &&
               topic->archiveSource->archive == source &&
               archiveTopicIsUnchanged(*topic);
      })) {
    source.reset();
  }
  if (source) {
    for (const auto& [name, data] : source->rootFiles) {
      if (!addArchiveEntry(zip, name, data, error)) {
        return false;
      }
    }
  } else if (!addArchiveEntry(zip, "bcf.version", kVersionXml, error)) {
    return false;
  }

  std::unordered_set<std::string> guids;
  std::unordered_set<std::string> folders;
  for (const BcfTopicFolder* topic : topics) {
    if (!topic) {
      archiveError(error, "Missing BCF topic to export.");
      return false;
    }
    const std::string& guid = topic->markup.topic.guid;
    if (topics.size() > 1 && guid.empty()) {
      archiveError(error, "Topic '" + topic->markup.topic.title +
                              "' has no BCF topic GUID.");
      return false;
    }
    if (!guids.insert(archiveEntryKey(guid)).second) {
      archiveError(error, "Duplicate BCF topic GUID '" + guid + "'.");
      return false;
    }
    const std::string folder =
        source ? topic->archiveSource->folder : archiveTopicFolderName(guid);
    if (!folders.insert(archiveEntryKey(folder)).second) {
      archiveError(error, "Duplicate BCF topic folder '" + folder +
                              "' for topic '" + guid + "'.");
      return false;
    }
    if (!writeArchiveTopic(zip, *topic, folder, project,
                           static_cast<bool>(source), error)) {
      return false;
    }
  }

  return publishBcfZip(
      writer, path, container::util::AtomicFilePublication::ReplaceExisting, error);
}

bool openBcfZip(const std::filesystem::path& path, std::ifstream& input,
                mz_zip_archive& zip, uint64_t maximumBytes, std::string* error) {
  input.open(path, std::ios::binary | std::ios::ate);
  if (!input) {
    archiveError(error, "Cannot open the BCF archive file.");
    return false;
  }
  const std::streamoff size = input.tellg();
  if (size < 0) {
    archiveError(error, "Cannot determine the BCF archive size.");
    return false;
  }
  if (static_cast<uint64_t>(size) > maximumBytes) {
    archiveError(error, "The BCF archive exceeds the merge input size limit.");
    return false;
  }
  // Keep the stream in this module when miniz uses a different Windows CRT.
  zip.m_pIO_opaque = &input;
  zip.m_pRead = [](void* file, mz_uint64 offset, void* buffer,
                  size_t count) -> size_t {
    if (offset > std::numeric_limits<std::streamoff>::max() ||
        count > std::numeric_limits<std::streamsize>::max()) {
      return 0;
    }
    auto& stream = *static_cast<std::ifstream*>(file);
    stream.clear();
    stream.seekg(static_cast<std::streamoff>(offset));
    stream.read(static_cast<char*>(buffer), static_cast<std::streamsize>(count));
    return static_cast<size_t>(stream.gcount());
  };
  if (!mz_zip_reader_init(&zip, static_cast<mz_uint64>(size), 0)) {
    archiveError(error, "Cannot read the BCF ZIP archive.");
    return false;
  }
  return true;
}

std::optional<std::vector<BcfTopicFolder>> loadBcfArchive(
    const std::filesystem::path& path, bool project, std::string* error) {
  if (error) error->clear();
  std::ifstream input;
  mz_zip_archive zip{};
  if (!openBcfZip(path, input, zip, std::numeric_limits<uint64_t>::max(), error))
    return std::nullopt;
  const std::unique_ptr<mz_zip_archive, decltype(&mz_zip_reader_end)> reader(
      &zip, mz_zip_reader_end);

  const auto index = indexBcfArchive(zip, error);
  if (!index) {
    return std::nullopt;
  }
  if (index->markups.empty()) {
    archiveError(error, "The BCF archive has no markup.bcf topic files.");
    return std::nullopt;
  }
  if (!project && index->markups.size() != 1) {
    return std::nullopt;
  }

  std::unordered_set<std::string> markupNames;
  for (const std::string& markupName : index->markups) {
    markupNames.insert(archiveEntryKey(markupName));
  }
  for (const std::string& markupName : index->markups) {
    for (std::string_view folder = archiveParentFolder(markupName);
         !folder.empty();) {
      folder = archiveParentFolder(folder);
      if (markupNames.contains(archiveEntryKey(archiveJoin(folder, "markup.bcf")))) {
        archiveError(error, markupName + ": nested BCF topic folders overlap.");
        return std::nullopt;
      }
    }
  }

  std::vector<BcfTopicFolder> topics;
  topics.reserve(index->markups.size());
  const auto source = project ? readArchiveSource(zip, *index) : nullptr;
  std::unordered_set<std::string> guids;
  for (const std::string& markupName : index->markups) {
    auto topic = readArchiveTopic(zip, *index, markupName, source, project, error);
    if (!topic) {
      return std::nullopt;
    }
    const std::string& guid = topic->markup.topic.guid;
    if (index->markups.size() > 1 && guid.empty()) {
      archiveError(error, markupName + ": missing BCF topic GUID.");
      return std::nullopt;
    }
    if (!guids.insert(archiveEntryKey(guid)).second) {
      archiveError(error, markupName + ": duplicate BCF topic GUID '" + guid +
                              "'.");
      return std::nullopt;
    }
    topics.push_back(std::move(*topic));
  }
  return topics;
}

}  // namespace

std::optional<std::vector<BcfArchiveFile>> LoadBcfArchiveEntries(
    const std::filesystem::path& path, std::string* error) {
  if (error) error->clear();
  std::ifstream input;
  mz_zip_archive zip{};
  if (!openBcfZip(path, input, zip, kMergeZipBytes, error))
    return std::nullopt;
  const std::unique_ptr<mz_zip_archive, decltype(&mz_zip_reader_end)> reader(
      &zip, mz_zip_reader_end);
  if (mz_zip_reader_get_num_files(&zip) > kMergeArchiveEntries) {
    archiveError(error, "The BCF archive has too many ZIP entries to merge.");
    return std::nullopt;
  }
  const auto index = indexBcfArchive(zip, error);
  if (!index) return std::nullopt;
  if (index->markups.empty()) {
    archiveError(error, "The BCF archive has no markup.bcf topic files.");
    return std::nullopt;
  }
  std::vector<BcfArchiveFile> files;
  files.reserve(index->files.size());
  uint64_t expandedBytes = 0;
  for (const auto& [key, id] : index->files) {
    mz_zip_archive_file_stat stat{};
    if (!mz_zip_reader_file_stat(&zip, id, &stat)) {
      archiveError(error, "Cannot read ZIP entry details for '" + key + "'.");
      return std::nullopt;
    }
    if (stat.m_uncomp_size > kMergeArchiveBytes - expandedBytes) {
      archiveError(error, "The expanded BCF archive exceeds the merge input size limit.");
      return std::nullopt;
    }
    expandedBytes += stat.m_uncomp_size;
    auto name = zipEntryName(zip, id, error);
    if (!name) return std::nullopt;
    if (name->size() > kMergePathBytes) {
      archiveError(error, "A ZIP entry path exceeds the BCF merge path length limit.");
      return std::nullopt;
    }
    std::string bytes(static_cast<size_t>(stat.m_uncomp_size), '\0');
    if (!mz_zip_reader_extract_to_mem(&zip, id, bytes.data(), bytes.size(), 0)) {
      archiveError(error, "Cannot read BCF archive entry '" + *name + "'.");
      return std::nullopt;
    }
    files.push_back({std::move(*name), std::move(bytes)});
  }
  std::ranges::sort(files, {}, &BcfArchiveFile::path);
  return files;
}

bool SaveMergedBcfArchive(std::span<const BcfArchiveFile> files,
                          const std::filesystem::path& path,
                          std::string* error) {
  return detail::PublishArchiveEntries(files, path, nullptr, error);
}

bool detail::PublishArchiveEntries(std::span<const BcfArchiveFile> files,
                                   const std::filesystem::path& path,
                                   const util::ContentFingerprint* expected,
                                   std::string* error) {
  if (error) error->clear();
  if (path.empty() || !path.has_filename()) {
    archiveError(error, "Choose a filename for the merged BCF archive.");
    return false;
  }
  std::error_code fileError;
  if (!expected && std::filesystem::exists(path, fileError)) {
    archiveError(error, "Choose a new filename for the merged BCF archive.");
    return false;
  }
  if (fileError) {
    archiveError(error, "Cannot inspect the merged BCF archive destination. " +
                            fileError.message());
    return false;
  }
  if (files.empty() || files.size() > kMergeArchiveEntries) {
    archiveError(error, "The merged BCF archive has an invalid number of entries.");
    return false;
  }
  mz_zip_archive zip{};
  if (!mz_zip_writer_init_heap(&zip, 0, 0)) {
    archiveError(error, "Cannot create the BCF ZIP archive.");
    return false;
  }
  std::unique_ptr<mz_zip_archive, decltype(&mz_zip_writer_end)> writer(
      &zip, mz_zip_writer_end);
  std::unordered_set<std::string> paths;
  uint64_t expandedBytes = 0;
  bool hasMarkup = false;
  for (const auto& file : files) {
    const auto name = archiveRelativePath(file.path);
    if (!name || name->size() > kMergePathBytes) {
      archiveError(error, "Invalid ZIP entry path '" + file.path + "'.");
      return false;
    }
    const auto key = archiveEntryKey(*name);
    if (!paths.insert(key).second) {
      archiveError(error, "Duplicate ZIP entry '" + *name + "'.");
      return false;
    }
    if (file.bytes.size() > kMergeArchiveBytes - expandedBytes) {
      archiveError(error, "The merged BCF archive exceeds the output size limit.");
      return false;
    }
    expandedBytes += file.bytes.size();
    hasMarkup |= key == "markup.bcf" || key.ends_with("/markup.bcf");
    if (!addArchiveEntry(zip, *name, file.bytes, error)) return false;
  }
  if (!paths.contains("bcf.version") || !hasMarkup) {
    archiveError(error, "The merged archive needs bcf.version and BCF topic markup.");
    return false;
  }
  return publishBcfZip(writer, path, expected ? util::AtomicFilePublication::ReplaceExisting
                                             : util::AtomicFilePublication::CreateNew,
                       error, expected);
}

std::string detail::StableUuid(std::string_view identity) {
  return bcfUuid({}, identity);
}

std::optional<BcfVisualizationInfo> detail::ReadViewpoint(
    std::string_view xml, std::string_view sidecar) {
  return importViewpointFiles(xml, sidecar);
}

std::vector<BcfArchiveFile> detail::TopicWithViewpoint(
    const BcfMarkup& markup, const ViewpointSnapshotState& snapshot) {
  const auto& view = markup.viewpoints.at(0);
  const auto standard = exportStandardMarkup(markup);
  const auto files = exportViewpointFiles(snapshot, view, standard.viewpointGuids.at(0));
  if (files.visualization.empty())
    throw std::runtime_error("The current camera or clipping cannot be represented in BCF.");
  const auto folder = archiveTopicFolderName(markup.topic.guid);
  return {{"bcf.version", std::string(kVersionXml)},
          {archiveJoin(folder, "markup.bcf"), standard.xml},
          {archiveJoin(folder, kTopicSidecarName), exportTopicSidecar(standard.xml, markup)},
          {archiveJoin(folder, view.viewpointFile), files.visualization},
          {archiveJoin(folder, view.viewpointFile + std::string(kViewpointSidecarSuffix)), files.sidecar}};
}

bool SaveBcfArchive(const BcfTopicFolder& topic,
                    const std::filesystem::path& path) {
  const BcfTopicFolder* topics[] = {&topic};
  return saveBcfArchive(topics, path, false, nullptr);
}

std::optional<BcfTopicFolder> LoadBcfArchive(
    const std::filesystem::path& path) {
  if (auto topics = loadBcfArchive(path, false, nullptr)) {
    return std::move(topics->front());
  }
  return std::nullopt;
}

std::optional<std::vector<BcfTopicFolder>> LoadBcfProjectArchive(
    const std::filesystem::path& path, std::string* error) {
  return loadBcfArchive(path, true, error);
}

bool SaveBcfProjectArchive(std::span<const BcfTopicFolder> topics,
                           const std::filesystem::path& path,
                           std::string* error) {
  std::vector<const BcfTopicFolder*> pointers;
  pointers.reserve(topics.size());
  for (const BcfTopicFolder& topic : topics) {
    pointers.push_back(&topic);
  }
  return SaveBcfProjectArchive(pointers, path, error);
}

bool SaveBcfProjectArchive(std::span<const BcfTopicFolder* const> topics,
                           const std::filesystem::path& path,
                           std::string* error) {
  return saveBcfArchive(topics, path, true, error);
}

}  // namespace container::ui::bcf

namespace container::renderer {
namespace {

[[nodiscard]] bool finiteIssuePinPosition(glm::vec3 position) {
  return std::isfinite(position.x) && std::isfinite(position.y) &&
         std::isfinite(position.z);
}

void appendBcfIssuePins(const container::ui::bcf::BcfViewpointMarkup& markup,
                       std::vector<BimCoordinationOverlayIssuePin>& issuePins) {
  issuePins.reserve(issuePins.size() + markup.pins.size());
  for (const container::ui::bcf::BcfPin& pin : markup.pins) {
    if (!pin.hasLocation || !finiteIssuePinPosition(pin.location)) {
      continue;
    }
    issuePins.push_back({.position = pin.location,
                         .label = pin.label,
                         .ifcGuid = pin.ifcGuid,
                         .sourceId = pin.sourceId,
                         .primaryObjectIndex =
                             kInvalidBimCoordinationOverlayObjectIndex,
                         .secondaryObjectIndex =
                             kInvalidBimCoordinationOverlayObjectIndex});
  }
}

} // namespace

std::vector<BimCoordinationOverlayIssuePin>
exportBcfPinsAsIssueOverlayMarkers(
    const container::ui::bcf::BcfMarkup &markup) {
  std::vector<BimCoordinationOverlayIssuePin> issuePins;
  for (const container::ui::bcf::BcfViewpointMarkup &viewpoint :
       markup.viewpoints) {
    appendBcfIssuePins(viewpoint, issuePins);
  }
  return issuePins;
}

std::vector<BimCoordinationOverlayIssuePin> exportBcfPinsAsIssueOverlayMarkers(
    const container::ui::bcf::BcfViewpointMarkup& markup) {
  std::vector<BimCoordinationOverlayIssuePin> issuePins;
  appendBcfIssuePins(markup, issuePins);
  return issuePins;
}

} // namespace container::renderer
