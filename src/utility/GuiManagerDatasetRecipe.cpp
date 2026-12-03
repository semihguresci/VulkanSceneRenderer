#include "Container/utility/GuiManager.h"

#include "Container/utility/DatasetRecipeDocument.h"
#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <exception>
#include <iterator>
#include <limits>
#include <numbers>
#include <set>
#include <string_view>
#include <utility>

namespace container::ui {

struct DatasetRecipePanelState {
  enum class TaxonomyFocus { None, Class, Assignment };
  enum class HistoryFocus { None, Undo, Redo };

  std::shared_ptr<const dataset::RecipeDraft> observed;
  std::optional<dataset::RecipeDraft> editing;
  std::optional<DatasetRecipeRequest> replacement;
  std::string path, newClassName, pickerError;
  uint32_t sourceIndex{}, activeClass{}, newClassId{1}, sample{1};
  TaxonomyFocus taxonomyFocus{};
  HistoryFocus historyFocus{};
  bool changed{};
};

namespace {
using Json = nlohmann::json;
using Request = DatasetRecipeRequest;
using Command = Request::Command;
using Draft = dataset::RecipeDraft;

constexpr uint32_t maxEntries = 65'536;
constexpr int64_t maxSampleCount = 1'000'000;

void sameLineIfFits(const char* label) {
  const auto& style = ImGui::GetStyle();
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const float width = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right) ImGui::SameLine();
}

void fieldWidth(const char* label) {
  const float available = ImGui::GetContentRegionAvail().x;
  const float labelWidth = ImGui::CalcTextSize(label).x + ImGui::GetStyle().ItemInnerSpacing.x;
  ImGui::SetNextItemWidth(std::max(1.0f, std::min(available - labelWidth, available * .7f)));
}

void validationMessage(std::string_view message) {
  if (message.empty()) return;
  ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, .60f, .54f, 1.0f));
  ImGui::TextWrapped("%.*s", static_cast<int>(message.size()), message.data());
  ImGui::PopStyleColor();
}

bool isValidSeed(std::string_view seed) {
  if (seed.empty() || seed.size() > 20 || (seed.size() > 1 && seed.front() == '0')) return false;
  uint64_t value{};
  const auto [end, error] = std::from_chars(seed.data(), seed.data() + seed.size(), value);
  return error == std::errc{} && end == seed.data() + seed.size();
}

struct Fields {
  DatasetRecipePanelState& panel;
  std::string_view error;
  bool commit{};
  bool errorAtField{};

  void item(bool edited) {
    panel.changed |= edited;
    commit |= ImGui::IsItemDeactivatedAfterEdit();
  }

  void change() { panel.changed = commit = true; }

  void explain(std::string_view key, std::string_view local = {}) {
    if (!key.empty() && !error.empty() && error.find(key) != std::string_view::npos && !errorAtField) {
      errorAtField = true;
      validationMessage(local.empty() ? error : local);
    } else {
      validationMessage(local);
    }
  }

  void text(const char* label, Json& value) {
    std::string text = value.get<std::string>();
    fieldWidth(label);
    const bool edited = ImGui::InputText(label, &text);
    if (edited) value = std::move(text);
    item(edited);
  }

  void integer(const char* label, Json& value, std::string_view key, int64_t minimum, int64_t maximum) {
    int64_t number = value.get<int64_t>();
    fieldWidth(label);
    const bool edited = ImGui::InputScalar(label, ImGuiDataType_S64, &number);
    if (edited) value = number;
    item(edited);
    if (number < minimum || number > maximum)
      explain(key, "Enter a whole number from " + std::to_string(minimum) + " to " + std::to_string(maximum) + ".");
    else
      explain(key);
  }

  void scalar(const char* label, Json& value, std::string_view key, double minimum, double maximum,
              bool positive = false) {
    double number = value.get<double>();
    fieldWidth(label);
    const bool edited = ImGui::InputDouble(label, &number, 0.0, 0.0, "%.8g");
    if (edited && std::isfinite(number)) value = number;
    item(edited && std::isfinite(number));
    const bool valid = std::isfinite(number) && number >= minimum && number <= maximum && (!positive || number > 0);
    explain(key, valid ? "" : positive ? "Enter a finite positive value." : "Enter a finite value in range.");
  }

