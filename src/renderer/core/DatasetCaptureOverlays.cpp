#include "Container/utility/DatasetCaptureOverlays.h"

#include "Container/utility/DatasetCaptureReview.h"
#include "Container/utility/Platform.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace container::dataset {
namespace {

using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr std::array<std::string_view, 3> splitNames{"train", "val", "test"};
constexpr uint32_t maxFramePixels = 8'388'608;

void require(bool condition, std::string_view message) {
  if (!condition) throw std::invalid_argument(std::string(message));
}

uint64_t natural(const Json& value, std::string_view field, uint64_t maximum = UINT64_MAX) {
  require(value.is_number_unsigned() || (value.is_number_integer() && value.get<int64_t>() >= 0),
      std::string(field) + " must be a nonnegative integer");
  const auto number = value.get<uint64_t>();
  require(number <= maximum, std::string(field) + " exceeds its limit");
  return number;
}

uint64_t fieldNumber(const Json& record, std::string_view field, uint64_t maximum = UINT64_MAX) {
  require(record.contains(field), "Missing field " + std::string(field));
  return natural(record.at(field), field, maximum);
}

std::string fieldText(const Json& record, std::string_view field) {
  require(record.contains(field) && record.at(field).is_string(), "Expected string field " + std::string(field));
  return record.at(field).get<std::string>();
}

fs::path exportFile(const fs::path& root, std::string_view name) {
  const auto path = fs::canonical(root / util::pathFromUtf8(name));
  const auto inside = path.lexically_relative(root);
  require(!inside.empty() && !inside.has_root_path() && *inside.begin() != ".." && fs::is_regular_file(path),
      "Expected a file inside the export directory: " + std::string(name));
  return path;
}

struct Split {
  std::string name;
  std::string coco;
  uint64_t frames{};
  uint64_t annotations{};
};

std::array<Split, splitNames.size()> readReceipt(const fs::path& root, const CaptureReviewFrame& frame) {
  const auto path = exportFile(root, "export.json");
  require(fs::file_size(path) <= 64 * 1024, "Annotation export receipt is too large");
  std::ifstream input(path, std::ios::binary);
  require(bool(input), "Cannot open export.json");
  const auto receipt = Json::parse(input, [](int depth, auto, auto&) {
    require(depth <= 12, "Annotation export receipt is nested too deeply");
    return true;
  });
  require(fieldText(receipt, "schema") == "container.sensor-annotation-export" &&
          fieldNumber(receipt, "version") == 1, "Expected a version 1 Container annotation export");
  require(fieldText(receipt, "sourceKind") == frame.sourceKind, "Export source kind differs from the recording");
  require(fieldText(receipt, "imageOrigin") == "top-left" && fieldText(receipt, "imageColorSpace") == "sRGB",
      "Export must use top-left sRGB images");
  const auto frameCount = fieldNumber(receipt, "frameCount", UINT32_MAX);
  const auto annotationCount = fieldNumber(receipt, "annotationCount");
  require(frame.frameIndex < frameCount, "Export does not cover the recorded frame index");
  require(receipt.contains("splits") && receipt.at("splits").is_object() &&
          receipt.at("splits").size() == splitNames.size(), "Export must describe the train, val and test splits");
  const auto& splits = receipt.at("splits");
  std::array<Split, splitNames.size()> result;
  uint64_t framesSeen{}, annotationsSeen{};
  for (size_t i = 0; i < splitNames.size(); ++i) {
    const std::string split(splitNames[i]);
    require(splits.contains(split), "Missing export split " + split);
    auto& value = result[i];
    value.name = split;
    value.coco = fieldText(splits.at(split), "coco");
    require(value.coco == "annotations/instances_" + split + ".json", "Unexpected COCO path for " + split + " split");
    value.frames = fieldNumber(splits.at(split), "frameCount", frameCount - framesSeen);
    value.annotations = fieldNumber(splits.at(split), "annotationCount", annotationCount - annotationsSeen);
    require(value.frames || !value.annotations, "An empty split cannot have annotations");
    framesSeen += value.frames;
    annotationsSeen += value.annotations;
  }
  require(framesSeen == frameCount && annotationsSeen == annotationCount,
      "Export totals do not match the split counts");
  return result;
}

struct VisibleExtent {
  uint32_t classId{}, left{}, top{}, right{}, bottom{}, pixels{};
};

using Extents = std::map<uint32_t, VisibleExtent>;

Extents visibleExtents(const CaptureReviewFrame& frame) {
  Extents result;
  for (uint32_t y = 0; y < frame.height; ++y) {
    for (uint32_t x = 0; x < frame.width; ++x) {
      const auto offset = size_t(y) * frame.width + x;
      const auto instanceId = frame.instanceIds[offset];
      if (!instanceId) continue;
      const auto classId = frame.classIds[offset];
      auto& extent = result.try_emplace(instanceId, VisibleExtent{classId, x, y, x + 1, y + 1}).first->second;
      require(classId == extent.classId, "Recorded instance has conflicting class IDs");
      extent.left = std::min(extent.left, x);
      extent.top = std::min(extent.top, y);
      extent.right = std::max(extent.right, x + 1);
      extent.bottom = std::max(extent.bottom, y + 1);
      ++extent.pixels;
    }
  }
  return result;
}

class CocoFrameReader {
 public:
  CocoFrameReader(const fs::path& root, const Split& split, const CaptureReviewFrame& frame, const Extents& visible)
      : root_(root), split_(split), frame_(frame), visible_(visible), imageId_(uint64_t(frame.frameIndex) + 1) {
    categories_.reserve(frame.classNames.size());
    for (const auto& entry : frame.classNames) categories_.push_back(entry.first);
    seenCategories_.resize(categories_.size());
  }

