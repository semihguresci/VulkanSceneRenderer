#include "BoundedJson.h"

#include <gtest/gtest.h>

#include <sstream>

namespace container::util::bounded_json {
namespace {

constexpr Limits limits{128, 10, 64, 4, 2};

void rejects(std::string_view input, Failure reason, std::string_view location, Limits policy = limits) {
  try {
    (void)parse(input, policy);
    FAIL() << "Accepted invalid JSON";
  } catch (const Error& error) {
    EXPECT_EQ(error.reason, reason);
    EXPECT_TRUE(std::string_view(error.what()).contains(location)) << error.what();
  }
}

TEST(BoundedJson, ChecksObservedLengthAndReadErrorsBeforeParsing) {
  std::string padded = "{}";
  padded.resize(limits.bytes, ' ');
  std::istringstream input(padded);
  EXPECT_TRUE(parse(readBytes(input, padded.size(), limits), limits).is_object());
  std::istringstream tooLarge(padded + " ");
  EXPECT_THROW(readBytes(tooLarge, padded.size() + 1, limits), Error);
  EXPECT_EQ(tooLarge.tellg(), 0);
  rejects(padded + " ", Failure::Size, "128 bytes");
  for (auto size : {1u, 3u}) {
    std::istringstream changed("{}");
    EXPECT_THROW(readBytes(changed, size, limits), Error);
  }
  std::istringstream failed("{}");
  failed.setstate(std::ios::badbit);
  EXPECT_THROW(readBytes(failed, 2, limits), Error);
}

TEST(BoundedJson, DetectsFailureDuringTrailingByteProbe) {
  struct Fault final : std::stringbuf {
    Fault() : std::stringbuf("{}", std::ios::in) {}
    int_type underflow() override { throw std::ios_base::failure("read failed"); }
  } buffer;
  std::istream input(&buffer);
  EXPECT_THROW(readBytes(input, 2, limits), Error);
  EXPECT_TRUE(input.bad());
}

TEST(BoundedJson, ChecksDecodedKeysWithinEachObject) {
  EXPECT_TRUE(parse(R"([{"x":{"x":1}},{"x":2,"y":3}])", limits).is_array());
  rejects(R"({"x":1,"\u0078":2})", Failure::Duplicate, R"("x")");
  rejects(R"([{"x":1},{"x":2,"x":3}])", Failure::Duplicate, "event");
  rejects(R"({"x":{"y":{"id":1,"id":2}}})", Failure::Duplicate, R"("id")");
  EXPECT_TRUE(parse(R"({"\u00e9\u00e9":1})", limits).is_object());
  rejects(R"({"\u00e9\u00e9a":1})", Failure::KeyLength, "event");
  rejects(R"({"x":0,"y":1,"z":2})", Failure::Fields, "event");
}

TEST(BoundedJson, EnforcesInclusiveDepthAndEventCounts) {
  const auto nested = [](int levels) {
    return std::string(levels, '[') + "0" + std::string(levels, ']');
  };
  EXPECT_TRUE(parse(nested(10), limits).is_array());
  rejects(nested(11), Failure::Nesting, "event 12");
  rejects(R"({"a":{"b":{"c":{}}}})", Failure::Nesting, "event", Limits{128, 2, 64});
  EXPECT_TRUE(parse(R"({"a":[1]})", Limits{128, 2, 6}).is_object());
  rejects(R"({"a":[1]})", Failure::Events, "event 6", Limits{128, 2, 5});
}

TEST(BoundedJson, RejectsInvalidInputAndPreservesIntegerTypes) {
  rejects("{", Failure::Syntax, "byte 2");
  rejects("{}{}", Failure::Syntax, "byte 3");
  rejects(std::string("{}\0{}", 5), Failure::Syntax, "byte 3");
  rejects("\"\xff\"", Failure::Syntax, "byte 2");
  rejects("1e1000", Failure::Syntax, "offset unavailable");
  EXPECT_EQ(parse("18446744073709551615", limits).get<std::uint64_t>(), UINT64_MAX);
  EXPECT_EQ(parse("-9223372036854775808", limits).get<std::int64_t>(), INT64_MIN);
  EXPECT_TRUE(parse("18446744073709551616", limits).is_number_float());
}

} // namespace
} // namespace container::util::bounded_json
