#include "Container/media/RtspCameraDecoder.h"
#include "Container/media/VideoDecoder.h"
#include "Container/media/VideoEncoder.h"
#include "Container/media/VideoHardwareTelemetry.h"

#include <array>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

using namespace container::video;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

double elapsed(Clock::time_point start) {
  return std::chrono::duration<double>(Clock::now() - start).count();
}

Json timeBase(TimeBase value) {
  return {{"numerator", value.numerator}, {"denominator", value.denominator}};
}

Json timestamp(std::optional<int64_t> pts) {
  return pts ? Json(*pts) : Json(nullptr);
}

int probeRtsp(const char* url) {
  const auto start = Clock::now();
  const auto emit = [&](Json row) {
    row["elapsedMs"] = elapsed(start) * 1000.;
    std::cout << row.dump() << std::endl;
  };
  try {
    RtspCameraDecoder decoder({.url = url, .packetTap = [&](CameraH264Packet packet) {
      uint64_t payloadHash = 14695981039346656037ull;
      for (const auto byte : packet.bytes) {
        payloadHash ^= byte;
        payloadHash *= 1099511628211ull;
      }
      emit({{"kind", "packet"}, {"pts", timestamp(packet.pts)}, {"idr", packet.idr},
            {"receivedNs", std::chrono::duration_cast<std::chrono::nanoseconds>(packet.received - start).count()},
            {"bytes", packet.bytes.size()}, {"payloadHash", payloadHash}});
    }});
    while (auto frame = decoder.next()) {
      const auto pixel = (std::size_t(frame->height / 2) * frame->width + frame->width / 2) * 4;
      emit({{"kind", "frame"}, {"pts", timestamp(frame->pts)}, {"timeBase", timeBase(frame->timeBase)},
            {"width", frame->width}, {"height", frame->height},
            {"displayAspectRatio", frame->displayAspectRatio}, {"rgbaBytes", frame->rgba.size()},
            {"receivedNs", std::chrono::duration_cast<std::chrono::nanoseconds>(frame->received - start).count()},
            {"receiveIsPacket", frame->receiveIsPacket},
            {"rgb", {frame->rgba.at(pixel), frame->rgba.at(pixel + 1), frame->rgba.at(pixel + 2)}},
            {"hardware", videoHardwareTelemetry(frame->hardware)}});
    }
  } catch (const std::exception& failure) {
    std::cerr << failure.what() << '\n';
    return 1;
  }
  return 0;
}

Json pixel(const VideoFrame& frame, uint32_t x, uint32_t y) {
  constexpr uint32_t chartWidth = 192, chartHeight = 112;
  const auto column = (x * frame.width + frame.width / 2) / chartWidth;
  const auto row = (y * frame.height + frame.height / 2) / chartHeight;
  const auto offset = (std::size_t(row) * frame.width + column) * 4;
  return {frame.rgba.at(offset), frame.rgba.at(offset + 1), frame.rgba.at(offset + 2)};
}

uint32_t frameId(const VideoFrame& frame) {
  uint32_t id{};
  for (uint32_t bit = 0; bit < 10; ++bit) {
    const uint32_t x = 24 + 24 * (bit < 4 ? bit : bit - 4);
    const auto rgb = pixel(frame, x, bit < 4 ? 40 : 53);
    if (rgb[0].get<unsigned>() + rgb[1].get<unsigned>() + rgb[2].get<unsigned>() > 384)
      id |= 1u << bit;
  }
  return id;
}

Json palette(const VideoFrame& frame) {
  auto colors = Json::array();
  for (uint32_t y : {70, 98})
    for (uint32_t x : {32, 96, 160}) colors.push_back(pixel(frame, x, y));
  return colors;
}

Json frameWitness(const VideoFrame& frame) {
  return {{"id", frameId(frame)}, {"pts", frame.pts}, {"width", frame.width}, {"height", frame.height},
          {"rgbaBytes", frame.rgba.size()}, {"pixelFormat", frame.pixelFormat},
          {"displayAspectRatio", frame.displayAspectRatio},
          {"hardware", videoHardwareTelemetry(frame.hardware)}, {"rgb", palette(frame)}};
}