  std::optional<std::vector<CaptureReviewBox>> read() {
    const auto path = exportFile(root_, split_.coco);
    std::ifstream input(path, std::ios::binary);
    require(bool(input), "Cannot read " + split_.coco);
    const bool complete = Json::sax_parse(input, this);
    if (frameAbsent_) return std::nullopt;
    require(complete && seenSections_ == 7 && targetSeen_, "COCO document is missing required image data");
    require(imageCount_ == split_.frames && annotationCount_ == split_.annotations,
        "COCO image or annotation count differs from export.json");
    require(std::ranges::all_of(seenCategories_, [](bool seen) { return seen; }),
        "COCO categories omit classes from the recording");
    require(boxes_.size() == visible_.size(), "COCO annotations omit recorded visible instances");
    std::ranges::sort(boxes_, {}, &CaptureReviewBox::instanceId);
    return std::move(boxes_);
  }

  bool start_object(size_t) { return begin(true); }
  bool start_array(size_t) { return begin(false); }

  bool key(Json::string_t& name) {
    auto& keys = scopes_.back().keys;
    require(keys.size() < 64 && name.size() <= 512, "COCO object exceeds its field limit");
    if (std::ranges::find(keys, name) != keys.end()) throw std::invalid_argument("Duplicate COCO field " + name);
    keys.push_back(std::move(name));
    return true;
  }

  bool end_object() {
    if (scopes_.back().node == Node::Record) {
      switch (scopes_[scopes_.size() - 2].node) {
        case Node::Images: checkImage(); break;
        case Node::Categories: checkCategory(); break;
        case Node::Annotations: checkAnnotation(); break;
        default: break;
      }
    }
    scopes_.pop_back();
    return true;
  }

  bool end_array() {
    const auto node = scopes_.back().node;
    scopes_.pop_back();
    if (node == Node::Images && !targetSeen_) {
      require(imageCount_ == split_.frames, "COCO image count differs from export.json");
      frameAbsent_ = true;
      return false;
    }
    return true;
  }

