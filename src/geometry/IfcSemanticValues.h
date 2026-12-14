#pragma once

#include "IfcIdsEntityLayout.h"
#include "IfcStepTypes.h"

#include <algorithm>
#include <charconv>
#include <optional>
#include <utility>

// Both IDS validation and takeoff use the same schema metadata, case-preserving
// STEP strings and exact typed values. Neither requires tessellation.
namespace container::geometry::ifc::detail::semantic {

using Kind = StepValue::Kind;
inline constexpr size_t kMaxStringBytes = 64u * 1024u;

inline std::optional<size_t> schemaIndex(std::string_view schema) {
  if (schema == "IFC2X3" || schema == "IFC2X3_TC1")
    return 0;
  if (schema == "IFC4" || schema == "IFC4_ADD2_TC1")
    return 1;
  if (schema == "IFC4X3_ADD2")
    return 2;
  return std::nullopt;
}

inline const IdsEntityLayout* entityLayout(std::string_view name, size_t schema) {
  const auto& rows = idsEntityLayouts;
  const auto it = std::ranges::lower_bound(rows, name, {}, &IdsEntityLayoutRow::entity);
  if (it == std::end(rows) || it->entity != name || it->schemas[schema].predefinedType == -2)
    return nullptr;
  return &it->schemas[schema];
}

inline const StepValue* arg(const Entity& entity, size_t index) {
  return index < entity.args.list.size() ? &entity.args.list[index] : nullptr;
}

inline bool omitted(const StepValue* arg) {
  return arg && arg->kind == Kind::Omitted;
}

inline bool appendCodePoint(std::string& text, uint32_t point) {
  if (!point || point > 0x10ffff || (point >= 0xd800 && point <= 0xdfff))
    return false;
  if (point < 0x80) {
    text.push_back(static_cast<char>(point));
    return true;
  }
  const unsigned bytes = point < 0x800 ? 2 : point < 0x10000 ? 3 : 4;
  constexpr std::array prefix{0, 0, 0xc0, 0xe0, 0xf0};
  text.push_back(static_cast<char>(prefix[bytes] | (point >> (6 * (bytes - 1)))));
  for (unsigned i = bytes - 1; i > 0; --i)
    text.push_back(static_cast<char>(0x80 | ((point >> (6 * (i - 1))) & 0x3f)));
  return true;
}

inline std::optional<uint32_t> hexCode(std::string_view text) {
  uint32_t code{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), code, 16);
  if (error != std::errc{} || end != text.data() + text.size())
    return std::nullopt;
  return code;
}

inline bool appendHexString(std::string& decoded, std::string_view encoded, size_t width) {
  if (encoded.empty() || encoded.size() % width)
    return false;
  while (!encoded.empty()) {
    auto code = hexCode(encoded.substr(0, width));
    encoded.remove_prefix(width);
    if (!code)
      return false;
    if (width == 4 && *code >= 0xd800 && *code <= 0xdbff) {
      if (encoded.size() < width)
        return false;
      const auto low = hexCode(encoded.substr(0, width));
      if (!low || *low < 0xdc00 || *low > 0xdfff)
        return false;
      encoded.remove_prefix(width);
      code = 0x10000 + ((*code - 0xd800) << 10) + (*low - 0xdc00);
    }
    if (!appendCodePoint(decoded, *code))
      return false;
  }
  return true;
}

inline bool validUtf8(std::string_view text) {
  while (!text.empty()) {
    const auto head = static_cast<unsigned char>(text.front());
    if (!head)
      return false;
    if (head < 0x80) {
      text.remove_prefix(1);
      continue;
    }
    const size_t count = head >= 0xc2 && head <= 0xdf ? 2 :
                         head >= 0xe0 && head <= 0xef ? 3 :
                         head >= 0xf0 && head <= 0xf4 ? 4 : 0;
    if (!count || count > text.size())
      return false;
    uint32_t code = head & (0x7f >> count);
    for (size_t i = 1; i < count; ++i) {
      const auto continuation = static_cast<unsigned char>(text[i]);
      if ((continuation & 0xc0) != 0x80)
        return false;
      code = (code << 6) | (continuation & 0x3f);
    }
    constexpr std::array minValue{0, 0, 0x80, 0x800, 0x10000};
    if (code < static_cast<uint32_t>(minValue[count]) || code > 0x10ffff ||
        (code >= 0xd800 && code <= 0xdfff))
      return false;
    text.remove_prefix(count);
  }
  return true;
}