Json run(const std::filesystem::path& input, const std::filesystem::path& output,
         std::optional<int64_t> seekPts) {
  const auto start = Clock::now();
  VideoDecoder decoder(input);
  const auto source = decoder.description();
  auto current = decoder.next();
  if (!current) throw std::runtime_error("Decoded no frames");
  const double firstFrameSeconds = elapsed(start);
  const auto firstPts = current->pts;
  std::unique_ptr<VideoEncoder> encoder;
  if (!output.empty()) {
    if (std::filesystem::exists(output)) throw std::runtime_error("Refusing to overwrite benchmark output");
    encoder = std::make_unique<VideoEncoder>(output, VideoEncoderSettings{.width = current->width,
        .height = current->height, .timeBase = source.timeBase, .bitrateBitsPerSecond = 5'000'000});
  }
  Json frames = Json::array();
  int64_t previousDuration{};
  while (current) {
    auto next = decoder.next();
    const auto duration = next ? next->pts - current->pts : current->durationPts.value_or(previousDuration);
    if (duration <= 0) throw std::runtime_error("Expected a positive frame interval");
    auto row = frameWitness(*current);
    row["durationPts"] = duration;
    if (encoder) {
      const auto encoded = encoder->append(current->rgba, current->pts - firstPts, duration);
      row["encodedPts"] = encoded.pts;
      row["encodedDurationPts"] = encoded.durationPts;
    }
    frames.push_back(std::move(row));
    previousDuration = duration;
    current = std::move(next);
  }
  auto result = Json{{"codec", source.codec}, {"pixelFormat", source.pixelFormat}, {"width", source.width},
      {"height", source.height}, {"timeBase", timeBase(source.timeBase)}, {"firstFrameSeconds", firstFrameSeconds},
      {"decodeHardware", videoHardwareTelemetry(source.hardware)}, {"frames", std::move(frames)}};
  if (encoder) {
    encoder->finish();
    result["encodeHardware"] = videoHardwareTelemetry(encoder->hardware());
    result["encodeTimeBase"] = timeBase(encoder->outputTimeBase());
  } else if (seekPts || result["frames"].size() > 5) {
    const auto target = seekPts ? *seekPts : result["frames"][5]["pts"].get<int64_t>();
    const auto found = decoder.seek(target);
    if (!found) throw std::runtime_error("Seek did not return the selected witness frame");
    result["seek"] = frameWitness(*found);
    if (seekPts) {
      const auto next = decoder.next();
      result["seekNext"] = next ? frameWitness(*next) : Json(nullptr);
    }
  }
  result["seconds"] = elapsed(start);
  return result;
}

} // namespace

int main(int argc, char** argv) {
  if (argc == 3 && std::string_view(argv[1]) == "--rtsp") return probeRtsp(argv[2]);
  if (argc < 3 || argc > 6) {
    std::cerr << "Usage: video_hardware_probe OUTPUT_DIRECTORY|- VIDEO [VIDEO ...]\n"
              << "       video_hardware_probe - --seek-pts PTS VIDEO\n"
              << "       video_hardware_probe --rtsp URL\n";
    return 2;
  }
  const auto start = Clock::now();
  const bool encode = std::string_view(argv[1]) != "-";
  int firstInput = 2;
  std::optional<int64_t> seekPts;
  if (std::string_view(argv[2]) == "--seek-pts") {
    if (encode || argc != 5) {
      std::cerr << "--seek-pts requires the decode-only output marker and one input video\n";
      return 2;
    }
    const std::string_view argument(argv[3]);
    const auto* end = argument.data() + argument.size();
    int64_t value{};
    const auto parsed = std::from_chars(argument.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
      std::cerr << "--seek-pts requires a signed 64-bit timestamp\n";
      return 2;
    }
    seekPts = value;
    firstInput = 4;
  }
  const auto count = static_cast<std::size_t>(argc - firstInput);
  const std::filesystem::path directory = encode ? argv[1] : "";
  if (encode && !std::filesystem::is_directory(directory)) {
    std::cerr << "Expected an existing output directory\n";
    return 2;
  }
  std::vector<Json> results(count);
  std::vector<std::jthread> workers;
  workers.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    workers.emplace_back([&, i] {
      try {
        const auto output = encode ? directory / ("probe-" + std::to_string(i + 1) + ".mp4") : std::filesystem::path{};
        results[i] = run(argv[i + firstInput], output, seekPts);
      } catch (const std::exception& failure) {
        results[i] = {{"error", failure.what()}};
      }
    });
  }
  for (auto& worker : workers) worker.join();
  bool failed = false;
  for (const auto& result : results) failed |= result.contains("error");
  std::cout << Json{{"tracks", std::move(results)}, {"seconds", elapsed(start)}}.dump() << '\n';
  return failed ? 1 : 0;
}
