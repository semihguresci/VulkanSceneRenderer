#include "Container/utility/A2uiSurface.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace container::ui::a2ui {
namespace {

using Json = nlohmann::json;
using Components = decltype(Surface::components);

constexpr std::string_view kHostTimingPath = "/host/gpuPassSumMs";
constexpr std::size_t kMaxSurfaces = 8;
constexpr std::size_t kMaxComponents = 128;
constexpr std::size_t kMaxChoices = 32;
constexpr std::size_t kMaxJsonBytes = 64 * 1024;
constexpr std::size_t kMaxJsonNodes = 4096;
constexpr std::size_t kMaxDepth = 16;
constexpr std::size_t kMaxIdentifier = 64;
constexpr std::size_t kMaxLabel = 256;
constexpr std::size_t kMaxText = 4096;
constexpr std::size_t kMaxNumberDraft = 128;

void require(bool condition, std::string_view message) {
  if (!condition) throw std::invalid_argument(std::string(message));
}

void fields(const Json& object, std::initializer_list<std::string_view> required,
            std::initializer_list<std::string_view> optional = {}) {
  require(object.is_object(), "Expected an A2UI object.");
  for (const auto key : required) {
    if (!object.contains(key)) throw std::invalid_argument("Missing A2UI field: " + std::string(key));
  }
  for (auto item = object.begin(); item != object.end(); ++item) {
    if (std::ranges::find(required, item.key()) == required.end() &&
        std::ranges::find(optional, item.key()) == optional.end())
      throw std::invalid_argument("Unsupported A2UI field: " + item.key().substr(0, kMaxIdentifier));
  }
}

bool asciiLetter(char value) {
  return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

bool asciiDigit(char value) {
  return value >= '0' && value <= '9';
}

const std::string& text(const Json& value, std::size_t limit) {
  require(value.is_string(), "Expected A2UI text.");
  const auto& string = value.get_ref<const std::string&>();
  require(string.size() <= limit && string.find('\0') == std::string::npos, "A2UI text exceeds its field limit or contains NUL.");
  return string;
}

const std::string& label(const Json& value) {
  const auto& string = text(value, kMaxLabel);
  require(!string.empty(), "An A2UI control label is required.");
  return string;
}

const std::string& identifier(const Json& value, bool surface) {
  const auto& name = text(value, kMaxIdentifier);
  require(!name.empty(), "An A2UI ID is required.");
  if (!surface) require(asciiLetter(name.front()) || name.front() == '_', "Invalid A2UI component ID.");
  require(std::ranges::all_of(name, [surface](char value) {
    return asciiLetter(value) || asciiDigit(value) || value == '_' ||
        (surface && (value == '-' || value == '.'));
  }), "An A2UI ID contains an unsupported character.");
  return name;
}

struct Budget {
  std::size_t bytes{};
  std::size_t nodes{};

  void addBytes(std::size_t count) {
    require(count <= kMaxJsonBytes - bytes, "A2UI payload or data model exceeds the size limit.");
    bytes += count;
  }

  void check(const Json& value, std::size_t depth = 1) {
    require(depth <= kMaxDepth && ++nodes <= kMaxJsonNodes, "A2UI payload or data model exceeds its nesting or item limit.");
    addBytes(8);
    if (value.is_object()) {
      for (auto item = value.begin(); item != value.end(); ++item) {
        require(item.key().size() <= kMaxText && item.key().find('\0') == std::string::npos,
                "A2UI object has an invalid or oversized key.");
        addBytes(item.key().size());
        check(item.value(), depth + 1);
      }
    } else if (value.is_array()) {
      for (const auto& item : value) check(item, depth + 1);
    } else if (value.is_string()) {
      addBytes(text(value, kMaxText).size());
    } else {
      require(!value.is_binary() && !value.is_discarded() &&
              (!value.is_number_float() || std::isfinite(value.get<double>())), "A2UI data must contain finite JSON values.");
    }
  }
};

std::vector<std::string> pointerTokens(std::string_view pointer) {
  require(!pointer.empty() && pointer.front() == '/', "A2UI bindings and updates require an absolute JSON Pointer.");
  // The protocol uses "/" to denote the entire model.
  if (pointer == "/") return {};
  std::vector<std::string> tokens;
  pointer.remove_prefix(1);
  while (true) {
    require(tokens.size() < kMaxDepth, "A2UI JSON Pointer exceeds the nesting limit.");
    const auto slash = pointer.find('/');
    const auto encoded = pointer.substr(0, slash);
    auto& token = tokens.emplace_back();
    for (std::size_t index = 0; index < encoded.size(); ++index) {
      const auto character = encoded[index];
      if (character != '~') {
        token.push_back(character);
        continue;
      }
      require(index + 1 < encoded.size(), "Invalid escape in A2UI JSON Pointer.");
      const auto escape = encoded[++index];
      require(escape == '0' || escape == '1', "Invalid escape in A2UI JSON Pointer.");
      token.push_back(escape == '0' ? '~' : '/');
    }
    if (slash == std::string_view::npos) break;
    pointer.remove_prefix(slash + 1);
  }
  return tokens;
}

std::optional<std::size_t> arrayIndex(std::string_view token) {
  if (token.empty() || (token.size() > 1 && token.front() == '0')) return std::nullopt;
  std::size_t index{};
  const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), index);
  if (error != std::errc{} || end != token.data() + token.size()) return std::nullopt;
  return index;
}

