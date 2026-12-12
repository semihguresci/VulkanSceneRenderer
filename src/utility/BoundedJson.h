#pragma once

// Private CPU reader. Format owners select budgets and translate failures.
#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace container::util::bounded_json {

using Json = nlohmann::json;

struct Limits {
  std::size_t bytes;
  int depth;  // Inclusive nlohmann callback depth, including keys and scalar values.
  std::size_t events;
  std::size_t keyBytes = std::string_view::npos;
  std::size_t fields = std::string_view::npos;
};

enum class Failure { Io, Size, Syntax, Nesting, Events, KeyLength, Duplicate, Fields };

struct Error : std::runtime_error {
  Failure reason;
  Error(Failure category, const std::string& detail) : std::runtime_error(detail), reason(category) {}
};

inline void checkSize(std::uintmax_t size, std::size_t limit) {
  if (size > limit || size > static_cast<std::uintmax_t>((std::numeric_limits<std::streamsize>::max)()))
    throw Error(Failure::Size, "JSON exceeds " + std::to_string(limit) + " bytes");
}

// Borrow a binary stream at the first byte. Read the observed extent once and
// verify EOF, including stream errors that also return the EOF sentinel.
inline std::string readBytes(std::istream& input, std::uintmax_t size, const Limits& limits) {
  checkSize(size, limits.bytes);
  std::string bytes(static_cast<std::size_t>(size), '\0');
  try {
    if (!input.read(bytes.data(), static_cast<std::streamsize>(size)) ||
        input.peek() != std::char_traits<char>::eof() || input.bad())
      throw Error(Failure::Io, "file changed or could not be read completely");
  } catch (const std::ios_base::failure&) {
    throw Error(Failure::Io, "file could not be read completely");
  }
  return bytes;
}

inline std::string readFile(const std::filesystem::path& path, const Limits& limits,
                            std::optional<std::uintmax_t> expected = {}) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) throw Error(Failure::Io, "file could not be opened");
  const std::streamoff size = input.tellg();
  if (size < 0) throw Error(Failure::Io, "file size could not be read");
  if (expected && *expected != static_cast<std::uintmax_t>(size))
    throw Error(Failure::Io, "file size changed before reading");
  input.seekg(0);
  return readBytes(input, static_cast<std::uintmax_t>(size), limits);
}

inline Json parse(std::string_view bytes, const Limits& limits) {
  checkSize(bytes.size(), limits.bytes);
  if (const auto nul = bytes.find('\0'); nul != std::string_view::npos)
    throw Error(Failure::Syntax, "unexpected NUL byte at byte " + std::to_string(nul + 1));

  std::vector<std::set<std::string>> keys;
  std::size_t events{};
  const auto reject = [&](Failure reason, const std::string& message) {
    throw Error(reason, message + " at event " + std::to_string(events) + " (byte offset unavailable)");
  };
  const auto check = [&](int depth, Json::parse_event_t event, Json& value) {
    if (++events > limits.events) reject(Failure::Events, "JSON entry limit exceeded");
    if (depth < 0 || depth > limits.depth) reject(Failure::Nesting, "excessive JSON nesting");
    if (event == Json::parse_event_t::object_start) keys.emplace_back();
    if (event == Json::parse_event_t::object_end) keys.pop_back();
    if (event == Json::parse_event_t::key) {
      const auto& key = value.get_ref<const std::string&>();
      if (key.size() > limits.keyBytes) reject(Failure::KeyLength, "JSON field name too long");
      if (!keys.back().insert(key).second)
        reject(Failure::Duplicate, "duplicate JSON field " + (key.size() <= 64 ? value.dump() : "(long key)"));
      if (keys.back().size() > limits.fields) reject(Failure::Fields, "too many JSON fields");
    }
    return true;
  };
  try {
    return Json::parse(bytes, check);
  } catch (const Json::parse_error& error) {
    // The parser's what() may contain invalid UTF-8 from the document.
    throw Error(Failure::Syntax, "malformed JSON at byte " + std::to_string(error.byte));
  } catch (const Json::exception& error) {
    throw Error(Failure::Syntax, "malformed JSON (parser error " + std::to_string(error.id) +
                                ", byte offset unavailable)");
  }
}

} // namespace container::util::bounded_json