  bool null() { return scalar(nullptr); }
  bool boolean(bool value) { return scalar(value); }
  bool number_integer(Json::number_integer_t value) { return scalar(value); }
  bool number_unsigned(Json::number_unsigned_t value) {
    if (scopes_.empty() || scopes_.back().node != Node::Counts) return scalar(value);
    if (skipRuns_) return true;
    require(value <= maxFramePixels && runs_.size() <= maxFramePixels, "COCO mask RLE exceeds the sensor grid limit");
    runs_.push_back(static_cast<uint32_t>(value));
    return true;
  }
  bool number_float(Json::number_float_t value, const Json::string_t&) { return scalar(value); }
  bool string(Json::string_t& value) { return scalar(std::move(value)); }
  bool binary(Json::binary_t&) { throw std::invalid_argument("COCO export requires JSON text"); }

  bool parse_error(size_t offset, const std::string&, const Json::exception&) {
    throw std::invalid_argument("Invalid COCO JSON near byte " + std::to_string(offset));
  }

 private:
  enum class Node { Root, Images, Categories, Annotations, Record, Segmentation, Box, MaskSize, Counts, Ignore };
  struct Scope {
    Node node;
    std::vector<std::string> keys;
    [[nodiscard]] std::string_view field() const { return keys.empty() ? std::string_view{} : keys.back(); }
  };

  static Node section(std::string_view field) {
    if (field == "images") return Node::Images;
    if (field == "categories") return Node::Categories;
    if (field == "annotations") return Node::Annotations;
    return Node::Ignore;
  }

  static bool isSection(Node node) {
    return node == Node::Images || node == Node::Categories || node == Node::Annotations;
  }

  bool begin(bool object) {
    require(scopes_.size() < 16, "COCO document is nested too deeply");
    auto node = Node::Ignore;
    if (scopes_.empty()) {
      require(object, "Expected a COCO JSON object");
      node = Node::Root;
    } else {
      const auto& scope = scopes_.back();
      const auto field = scope.field();
      if (scope.node == Node::Root) {
        node = section(field);
        if (isSection(node)) {
          require(!object, "Expected COCO array " + std::string(field));
          seenSections_ |= node == Node::Images ? 1 : node == Node::Categories ? 2 : 4;
        }
      } else if (isSection(scope.node)) {
        require(object, "Expected a COCO record");
        node = Node::Record;
        record_.clear();
        runs_.clear();
        skipRuns_ = false;
        maskCountsSeen_ = false;
      } else if (scope.node == Node::Record && scopes_[scopes_.size() - 2].node == Node::Annotations) {
        if (field == "segmentation" && object) node = Node::Segmentation;
        if (field == "bbox" && !object) {
          node = Node::Box;
          record_["bbox"] = Json::array();
        }
      } else if (scope.node == Node::Segmentation && !object) {
        if (field == "size") {
          node = Node::MaskSize;
          record_["maskSize"] = Json::array();
        }
        if (field == "counts") {
          node = Node::Counts;
          maskCountsSeen_ = true;
        }
      } else {
        require(scope.node != Node::Box && scope.node != Node::MaskSize && scope.node != Node::Counts,
            "Expected numbers in the COCO box or mask array");
      }
    }
    scopes_.push_back({node, {}});
    return true;
  }

  bool scalar(Json value) {
    require(!scopes_.empty(), "Expected a COCO JSON object");
    const auto& scope = scopes_.back();
    const auto field = scope.field();
    const auto node = scope.node;
    require(!isSection(node) && !(node == Node::Root && isSection(section(field))),
        "Expected a COCO record array");
    if (node == Node::Counts) {
      require(skipRuns_, "COCO mask RLE requires unsigned integer counts");
    } else if (node == Node::Box || node == Node::MaskSize) {
      auto& values = record_[node == Node::Box ? "bbox" : "maskSize"];
      require(values.size() < (node == Node::Box ? 4 : 2), "COCO box or mask array has too many elements");
      values.push_back(std::move(value));
    } else if (node == Node::Record) {
      const auto parent = scopes_[scopes_.size() - 2].node;
      if (field == "id" ||
          (parent == Node::Images && (field == "width" || field == "height" || field == "sample_index" || field == "file_name")) ||
          (parent == Node::Categories && (field == "name" || field == "source_category_id")) ||
          (parent == Node::Annotations && (field == "image_id" || field == "category_id" ||
                                         field == "instance_id" || field == "area" || field == "iscrowd"))) {
        record_[field] = std::move(value);
      }
      if (parent == Node::Annotations && field == "image_id") {
        skipRuns_ = fieldNumber(record_, "image_id") != imageId_;
        if (skipRuns_) runs_.clear();
      }
    }
    return true;
  }