void validateModel(const Json& model) {
  require(model.is_object(), "The A2UI editor data model must be an object.");
  require(!model.contains("host"), "The /host data model namespace is read-only.");
  Budget{}.check(model);
}

void writeEntry(Json& model, const std::vector<std::string>& tokens, const Json& value) {
  if (tokens.empty()) {
    model = value.is_null() ? Json::object() : value;
    return;
  }
  require(tokens.front() != "host", "The /host data model namespace is read-only.");
  auto* node = &model;
  for (std::size_t index = 0; index + 1 < tokens.size(); ++index) {
    const auto& key = tokens[index];
    if (node->is_object()) {
      const auto entry = node->find(key);
      if (entry == node->end()) {
        if (value.is_null()) return;
        node = &((*node)[key] = Json::object());
      } else {
        node = &*entry;
      }
    } else if (node->is_array()) {
      const auto slot = arrayIndex(key);
      require(slot.has_value(), "Expected an array index in A2UI JSON Pointer.");
      if (*slot >= node->size() && value.is_null()) return;
      require(*slot < node->size(), "A2UI data update crosses an absent array element.");
      node = &(*node)[*slot];
    } else {
      throw std::invalid_argument("A2UI data update crosses a scalar value.");
    }
  }
  const auto& key = tokens.back();
  if (node->is_object()) {
    if (value.is_null()) node->erase(key);
    else (*node)[key] = value;
  } else if (node->is_array()) {
    const auto slot = arrayIndex(key);
    require(slot.has_value(), "Expected an array index in A2UI JSON Pointer.");
    if (value.is_null()) {
      if (*slot < node->size()) node->erase(*slot);
    } else if (*slot == node->size()) {
      node->push_back(value);
    } else {
      require(*slot < node->size(), "A2UI data update cannot create a sparse array.");
      (*node)[*slot] = value;
    }
  } else {
    throw std::invalid_argument("A2UI data update crosses a scalar value.");
  }
}

Binding parseBinding(const Json& value, bool numberAllowed, bool requirePath = false) {
  if (value.is_object()) {
    fields(value, {"@path"});
    const auto& path = text(value.at("@path"), kMaxLabel);
    const auto tokens = pointerTokens(path);
    if (requirePath)
      require(!tokens.empty() && tokens.front() != "host", "A2UI selection must bind a writable model field.");
    return {Json(), path};
  }
  require(!requirePath, "An A2UI selection requires an @path binding.");
  require(value.is_string() || (numberAllowed && value.is_number()), "Unsupported literal type for this A2UI component.");
  return {value, std::nullopt};
}