// Preserve original case and decode STEP escapes before evaluating strings.
inline std::optional<std::string> stringValue(const StepValue* value) {
  if (!value || value->kind != Kind::String || value->text.size() > kMaxStringBytes)
    return std::nullopt;
  std::string_view text(value->text);
  if (text.find('\\') == std::string_view::npos)
    return validUtf8(text) ? std::optional{value->text} : std::nullopt;
  std::string result;
  while (!text.empty()) {
    const size_t marker = text.find('\\');
    result += text.substr(0, marker);
    if (marker == std::string_view::npos)
      break;
    text.remove_prefix(marker);
    if (text.starts_with("\\\\")) {
      result.push_back('\\');
      text.remove_prefix(2);
    } else if (text.starts_with("\\X2\\") || text.starts_with("\\X4\\")) {
      const size_t width = text[2] == '2' ? 4 : 8;
      const size_t end = text.find("\\X0\\", 4);
      if (end == std::string_view::npos || !appendHexString(result, text.substr(4, end - 4), width))
        return std::nullopt;
      text.remove_prefix(end + 4);
    } else if (text.starts_with("\\X\\") && text.size() >= 5) {
      const auto point = hexCode(text.substr(3, 2));
      if (!point || !appendCodePoint(result, *point))
        return std::nullopt;
      text.remove_prefix(5);
    } else if (text.starts_with("\\PA\\")) {
      text.remove_prefix(4);
    } else if (text.starts_with("\\S\\") && text.size() >= 4 && static_cast<unsigned char>(text[3]) < 0x80) {
      if (!appendCodePoint(result, static_cast<unsigned char>(text[3]) + 128u))
        return std::nullopt;
      text.remove_prefix(4);
    } else {
      return std::nullopt;
    }
  }
  return validUtf8(result) ? std::optional{std::move(result)} : std::nullopt;
}

inline void appendRefs(const StepValue* value, std::vector<uint32_t>& refs, bool& complete) {
  if (!value || value->kind != Kind::List || !value->text.empty()) {
    complete = false;
    return;
  }
  for (const auto& ref : value->list) {
    if (ref.kind == Kind::Ref && ref.ref)
      refs.push_back(ref.ref);
    else
      complete = false;
  }
}

inline void appendSetSelect(const StepValue* value, std::vector<uint32_t>& refs, bool& complete) {
  if (value && value->kind == Kind::Ref && value->ref) {
    refs.push_back(value->ref);
  } else if (value && value->kind == Kind::List && value->text == "IFCPROPERTYSETDEFINITIONSET" &&
             value->list.size() == 1) {
    appendRefs(&value->list.front(), refs, complete);
  } else {
    complete = false;
  }
}

inline std::string_view quantityDataType(std::string_view entity) {
  constexpr std::pair<std::string_view, std::string_view> types[] = {
      {"IFCQUANTITYAREA", "IFCAREAMEASURE"}, {"IFCQUANTITYCOUNT", "IFCCOUNTMEASURE"},
      {"IFCQUANTITYLENGTH", "IFCLENGTHMEASURE"}, {"IFCQUANTITYNUMBER", "IFCNUMERICMEASURE"},
      {"IFCQUANTITYTIME", "IFCTIMEMEASURE"}, {"IFCQUANTITYVOLUME", "IFCVOLUMEMEASURE"},
      {"IFCQUANTITYWEIGHT", "IFCMASSMEASURE"}};
  const auto type = std::ranges::find(types, entity, &std::pair<std::string_view, std::string_view>::first);
  return type == std::end(types) ? std::string_view{} : type->second;
}

} // namespace container::geometry::ifc::detail::semantic