  void checkImage() {
    require(++imageCount_ <= split_.frames, "COCO has more images than export.json declares");
    const auto index = fieldNumber(record_, "sample_index", UINT32_MAX);
    const auto id = fieldNumber(record_, "id");
    require(id == index + 1, "COCO image ID differs from the exported sample index");
    if (index != frame_.frameIndex) return;
    require(!targetSeen_, "COCO export lists the same recorded frame more than once");
    require(fieldNumber(record_, "width") == frame_.width && fieldNumber(record_, "height") == frame_.height,
        "COCO image dimensions do not match the recording");
    auto digits = std::to_string(index);
    require(digits.size() <= 8, "COCO sample index exceeds the filename range");
    const auto expected = "images/" + split_.name + "/frame-" + std::string(8 - digits.size(), '0') + digits + ".png";
    require(fieldText(record_, "file_name") == expected, "Unexpected exported image path");
    static_cast<void>(exportFile(root_, expected));
    targetSeen_ = true;
  }

  [[nodiscard]] size_t categoryIndex(std::string_view field) const {
    const auto category = fieldNumber(record_, field, categories_.size());
    require(category > 0, "COCO category is absent from the source class map");
    return static_cast<size_t>(category - 1);
  }

  void checkCategory() {
    const auto index = categoryIndex("id");
    const auto classId = categories_[index];
    require(!seenCategories_[index] && fieldNumber(record_, "source_category_id") == classId &&
            fieldText(record_, "name") == frame_.classNames.at(classId),
        "COCO category mapping differs from the recording");
    seenCategories_[index] = true;
  }

  void checkMask(uint32_t instance, uint32_t expectedArea) const {
    require(maskCountsSeen_ && !runs_.empty() &&
            record_.contains("maskSize") && record_["maskSize"].size() == 2 &&
            natural(record_["maskSize"][0], "segmentation.size height") == frame_.height &&
            natural(record_["maskSize"][1], "segmentation.size width") == frame_.width,
        "COCO mask does not describe the recording's pixel grid");
    const auto pixels = size_t(frame_.width) * frame_.height;
    size_t cursor{}, area{};
    for (size_t run = 0; run < runs_.size(); ++run) {
      const auto length = runs_[run];
      require(length <= pixels - cursor && (run == 0 || length > 0), "COCO mask RLE is invalid");
      if (run % 2 == 1) {
        area += length;
        for (auto offset = cursor; offset < cursor + length; ++offset) {
          const auto y = offset % frame_.height;
          const auto x = offset / frame_.height;
          require(frame_.instanceIds[y * frame_.width + x] == instance,
              "COCO mask does not match the recorded instance pixels");
        }
      }
      cursor += length;
    }
    require(cursor == pixels && area == expectedArea, "COCO mask coverage does not match the recorded visible area");
  }

