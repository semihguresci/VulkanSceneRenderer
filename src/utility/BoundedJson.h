#pragma once

// Private CPU reader. Format owners select budgets and translate failures.
#include "MetadataPolicy.h"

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

// Only resource budgets change. Depth, key and schema constraints still apply.
inline Limits forLaunch(Limits limits) {
  if (trustedMetadata()) {
    limits.bytes = std::string{}.max_size();
    limits.events = std::string_view::npos;
  }
  return limits;
}

enum class Failure { Io, Size, Syntax, Nesting, Events, KeyLength, Duplicate, Fields };

struct Error : std::runtime_error {
  Failure reason;
  Error(Failure category, const std::string& detail) : std::runtime_error(detail), reason(category) {}
};

inline void checkSize(std::uintmax_t size, std::size_t limit) {
  if (size > limit || size > static_cast<std::uintmax_t>((std::numeric_limits<std::streamsize>::max)()))
    throw Error(Failure::Size, "JSON exceeds " + std::to_string(limit) + " bytes" + metadataHint);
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

// Validate the input before building the DOM. The DOM callback parser scans
// previously accepted siblings after every object, which is quadratic for
// large source arrays. SAX checks and plain DOM parsing use the same bytes.
class Preflight final : public nlohmann::json_sax<Json> {
 public:
  explicit Preflight(const Limits& limits) : limits_(limits) {}

  bool null() override { return event(); }
  bool boolean(bool) override { return event(); }
  bool number_integer(number_integer_t) override { return event(); }
  bool number_unsigned(number_unsigned_t) override { return event(); }
  bool number_float(number_float_t, const string_t&) override { return event(); }
  bool string(string_t&) override { return event(); }
  bool binary(binary_t&) override { return event(); }

  bool start_array(std::size_t) override {
    event();
    ++depth_;
    return true;
  }
  bool end_array() override {
    --depth_;
    return event();
  }
  bool start_object(std::size_t) override {
    event();
    ++depth_;
    keys_.emplace_back();
    return true;
  }
  bool end_object() override {
    keys_.pop_back();
    --depth_;
    return event();
  }
  bool key(string_t& key) override {
    event();
    if (key.size() > limits_.keyBytes) reject(Failure::KeyLength, "JSON field name too long");
    if (!keys_.back().insert(key).second)
      reject(Failure::Duplicate, "duplicate JSON field " + (key.size() <= 64 ? Json(key).dump() : "(long key)"));
    if (keys_.back().size() > limits_.fields) reject(Failure::Fields, "too many JSON fields");
    return true;
  }
  bool parse_error(std::size_t position, const std::string&, const Json::exception&) override {
    // The parser's what() may contain invalid UTF-8 from the document.
    throw Error(Failure::Syntax, "malformed JSON at byte " + std::to_string(position));
  }

 private:
  const Limits& limits_;
  std::vector<std::set<std::string>> keys_;
  int depth_{};
  std::size_t events_{};

  [[noreturn]] void reject(Failure reason, const std::string& message) const {
    throw Error(reason, message + " at event " + std::to_string(events_) + " (byte offset unavailable)");
  }
  bool event() {
    if (++events_ > limits_.events) reject(Failure::Events, std::string("JSON entry limit exceeded") + metadataHint);
    if (depth_ > limits_.depth) reject(Failure::Nesting, "excessive JSON nesting");
    return true;
  }
};

inline Json parse(std::string_view bytes, const Limits& limits) {
  checkSize(bytes.size(), limits.bytes);
  if (const auto nul = bytes.find('\0'); nul != std::string_view::npos)
    throw Error(Failure::Syntax, "unexpected NUL byte at byte " + std::to_string(nul + 1));
  Preflight checks(limits);
  if (!Json::sax_parse(bytes, &checks)) throw Error(Failure::Syntax, "malformed JSON (byte offset unavailable)");
  return Json::parse(bytes);
}

} // namespace container::util::bounded_json