Component parseComponent(const Json& value, SurfaceProfile profile) {
  require(value.is_object() && value.contains("id") && value.contains("component"), "An A2UI component needs an id and type.");
  Component component;
  component.id = identifier(value.at("id"), false);
  const auto& type = text(value.at("component"), kMaxIdentifier);
  if (type == "Text") {
    fields(value, {"id", "component", "text"}, {"@accessibility"});
    component.type = ComponentType::Text;
    component.value = parseBinding(value.at("text"), false);
    if (const auto accessibility = value.find("@accessibility"); accessibility != value.end()) {
      fields(*accessibility, {"description"});
      component.accessibilityDescription = text(accessibility->at("description"), kMaxLabel);
    }
  } else if (type == "Row" || type == "Column") {
    fields(value, {"id", "component", "children"});
    component.type = type == "Row" ? ComponentType::Row : ComponentType::Column;
    const auto& children = value.at("children");
    require(children.is_array() && children.size() <= kMaxComponents, "A2UI layouts require a bounded array of child IDs.");
    std::set<std::string_view, std::less<>> childIds;
    for (const auto& child : children) {
      const auto& id = identifier(child, false);
      require(childIds.insert(id).second, "An A2UI layout cannot repeat a child ID.");
      component.children.push_back(id);
    }
  } else if (type == "Value") {
    fields(value, {"id", "component", "label", "value"}, {"unit"});
    component.type = ComponentType::Value;
    component.label = label(value.at("label"));
    component.value = parseBinding(value.at("value"), true);
    if (const auto unit = value.find("unit"); unit != value.end())
      component.unit = text(*unit, kMaxIdentifier);
  } else if (type == "Select") {
    fields(value, {"id", "component", "label", "value", "options"});
    component.type = ComponentType::Select;
    component.label = label(value.at("label"));
    component.value = parseBinding(value.at("value"), false, true);
    const auto& options = value.at("options");
    require(options.is_array() && !options.empty() && options.size() <= kMaxChoices,
            "An A2UI selection needs a bounded array of choices.");
    std::set<std::string_view, std::less<>> values;
    for (const auto& option : options) {
      fields(option, {"label", "value"});
      const auto& choice = text(option.at("value"), kMaxLabel);
      require(values.insert(choice).second, "A2UI selection options must have distinct values.");
      component.options.push_back({label(option.at("label")), choice});
    }
  } else if (type == "NumberInput" && profile == SurfaceProfile::LocalLightEdit) {
    fields(value, {"id", "component", "label", "value", "minimum", "maximum"}, {"unit"});
    component.type = ComponentType::NumberInput;
    component.label = label(value.at("label"));
    component.value = parseBinding(value.at("value"), false, true);
    require(value.at("minimum").is_number() && value.at("maximum").is_number(),
            "A2UI numeric bounds must be numbers.");
    const NumericRange range{value.at("minimum").get<double>(), value.at("maximum").get<double>()};
    require(std::isfinite(range.minimum) && std::isfinite(range.maximum) && range.minimum <= range.maximum,
            "A2UI numeric bounds must be finite and ordered.");
    component.range = range;
    if (const auto unit = value.find("unit"); unit != value.end())
      component.unit = text(*unit, kMaxIdentifier);
  } else if (type == "Button") {
    if (profile == SurfaceProfile::LocalLightEdit)
      fields(value, {"id", "component", "label", "action"}, {"enabled"});
    else
      fields(value, {"id", "component", "label", "action"});
    component.type = ComponentType::Button;
    component.label = label(value.at("label"));
    const auto& action = value.at("action");
    fields(action, {"functionCall"});
    const auto& call = action.at("functionCall");
    fields(call, {"@call"});
    const auto& name = text(call.at("@call"), kMaxIdentifier);
    if (profile == SurfaceProfile::Editor && name == "refreshGpuTimings")
      component.action = Action::RefreshGpuTimings;
    if (profile == SurfaceProfile::LocalLightEdit) {
      if (name == "previewLightIntensity") component.action = Action::PreviewLightIntensity;
      else if (name == "reviseLightIntensity") component.action = Action::ReviseLightIntensity;
      else if (name == "applyLightIntensity") component.action = Action::ApplyLightIntensity;
      else if (name == "rejectLightIntensity") component.action = Action::RejectLightIntensity;
      if (const auto enabled = value.find("enabled"); enabled != value.end()) {
        require(enabled->is_boolean(), "Expected an A2UI button enable flag.");
        component.enabled = enabled->get<bool>();
      }
    }
    require(component.action.has_value(), "Unsupported A2UI button action.");
  } else {
    throw std::invalid_argument("Unsupported A2UI component: " + type);
  }
  return component;
}

using Depths = std::map<std::string_view, std::size_t, std::less<>>;

std::size_t validateDepth(const Components& components, const Component& component, Depths& depths, std::size_t depth) {
  require(depth <= kMaxDepth, "A2UI component graph exceeds the nesting limit.");
  const auto [entry, inserted] = depths.try_emplace(component.id, 0);
  if (!inserted) {
    require(entry->second != 0, "A2UI component graph contains a cycle.");
    require(depth + entry->second - 1 <= kMaxDepth, "A2UI component graph exceeds the nesting limit.");
    return entry->second;
  }
  std::size_t height = 1;
  for (const auto& child : component.children) {
    const auto found = components.find(child);
    require(found != components.end(), "A2UI layout references an unknown component.");
    require(child != "root", "The A2UI root cannot be a layout child.");
    height = std::max(height, 1 + validateDepth(components, found->second, depths, depth + 1));
  }
  entry->second = height;
  return height;
}