  template<std::size_t N>
  void vector(const char* label, Json& value, std::string_view key, double minimum, double maximum,
              bool ordered = false) {
    auto numbers = value.get<std::array<double, N>>();
    fieldWidth(label);
    const bool edited = ImGui::InputScalarN(label, ImGuiDataType_Double, numbers.data(),
                                            static_cast<int>(N), nullptr, nullptr, "%.7g");
    const bool finite = std::ranges::all_of(numbers, [](double number) { return std::isfinite(number); });
    if (edited && finite) value = numbers;
    item(edited && finite);
    const bool bounded = std::ranges::all_of(numbers, [=](double number) {
      return number >= minimum && number <= maximum;
    });
    explain(key, !finite || !bounded ? "Enter values in the allowed range."
        : ordered && numbers[0] > numbers[1] ? "The minimum must be no greater than the maximum." : "");
  }
};

uint32_t nextPositiveId(const Json& rows, const char* field) {
  std::set<uint32_t> ids;
  for (const auto& row : rows) ids.insert(row.at(field).get<uint32_t>());
  uint32_t result = 1;
  for (const auto id : ids) {
    if (id > result) break;
    if (id == result) ++result;
  }
  return result;
}

bool matchesSelection(const Json& row, const DatasetRecipeState& state) {
  if (!state.selectedNode || row.at("nodeIndex").get<uint32_t>() != *state.selectedNode) return false;
  const auto index = row.find("instanceIndex");
  if (index == row.end() || index->is_null()) return !state.selectedInstance;
  return state.selectedInstance && *state.selectedInstance == index->get<uint32_t>();
}

std::string occurrenceText(uint32_t node, std::optional<uint32_t> instance) {
  std::string label = "Node " + std::to_string(node);
  if (instance) label += " · instance " + std::to_string(*instance);
  return label;
}

void drawAssignments(const Json& instances) {
  ImGui::TextDisabled("%u labeled occurrences in this source", static_cast<unsigned>(instances.size()));
  if (instances.empty() || !ImGui::TreeNode("Assignments")) return;
  const float height = std::min(260.0f * ImGui::GetStyle().FontScaleDpi,
                                (static_cast<float>(instances.size()) + 1.0f) * ImGui::GetTextLineHeightWithSpacing());
  if (ImGui::BeginTable("##DatasetAssignments", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                       ImGuiTableFlags_SizingStretchSame, {0.0f, height})) {
    ImGui::TableSetupColumn("Occurrence");
    ImGui::TableSetupColumn("Instance ID");
    ImGui::TableSetupColumn("Class ID");
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(instances.size()));
    while (clipper.Step()) {
      for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
        const auto& row = instances[static_cast<std::size_t>(i)];
        std::optional<uint32_t> index;
        if (row.contains("instanceIndex") && !row["instanceIndex"].is_null()) index = row["instanceIndex"].get<uint32_t>();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(occurrenceText(row.at("nodeIndex").get<uint32_t>(), index).c_str());
        ImGui::TableNextColumn();
        ImGui::Text("%u", row.at("instanceId").get<uint32_t>());
        ImGui::TableNextColumn();
        ImGui::Text("%u", row.at("semanticId").get<uint32_t>());
      }
    }
    ImGui::EndTable();
  }
  ImGui::TreePop();
}