  void checkAnnotation() {
    require(++annotationCount_ <= split_.annotations, "COCO has more annotations than export.json declares");
    if (fieldNumber(record_, "image_id") != imageId_) return;
    const auto id = fieldNumber(record_, "id");
    require(id > 0 && annotationIds_.insert(id).second, "Invalid or duplicate COCO annotation ID");
    const auto instance = static_cast<uint32_t>(fieldNumber(record_, "instance_id", UINT32_MAX));
    const auto extent = visible_.find(instance);
    require(extent != visible_.end() && selectedInstances_.insert(instance).second,
        "COCO annotation refers to an unknown, hidden or duplicate instance");
    const auto& actual = extent->second;
    require(categories_[categoryIndex("category_id")] == actual.classId,
        "COCO annotation class does not match the recorded instance");
    require(fieldNumber(record_, "area") == actual.pixels && !fieldNumber(record_, "iscrowd"),
        "COCO non-crowd annotation area differs from the recorded visible pixels");
    const CaptureReviewBox box{instance, actual.classId, actual.left, actual.top,
        actual.right - actual.left, actual.bottom - actual.top};
    const auto expected = std::array{box.x, box.y, box.width, box.height};
    require(record_.contains("bbox") && record_["bbox"].size() == expected.size(),
        "COCO box must have four pixel-edge values");
    for (size_t i = 0; i < expected.size(); ++i)
      require(natural(record_["bbox"][i], "bbox coordinate") == expected[i],
          "COCO box differs from the recorded visible extent");
    checkMask(instance, actual.pixels);
    boxes_.push_back(box);
  }

  const fs::path& root_;
  const Split& split_;
  const CaptureReviewFrame& frame_;
  const Extents& visible_;
  const uint64_t imageId_;
  std::vector<uint32_t> categories_, runs_;
  std::vector<bool> seenCategories_;
  std::vector<Scope> scopes_;
  std::set<uint64_t> annotationIds_;
  std::set<uint32_t> selectedInstances_;
  std::vector<CaptureReviewBox> boxes_;
  Json record_ = Json::object();
  uint64_t imageCount_{}, annotationCount_{};
  unsigned seenSections_{};
  bool skipRuns_{}, maskCountsSeen_{}, targetSeen_{}, frameAbsent_{};
};

std::vector<std::byte> maskPixels(const CaptureReviewFrame& frame) {
  // Every nonzero pixel was verified against the exported RLE. Resample
  // from that identical grid with the same nearest coordinate as the frame.
  std::vector<std::byte> rgba(size_t(frame.displayWidth) * frame.displayHeight * 4);
  for (uint32_t y = 0; y < frame.displayHeight; ++y) {
    const auto row = size_t(y) * frame.height / frame.displayHeight * frame.width;
    for (uint32_t x = 0; x < frame.displayWidth; ++x) {
      const auto id = frame.instanceIds[row + size_t(x) * frame.width / frame.displayWidth];
      if (!id) continue;
      const auto color = captureReviewIdColor(id);
      const auto offset = (size_t(y) * frame.displayWidth + x) * 4;
      for (size_t channel = 0; channel < color.size(); ++channel) rgba[offset + channel] = std::byte(color[channel]);
      rgba[offset + 3] = std::byte{96};
    }
  }
  return rgba;
}

} // namespace

CaptureReviewOverlays loadCaptureReviewOverlays(const fs::path& exportDirectory, const CaptureReviewFrame& frame) {
  try {
    const auto count = uint64_t(frame.width) * frame.height;
    require(count > 0 && count <= maxFramePixels && frame.instanceIds.size() == count && frame.classIds.size() == count &&
            frame.displayWidth > 0 && frame.displayHeight > 0 && frame.displayWidth <= 1024 && frame.displayHeight <= 1024,
        "Recorded review frame has an invalid pixel grid");
    const auto root = fs::canonical(exportDirectory);
    const auto splits = readReceipt(root, frame);
    const auto visible = visibleExtents(frame);
    std::optional<std::vector<CaptureReviewBox>> boxes;
    for (const auto& split : splits) {
      if (!split.frames || (!frame.split.empty() && split.name != frame.split)) continue;
      auto match = CocoFrameReader(root, split, frame, visible).read();
      if (!match) continue;
      require(!boxes, "COCO export lists the frame in multiple splits");
      boxes = std::move(match);
    }
    require(boxes.has_value(), "The export has no image for this recorded frame and split");
    return {maskPixels(frame), std::move(*boxes)};
  } catch (const std::exception& error) {
    throw std::runtime_error("Annotation export " + util::pathToUtf8(exportDirectory) + ": " + error.what());
  }
}

} // namespace container::dataset