void validateTree(const Components& components, const Component& component,
                  std::set<std::string_view, std::less<>>& visited) {
  require(visited.insert(component.id).second, "An A2UI component has more than one place in the rendered tree.");
  for (const auto& child : component.children) validateTree(components, components.at(child), visited);
}

void updateComponents(Components& components, const Json& update, SurfaceProfile profile) {
  require(update.is_array() && !update.empty() && update.size() <= kMaxComponents,
          "Expected a nonempty, bounded A2UI component array.");
  std::set<std::string, std::less<>> defined;
  for (const auto& row : update) {
    auto component = parseComponent(row, profile);
    const auto [id, inserted] = defined.insert(component.id);
    require(inserted, "An A2UI update defines the same component more than once.");
    components.insert_or_assign(*id, std::move(component));
    require(components.size() <= kMaxComponents, "A2UI surface has too many components.");
  }
  Depths depths;
  for (const auto& [id, component] : components) {
    if (!depths.contains(id)) validateDepth(components, component, depths, 1);
  }
  if (const auto root = components.find("root"); root != components.end()) {
    std::set<std::string_view, std::less<>> visited;
    validateTree(components, root->second, visited);
  }
}

} // namespace

std::uint64_t SurfaceStore::beginSession() {
  if (generation_ == std::numeric_limits<std::uint64_t>::max())
    throw std::overflow_error("A2UI session generation exhausted.");
  cancelSession();
  active_ = true;
  return ++generation_;
}

void SurfaceStore::cancelSession() {
  active_ = false;
  surfaces_.clear();
  lastError_.clear();
}

bool SurfaceStore::fail(std::string message) {
  lastError_ = std::move(message);
  return false;
}

bool SurfaceStore::checkSession(std::uint64_t generation) {
  if (!active_ || generation != generation_) return fail("Ignored a stale or canceled A2UI session update.");
  return true;
}

bool SurfaceStore::apply(std::uint64_t generation, const Json& message) {
  if (!checkSession(generation)) return false;
  try {
    Budget{}.check(message);
    require(message.is_object() && message.size() == 2 && message.contains("version") && message.at("version") == "1.0",
            "Expected one A2UI 1.0 message.");
    auto envelope = message.begin();
    if (envelope.key() == "version") ++envelope;
    const auto& kind = envelope.key();
    const auto& body = envelope.value();
    if (kind == "createSurface") {
      fields(body, {"surfaceId", "catalogId"}, {"dataModel", "components"});
      const auto& id = identifier(body.at("surfaceId"), true);
      const auto catalog = profile_ == SurfaceProfile::LocalLightEdit ? kLocalLightEditCatalogId : kCatalogId;
      require(text(body.at("catalogId"), kMaxText) == catalog, "Unsupported A2UI catalog.");
      require(!surfaces_.contains(id), "An A2UI surface with this ID already exists.");
      require(surfaces_.size() < kMaxSurfaces, "Too many active A2UI surfaces.");
      Surface surface;
      surface.id = id;
      if (const auto model = body.find("dataModel"); model != body.end()) {
        validateModel(*model);
        surface.dataModel = *model;
      }
      if (const auto components = body.find("components"); components != body.end())
        updateComponents(surface.components, *components, profile_);
      require(surfaceGeneration_ != std::numeric_limits<std::uint64_t>::max(), "A2UI surface generation exhausted.");
      surface.generation = surfaceGeneration_ + 1;
      surfaces_.emplace(id, std::move(surface));
      ++surfaceGeneration_;
    } else {
      if (kind == "updateComponents") fields(body, {"surfaceId", "components"});
      else if (kind == "updateDataModel") fields(body, {"surfaceId", "value"}, {"path"});
      else if (kind == "deleteSurface") fields(body, {"surfaceId"});
      else return fail("Unsupported A2UI message: " + kind.substr(0, kMaxIdentifier));
      const auto& id = identifier(body.at("surfaceId"), true);
      const auto current = surfaces_.find(id);
      require(current != surfaces_.end(), "A2UI update references an unknown surface.");
      if (kind == "updateComponents") {
        auto candidate = current->second.components;
        updateComponents(candidate, body.at("components"), profile_);
        current->second.components = std::move(candidate);
      } else if (kind == "updateDataModel") {
        const auto path = body.find("path");
        const auto tokens = pointerTokens(path == body.end() ? "/" : text(*path, kMaxLabel));
        auto candidate = current->second.dataModel;
        writeEntry(candidate, tokens, body.at("value"));
        validateModel(candidate);
        current->second.dataModel = std::move(candidate);
      } else {
        surfaces_.erase(current);
      }
    }
  } catch (const std::invalid_argument& error) {
    return fail(error.what());
  } catch (const Json::exception& error) {
    return fail(error.what());
  }
  lastError_.clear();
  return true;
}