void drawTaxonomy(Fields& fields, Draft& draft, const DatasetRecipeState& state) {
  if (!ImGui::CollapsingHeader("Classes and labels", ImGuiTreeNodeFlags_DefaultOpen)) return;
  using Focus = DatasetRecipePanelState::TaxonomyFocus;
  auto& panel = fields.panel;
  auto& classes = draft.taxonomy.at("classes");
  auto& instances = draft.labels.at(panel.sourceIndex).at("instances");
  auto focus = std::exchange(panel.taxonomyFocus, Focus::None);
  fieldWidth("Class ID");
  ImGui::InputScalar("Class ID", ImGuiDataType_U32, &panel.newClassId);
  fieldWidth("Class name");
  ImGui::InputText("Class name", &panel.newClassName);
  const bool duplicateId = std::ranges::any_of(classes, [&](const Json& row) {
    return row.at("semanticId").get<uint32_t>() == panel.newClassId;
  });
  const bool duplicateName = std::ranges::any_of(classes, [&](const Json& row) {
    return row.at("name").get_ref<const std::string&>() == panel.newClassName;
  });
  const bool blank = panel.newClassName.find_first_not_of(" \t\r\n") == std::string::npos;
  if (!panel.newClassId || duplicateId) validationMessage("Class IDs must be positive and unique.");
  if (duplicateName) validationMessage("Class names must be unique.");
  ImGui::BeginDisabled(!panel.newClassId || duplicateId || duplicateName || blank || classes.size() >= maxEntries);
  if (ImGui::Button("Add class")) {
    classes.push_back({{"semanticId", panel.newClassId}, {"name", panel.newClassName}});
    panel.activeClass = panel.newClassId;
    panel.newClassId = nextPositiveId(classes, "semanticId");
    panel.newClassName.clear();
    focus = Focus::Class;
    fields.change();
  }
  ImGui::EndDisabled();
  fields.explain("classMap.classes");

  const auto selectedClass = [&] {
    return std::ranges::find_if(classes, [&](const Json& row) {
      return row.at("semanticId").get<uint32_t>() == panel.activeClass;
    });
  };
  auto active = selectedClass();
  const bool matchesSource = state.activeSourceIndex == panel.sourceIndex;
  const bool canLabel = matchesSource && state.selectedNode.has_value();
  if (focus == Focus::Assignment && (!canLabel || active == classes.end())) focus = Focus::Class;
  const std::string name = active == classes.end() ? "Choose a class" : active->at("name").get<std::string>();
  if (focus == Focus::Class) ImGui::SetKeyboardFocusHere();
  fieldWidth("Selected class");
  if (ImGui::BeginCombo("Selected class", name.c_str())) {
    for (const auto& row : classes) {
      const uint32_t id = row.at("semanticId").get<uint32_t>();
      ImGui::PushID(static_cast<int>(id));
      if (ImGui::Selectable(row.at("name").get_ref<const std::string&>().c_str(), panel.activeClass == id))
        panel.activeClass = id;
      if (panel.activeClass == id) ImGui::SetItemDefaultFocus();
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  active = selectedClass();
  if (active != classes.end()) {
    fields.text("Rename class", (*active)["name"]);
    const bool classInUse = std::ranges::any_of(draft.labels, [&](const Json& labels) {
      return std::ranges::any_of(labels.at("instances"), [&](const Json& instance) {
        return instance.at("semanticId").get<uint32_t>() == panel.activeClass;
      });
    });
    ImGui::BeginDisabled(classInUse);
    if (ImGui::SmallButton("Remove unused class")) {
      classes.erase(active);
      panel.activeClass = 0;
      panel.newClassId = nextPositiveId(classes, "semanticId");
      panel.taxonomyFocus = Focus::Class;
      fields.change();
    }
    ImGui::EndDisabled();
  }

  if (!matchesSource) ImGui::TextDisabled("Open this source with its recipe scene and scale.");
  else if (!state.selectedNode) ImGui::TextDisabled("Select a mesh occurrence in the viewport or hierarchy.");
  else ImGui::TextUnformatted(occurrenceText(*state.selectedNode, state.selectedInstance).c_str());
  auto label = std::ranges::find_if(instances, [&](const Json& row) { return matchesSelection(row, state); });
  bool assigned = label != instances.end();
  if (focus == Focus::Assignment) ImGui::SetKeyboardFocusHere();
  ImGui::BeginDisabled(!canLabel || selectedClass() == classes.end() || (!assigned && instances.size() >= maxEntries));
  if (ImGui::Button("Assign selected")) {
    if (!assigned) {
      Json instance{{"nodeIndex", *state.selectedNode}, {"instanceId", nextPositiveId(instances, "instanceId")},
                    {"semanticId", panel.activeClass}};
      if (state.selectedInstance) instance["instanceIndex"] = *state.selectedInstance;
      instances.push_back(std::move(instance));
      assigned = true;
      label = std::prev(instances.end());
    } else {
      (*label)["semanticId"] = panel.activeClass;
    }
    fields.change();
  }
  ImGui::EndDisabled();
  sameLineIfFits("Clear assignment");
  ImGui::BeginDisabled(!canLabel || !assigned);
  if (ImGui::Button("Clear assignment")) {
    instances.erase(label);
    panel.taxonomyFocus = Focus::Assignment;
    fields.change();
  }
  ImGui::EndDisabled();
  fields.explain("source.labels");
  drawAssignments(instances);
}

void drawPose(Fields& fields, Json& pose, std::string_view key) {
  constexpr std::array xyz{"X (m)", "Y (m)", "Z (m)"};
  constexpr std::array rpy{"Roll (rad)", "Pitch (rad)", "Yaw (rad)"};
  for (std::size_t axis = 0; axis < xyz.size(); ++axis) {
    fields.vector<2>(xyz[axis], pose["xyz"][axis], key, -1.0e6, 1.0e6, true);
    fields.vector<2>(rpy[axis], pose["rpy"][axis], key, -2.0 * std::numbers::pi, 2.0 * std::numbers::pi, true);
  }
}

Json fixedPose() {
  const auto zero = Json::array({Json::array({0.0, 0.0}), Json::array({0.0, 0.0}), Json::array({0.0, 0.0})});
  return {{"xyz", zero}, {"rpy", zero}};
}

void drawCamera(Fields& fields, Json& camera) {
  if (!ImGui::CollapsingHeader("Camera calibration", ImGuiTreeNodeFlags_DefaultOpen)) return;
  auto& lens = camera["intrinsics"];
  fields.integer("Width (px)", lens["width"], "camera.intrinsics.width", 1, 8192);
  fields.integer("Height (px)", lens["height"], "camera.intrinsics.height", 1, 8192);
  if (static_cast<long double>(lens["width"].get<int64_t>()) * lens["height"].get<int64_t>() > 8'388'608)
    validationMessage("The capture is limited to 8,388,608 pixels.");
  constexpr double largest = std::numeric_limits<double>::max();
  fields.scalar("Focal X (px)", lens["fx"], "fx", 0.0, largest, true);
  fields.scalar("Focal Y (px)", lens["fy"], "fy", 0.0, largest, true);
  fields.scalar("Principal X (px)", lens["cx"], "cx", -largest, largest);
  fields.scalar("Principal Y (px)", lens["cy"], "cy", -largest, largest);
  fields.scalar("Near (m)", lens["nearMeters"], "nearMeters", 0.0, largest, true);
  fields.scalar("Far (m)", lens["farMeters"], "farMeters", 0.0, largest, true);
  fields.explain("camera.intrinsics", lens["farMeters"].get<double>() <= lens["nearMeters"].get<double>()
                                    ? "Far must be greater than near." : "");
  if (ImGui::TreeNode("Camera pose ranges")) {
    ImGui::TextDisabled("REP-103 world axes. Enter minimum and maximum for each axis.");
    ImGui::PushID("Camera pose");
    drawPose(fields, camera["worldFromBase"], "camera.worldFromBase");
    ImGui::PopID();
    ImGui::TreePop();
  }
  if (ImGui::TreeNode("Sensor noise ranges")) {
    bool depth = camera.contains("depthNoise");
    if (ImGui::Checkbox("Depth noise", &depth)) {
      if (depth) camera["depthNoise"] = {{"stdDevMeters", {0.0, 0.0}}, {"dropoutProbability", {0.0, 0.0}}};
      else camera.erase("depthNoise");
      fields.change();
    }
    if (depth) {
      fields.vector<2>("Depth deviation (m)", camera["depthNoise"]["stdDevMeters"], "camera.depthNoise.stdDevMeters", 0, 10, true);
      fields.vector<2>("Dropout probability", camera["depthNoise"]["dropoutProbability"], "camera.depthNoise.dropoutProbability", 0, 1, true);
    }
    bool rgb = camera.contains("rgbNoise");
    if (ImGui::Checkbox("Color noise", &rgb)) {
      if (rgb) camera["rgbNoise"] = {{"stdDevLinear", {0.0, 0.0}}};
      else camera.erase("rgbNoise");
      fields.change();
    }
    if (rgb) fields.vector<2>("Color deviation (linear)", camera["rgbNoise"]["stdDevLinear"], "camera.rgbNoise.stdDevLinear", 0, 1, true);
    ImGui::TreePop();
  }
}

void drawSourceVariation(Fields& fields, Json& source, const DatasetRecipeState& state) {
  if (!ImGui::CollapsingHeader("Object variation")) return;
  const std::size_t count = source.contains("objectPoses") ? source["objectPoses"].size() : 0;
  if (count == 0 && ImGui::Button("Add assembly pose")) {
    source["objectPoses"] = Json::array({fixedPose()});
    fields.change();
  }
  const bool assemblyPose = source.contains("objectPoses") && !source["objectPoses"].empty() &&
                            !source["objectPoses"][0].contains("nodeIndex");
  if (!assemblyPose && state.selectedNode && state.activeSourceIndex == fields.panel.sourceIndex) {
    if (ImGui::Button("Add selected node pose")) {
      auto& poses = source["objectPoses"];
      if (poses.is_null()) poses = Json::array();
      const bool alreadyAdded = std::ranges::any_of(poses, [&](const Json& pose) {
        return pose.value("nodeIndex", UINT32_MAX) == *state.selectedNode;
      });
      if (!alreadyAdded && poses.size() < 1024) {
        auto pose = fixedPose();
        pose["nodeIndex"] = *state.selectedNode;
        poses.push_back(std::move(pose));
        fields.change();
      }
    }
  }
  if (source.contains("objectPoses")) {
    auto& poses = source["objectPoses"];
    std::optional<std::size_t> remove;
    for (std::size_t index = 0; index < poses.size(); ++index) {
      auto& pose = poses[index];
      ImGui::PushID(static_cast<int>(index));
      const std::string label = pose.contains("nodeIndex") ? "Node " + std::to_string(pose["nodeIndex"].get<uint32_t>())
                                                           : "Assembly pose";
      if (ImGui::TreeNode(label.c_str())) {
        drawPose(fields, pose, "objectPoses");
        if (ImGui::SmallButton("Remove pose")) remove = index;
        ImGui::TreePop();
      }
      ImGui::PopID();
    }
    if (remove) {
      poses.erase(*remove);
      fields.change();
    }
  }
  fields.explain("objectPoses");
  if (!ImGui::TreeNode("Material variants")) return;
  if (source.contains("materialVariants")) {
    auto& variants = source["materialVariants"];
    std::optional<std::size_t> remove;
    for (std::size_t index = 0; index < variants.size(); ++index) {
      ImGui::PushID(static_cast<int>(index));
      fields.integer("Variant index", variants[index], "materialVariants", -1, std::numeric_limits<int32_t>::max());
      if (variants.size() > 1) {
        sameLineIfFits("Remove");
        if (ImGui::SmallButton("Remove")) remove = index;
      }
      ImGui::PopID();
    }
    if (remove) {
      variants.erase(*remove);
      fields.change();
    }
  } else {
    ImGui::TextDisabled("Use authored materials.");
  }
  if (ImGui::Button("Add variant")) {
    auto& variants = source["materialVariants"];
    if (variants.is_null()) variants = Json::array();
    if (variants.size() < maxEntries) {
      // The recipe validator checks the available indices in the source glTF.
      std::set<int32_t> existing;
      for (const auto& variant : variants) existing.insert(variant.get<int32_t>());
      int32_t candidate = -1;
      for (const auto index : existing) {
        if (index > candidate) break;
        if (index == candidate) ++candidate;
      }
      variants.push_back(candidate);
      fields.change();
    }
  }
  ImGui::TreePop();
}

void drawAppearance(Fields& fields, Json& appearance) {
  if (!ImGui::CollapsingHeader("Lighting and backgrounds")) return;
  auto& lights = appearance["lighting"];
  std::optional<std::size_t> removeLight;
  for (std::size_t index = 0; index < lights.size(); ++index) {
    auto& light = lights[index];
    ImGui::PushID(static_cast<int>(index));
    if (ImGui::TreeNode("##RecipeLight", "%s", light["name"].get_ref<const std::string&>().c_str())) {
      fields.text("Name", light["name"]);
      const auto overrideField = [&](const char* label, const char* key, Json fallback) {
        bool enabled = light.contains(key);
        if (ImGui::Checkbox(label, &enabled)) {
          if (enabled) light[key] = std::move(fallback);
          else light.erase(key);
          fields.change();
        }
        return enabled;
      };
      if (overrideField("Override direction", "direction", Json::array({-0.4, -0.2, 0.8})))
        fields.vector<3>("Direction", light["direction"], "appearance.lighting.direction", -1, 1);
      if (overrideField("Override color", "color", Json::array({1.0, 1.0, 1.0})))
        fields.vector<3>("Color (linear)", light["color"], "appearance.lighting.color", 0, 1);
      if (overrideField("Override intensity", "intensity", 1.0))
        fields.scalar("Intensity", light["intensity"], "intensity", 0, 16);
      if (overrideField("Override environment intensity", "environmentIntensity", 1.0))
        fields.scalar("Environment intensity", light["environmentIntensity"], "environmentIntensity", 0, 16);
      if (lights.size() > 1 && ImGui::SmallButton("Remove lighting choice")) removeLight = index;
      ImGui::TreePop();
    }
    ImGui::PopID();
  }
  if (removeLight) {
    lights.erase(*removeLight);
    fields.change();
  }
  if (ImGui::Button("Add lighting choice") && lights.size() < maxEntries) {
    std::set<std::string_view> names;
    for (const auto& light : lights) names.insert(light["name"].get_ref<const std::string&>());
    std::size_t suffix = 1;
    std::string name = "Light 1";
    while (names.contains(name)) name = "Light " + std::to_string(++suffix);
    lights.push_back({{"name", std::move(name)}});
    fields.change();
  }
  fields.explain("appearance.lighting");

  auto& backgrounds = appearance["backgrounds"];
  std::optional<std::size_t> removeBackground;
  ImGui::Spacing();
  for (std::size_t index = 0; index < backgrounds.size(); ++index) {
    auto& background = backgrounds[index];
    ImGui::PushID(static_cast<int>(index));
    bool solid = !background.is_null();
    if (ImGui::Checkbox("Solid background", &solid)) {
      background = solid ? Json::array({.08, .12, .18}) : Json(nullptr);
      fields.change();
    }
    if (solid) fields.vector<3>("Background (linear)", background, "appearance.backgrounds", 0, 1);
    if (backgrounds.size() > 1 && ImGui::SmallButton("Remove background")) removeBackground = index;
    ImGui::PopID();
  }
  if (removeBackground) {
    backgrounds.erase(*removeBackground);
    fields.change();
  }
  if (ImGui::Button("Add background") && backgrounds.size() < maxEntries) {
    backgrounds.push_back(Json::array({.08, .12, .18}));
    fields.change();
  }
  fields.explain("appearance.backgrounds");
}

uint32_t previewOrdinal(const Json& sources, uint32_t source, uint32_t sample) {
  const auto& id = sources.at(source).at("id").get_ref<const std::string&>();
  uint64_t offset = sample - 1;
  for (const auto& row : sources) {
    if (row.at("id").get_ref<const std::string&>() < id)
      offset += static_cast<uint64_t>(std::clamp<int64_t>(row.at("sampleCount").get<int64_t>(), 0, maxSampleCount));
  }
  return static_cast<uint32_t>(std::min<uint64_t>(offset, std::numeric_limits<uint32_t>::max()));
}

void drawPreview(const DatasetRecipeState& state) {
  if (!state.previewTextureId || !state.previewWidth || !state.previewHeight) return;
  if (!state.previewSampleId.empty()) ImGui::Text("RGB · %s", state.previewSampleId.c_str());
  const float width = static_cast<float>(state.previewWidth);
  const float height = static_cast<float>(state.previewHeight);
  const float available = std::max(ImGui::GetContentRegionAvail().x, 1.0f);
  const float scale = std::min({available / width, 288.f * ImGui::GetStyle().FontScaleDpi / height, 1.0f});
  ImGui::Image(static_cast<ImTextureID>(state.previewTextureId), {width * scale, height * scale});
}

void drawCapture(Fields& fields, Draft& draft, const DatasetRecipeState& state, std::optional<Request>& action) {
  if (!ImGui::CollapsingHeader("Capture", ImGuiTreeNodeFlags_DefaultOpen)) return;
  auto& panel = fields.panel;
  auto& sources = draft.recipe.at("sources");
  fieldWidth("Source");
  if (ImGui::BeginCombo("Source", sources[panel.sourceIndex].at("id").get_ref<const std::string&>().c_str())) {
    for (std::size_t index = 0; index < sources.size(); ++index) {
      if (ImGui::Selectable(sources[index].at("id").get_ref<const std::string&>().c_str(), panel.sourceIndex == index)) {
        panel.sourceIndex = static_cast<uint32_t>(index);
        panel.sample = 1;
      }
    }
    ImGui::EndCombo();
  }
  auto& source = sources[panel.sourceIndex];
  ImGui::TextWrapped("%s", source["asset"].get_ref<const std::string&>().c_str());
  ImGui::TextDisabled("Scene %u · %.6g m/source unit", source["sceneIndex"].get<uint32_t>(),
                      source["metersPerSourceUnit"].get<double>());
  auto& split = draft.recipe["splits"][source["group"].get_ref<const std::string&>()];
  fieldWidth("Dataset split");
  if (ImGui::BeginCombo("Dataset split", split.get_ref<const std::string&>().c_str())) {
    for (const char* entry : {"train", "val", "test"}) {
      if (ImGui::Selectable(entry, split == entry)) {
        split = entry;
        fields.change();
      }
    }
    ImGui::EndCombo();
  }
  auto& seed = draft.recipe["seed"];
  std::string seedText = seed.is_string() ? seed.get<std::string>() : seed.dump();
  fieldWidth("Seed");
  const bool seedEdited = ImGui::InputText("Seed", &seedText, ImGuiInputTextFlags_CharsDecimal);
  if (seedEdited) seed = seedText;
  fields.item(seedEdited);
  fields.explain("seed", isValidSeed(seedText) ? "" : "Use a decimal uint64 without leading zeros.");
  fields.integer("Samples", source["sampleCount"], "source.sampleCount", 1, maxSampleCount);

  ImGui::BeginDisabled(!state.canUseViewportCamera || state.busy);
  if (ImGui::Button("Use viewport camera") && !action)
    action = Request{.command = Command::UseViewportCamera, .sourceIndex = panel.sourceIndex};
  ImGui::EndDisabled();
  auto& channels = draft.recipe["channels"];
  bool normals = std::ranges::find(channels, Json("N")) != channels.end();
  if (ImGui::Checkbox("Include shading normals", &normals)) {
    if (normals) channels.push_back("N");
    else channels.erase(std::ranges::find(channels, Json("N")));
    fields.change();
  }

  const auto sourceCount = source.at("sampleCount").get<int64_t>();
  fieldWidth("Preview sample");
  ImGui::InputScalar("Preview sample", ImGuiDataType_U32, &panel.sample);
  const bool sampleValid = sourceCount >= 1 && sourceCount <= maxSampleCount && panel.sample >= 1 && panel.sample <= sourceCount;
  if (!sampleValid) validationMessage("Choose a sample within the active source's sample count.");
  ImGui::BeginDisabled(state.busy || !sampleValid);
  if (ImGui::Button("Render preview") && !action)
    action = Request{.command = Command::Preview, .ordinal = previewOrdinal(sources, panel.sourceIndex, panel.sample),
                     .sourceIndex = panel.sourceIndex};
  ImGui::EndDisabled();
  drawPreview(state);
}

} // namespace

void GuiManager::drawDatasetRecipePanel() {
  datasetRecipeFocused_ = false;
  if (!initialized_ || !imguiFrameOpen_ || !datasetRecipeVisible_) return;
  if (!datasetRecipePanel_) datasetRecipePanel_ = std::make_shared<DatasetRecipePanelState>();
  auto& panel = *datasetRecipePanel_;
  const auto& state = datasetRecipeState_;
  if (panel.observed != state.draft) {
    const bool newPath = !panel.observed || !state.draft || panel.observed->path != state.draft->path;
    panel.observed = state.draft;
    if (state.draft) {
      panel.editing = *state.draft;
      if (newPath) {
        panel.path = util::pathToUtf8(state.draft->path);
        panel.sourceIndex = state.activeSourceIndex.value_or(0);
        panel.activeClass = 0;
        panel.newClassId = nextPositiveId(panel.editing->taxonomy.at("classes"), "semanticId");
        panel.sample = 1;
      }
    } else {
      panel.editing.reset();
    }
    panel.changed = false;
  }

  const auto* controls = ImGui::FindWindowByName("Scene Controls");
  const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
  const ImGuiID dock = controls ? controls->DockId : settings ? settings->DockId : 0;
  if (dock && ImGui::DockBuilderGetNode(dock)) ImGui::SetNextWindowDockID(dock, ImGuiCond_FirstUseEver);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto work = ImGui::GetMainViewport()->WorkSize;
  ImGui::SetNextWindowSize({std::min(460.0f * dpi, work.x), std::min(690.0f * dpi, work.y)}, ImGuiCond_FirstUseEver);
  if (std::exchange(datasetRecipeFocusRequested_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (!ImGui::Begin(kDatasetRecipeWindow, &datasetRecipeVisible_) || !datasetRecipeVisible_) {
    ImGui::End();
    return;
  }
  datasetRecipeFocused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

  using HistoryFocus = DatasetRecipePanelState::HistoryFocus;
  const auto historyFocus = state.busy ? HistoryFocus::None : std::exchange(panel.historyFocus, HistoryFocus::None);
  const auto& navigation = *ImGui::GetCurrentContext();
  const bool ownsNavigation = navigation.NavWindow == ImGui::GetCurrentWindow();
  const auto focusMatches = [&](const char* label) {
    return ownsNavigation && navigation.NavId == ImGui::GetID(label);
  };
  // A shortcut can exhaust history while its corresponding button still has focus.
  const bool undoDisabled = !state.busy && !state.canUndo && (historyFocus == HistoryFocus::Undo || focusMatches("Undo"));
  const bool redoDisabled = !state.busy && !state.canRedo && (historyFocus == HistoryFocus::Redo || focusMatches("Redo"));
  auto action = std::exchange(datasetRecipeRequest_, std::nullopt);
  const auto submit = [&](Request next) {
    if (!action) action = std::move(next);
  };
  const auto replace = [&](Request next) {
    if (state.dirty || panel.changed) {
      panel.replacement = std::move(next);
      ImGui::OpenPopup("Replace recipe draft?");
    } else {
      submit(std::move(next));
    }
  };
  const auto chooseRecipe = [&](NativeDatasetRecipePickerMode mode) {
    try {
      auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
      if (auto path = PickNativeDatasetRecipePath(owner, mode)) {
        panel.pickerError.clear();
        panel.path = util::pathToUtf8(*path);
        if (mode == NativeDatasetRecipePickerMode::Open) replace({Command::Open, *path});
        else submit({Command::Save, *path});
      }
    } catch (const std::exception& error) {
      panel.pickerError = error.what();
    }
  };
  const auto typedPath = [&](Command command) {
    try {
      Request next{command, util::pathFromUtf8(panel.path)};
      if (command == Command::Open) replace(std::move(next));
      else submit(std::move(next));
    } catch (const std::exception& error) {
      panel.pickerError = error.what();
    }
  };

  ImGui::BeginDisabled(state.busy);
  if (ImGui::Button("Open assembly…")) {
    if (auto path = chooseModelFile()) queueModelLoadRequest(*path, 1.0f, *path);
  }
  sameLineIfFits("New from scene");
  ImGui::BeginDisabled(!state.canCreate);
  if (ImGui::Button("New from scene")) replace({Command::Create});
  if (!state.canCreate && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    ImGui::SetTooltip("Open a glTF or GLB assembly in the viewport.");
  ImGui::EndDisabled();
  if (!state.sceneName.empty()) ImGui::TextWrapped("Scene: %s", state.sceneName.c_str());
  if ((undoDisabled || redoDisabled) && !state.canUndo && !state.canRedo) ImGui::SetKeyboardFocusHere();
  fieldWidth("Recipe file");
  if (ImGui::InputText("Recipe file", &panel.path, ImGuiInputTextFlags_EnterReturnsTrue) && !panel.path.empty())
    typedPath(Command::Open);
  if (ImGui::IsItemEdited()) panel.pickerError.clear();
  ImGui::BeginDisabled(panel.path.empty());
  if (ImGui::Button("Open")) typedPath(Command::Open);
  ImGui::EndDisabled();
  sameLineIfFits("Browse…");
  if (ImGui::Button("Browse…")) chooseRecipe(NativeDatasetRecipePickerMode::Open);
  sameLineIfFits("Save");
  ImGui::BeginDisabled(!panel.editing);
  if (ImGui::Button("Save")) typedPath(Command::Save);
  sameLineIfFits("Save as…");
  if (ImGui::Button("Save as…")) chooseRecipe(NativeDatasetRecipePickerMode::Save);
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  validationMessage(panel.pickerError);

  if (ImGui::BeginPopupModal("Replace recipe draft?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::TextUnformatted("The current recipe has unsaved edits.");
    if (ImGui::Button("Replace draft") && panel.replacement) {
      panel.replacement->discardChanges = true;
      submit(std::move(*panel.replacement));
      panel.replacement.reset();
      ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Keep editing")) {
      panel.replacement.reset();
      if (panel.editing) panel.path = util::pathToUtf8(panel.editing->path);
      ImGui::CloseCurrentPopup();
    }
    ImGui::SetItemDefaultFocus();
    ImGui::EndPopup();
  }

  if (!state.status.empty()) ImGui::TextWrapped("%s", state.status.c_str());
  if (state.dirty) ImGui::TextDisabled("Unsaved recipe edits");
  if (panel.editing) {
    if (redoDisabled && state.canUndo) ImGui::SetKeyboardFocusHere();
    ImGui::BeginDisabled(!state.canUndo || state.busy);
    if (ImGui::Button("Undo") && !action) {
      submit({Command::Undo});
      panel.historyFocus = HistoryFocus::Undo;
    }
    ImGui::EndDisabled();
    sameLineIfFits("Redo");
    if (undoDisabled && state.canRedo) ImGui::SetKeyboardFocusHere();
    ImGui::BeginDisabled(!state.canRedo || state.busy);
    if (ImGui::Button("Redo") && !action) {
      submit({Command::Redo});
      panel.historyFocus = HistoryFocus::Redo;
    }
    ImGui::EndDisabled();

    auto& draft = *panel.editing;
    auto& sources = draft.recipe.at("sources");
    panel.sourceIndex = std::min(panel.sourceIndex, static_cast<uint32_t>(sources.size() - 1));
    Fields fields{panel, state.fieldError};
    ImGui::BeginDisabled(state.busy);
    drawCapture(fields, draft, state, action);
    drawTaxonomy(fields, draft, state);
    drawCamera(fields, draft.recipe["camera"]);
    drawSourceVariation(fields, sources[panel.sourceIndex], state);
    drawAppearance(fields, draft.recipe["appearance"]);
    ImGui::EndDisabled();
    if (!fields.errorAtField) validationMessage(state.fieldError);

    if (!action && fields.commit && panel.changed) {
      if (state.draft && draft == *state.draft) panel.changed = false;
      else submit({Command::Edit});
    }
    if (action && action->command == Command::Save && action->path.empty() && !panel.path.empty()) {
      try {
        action->path = util::pathFromUtf8(panel.path);
      } catch (const std::exception& error) {
        panel.pickerError = error.what();
        action.reset();
      }
    }
    if (action && (action->command == Command::Edit || action->command == Command::Save ||
                   action->command == Command::Preview || action->command == Command::UseViewportCamera))
      action->draft = std::make_shared<Draft>(draft);
  } else {
    ImGui::TextWrapped("Open a recipe or create one from the current glTF assembly.");
    validationMessage(state.fieldError);
  }
  if (action) datasetRecipeRequest_ = std::move(action);
  ImGui::End();
}

} // namespace container::ui