bool SurfaceStore::setSelection(std::uint64_t generation, std::string_view surfaceId,
                                std::string_view componentId, std::string_view value) {
  if (!checkSession(generation)) return false;
  const auto surface = surfaces_.find(surfaceId);
  if (surface == surfaces_.end()) return fail("A2UI selection references an unknown surface.");
  const auto entry = surface->second.components.find(componentId);
  if (entry == surface->second.components.end() || entry->second.type != ComponentType::Select)
    return fail("A2UI selection references an unknown selection control.");
  const auto& select = entry->second;
  if (std::ranges::none_of(select.options, [value](const Option& option) { return option.value == value; }))
    return fail("A2UI selection is not a declared choice.");
  return setControlValue(surface->second, select, value);
}

bool SurfaceStore::setNumberDraft(std::uint64_t generation, std::string_view surfaceId,
                                  std::string_view componentId, std::string_view value) {
  if (!checkSession(generation)) return false;
  const auto surface = surfaces_.find(surfaceId);
  if (surface == surfaces_.end()) return fail("A2UI numeric input references an unknown surface.");
  const auto entry = surface->second.components.find(componentId);
  if (entry == surface->second.components.end() || entry->second.type != ComponentType::NumberInput)
    return fail("A2UI numeric input references an unknown control.");
  if (value.size() > kMaxNumberDraft || value.find('\0') != std::string_view::npos) {
    (void)setControlValue(surface->second, entry->second, {});
    return fail("A2UI numeric input exceeds its field limit or contains NUL.");
  }
  return setControlValue(surface->second, entry->second, value);
}

bool SurfaceStore::setControlValue(Surface& surface, const Component& component, std::string_view value) {
  try {
    auto candidate = surface.dataModel;
    writeEntry(candidate, pointerTokens(*component.value.path), std::string(value));
    validateModel(candidate);
    surface.dataModel = std::move(candidate);
  } catch (const std::invalid_argument& error) {
    return fail(error.what());
  } catch (const Json::exception& error) {
    return fail(error.what());
  }
  lastError_.clear();
  return true;
}

std::optional<Action> SurfaceStore::activate(std::uint64_t generation, std::string_view surfaceId,
                                             std::string_view componentId) {
  if (!checkSession(generation)) return std::nullopt;
  const auto surface = surfaces_.find(surfaceId);
  if (surface != surfaces_.end()) {
    const auto entry = surface->second.components.find(componentId);
    if (entry != surface->second.components.end() && entry->second.type == ComponentType::Button) {
      if (!entry->second.enabled) {
        lastError_ = "A2UI action is disabled.";
        return std::nullopt;
      }
      lastError_.clear();
      return entry->second.action;
    }
  }
  lastError_ = "A2UI activation references an unknown button.";
  return std::nullopt;
}

void SurfaceStore::setGpuPassSumMs(std::optional<double> milliseconds) {
  if (milliseconds && std::isfinite(*milliseconds) && *milliseconds >= 0.0) gpuPassSumMs_ = *milliseconds;
  else gpuPassSumMs_ = nullptr;
}

const Json* SurfaceStore::resolve(const Surface& surface, const Binding& binding) const {
  if (!binding.path) return binding.literal.is_null() ? nullptr : &binding.literal;
  if (*binding.path == kHostTimingPath) return gpuPassSumMs_.is_null() ? nullptr : &gpuPassSumMs_;
  if (*binding.path == "/") return &surface.dataModel;
  try {
    const Json* node = &surface.dataModel;
    for (const auto& token : pointerTokens(*binding.path)) {
      if (node->is_object()) {
        const auto entry = node->find(token);
        if (entry == node->end()) return nullptr;
        node = &*entry;
      } else if (node->is_array()) {
        const auto slot = arrayIndex(token);
        if (!slot || *slot >= node->size()) return nullptr;
        node = &(*node)[*slot];
      } else {
        return nullptr;
      }
    }
    return node->is_null() ? nullptr : node;
  } catch (const std::invalid_argument&) {
    return nullptr;
  }
}

} // namespace container::ui::a2ui
