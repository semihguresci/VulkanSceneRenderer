#include "Container/media/RecordedVideoSource.h"
#include "Container/media/VideoExport.h"
#include "Container/utility/Platform.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>

#include <nlohmann/json.hpp>

namespace {

namespace fs = std::filesystem;
using namespace container::video;
using Json = nlohmann::json;

void require(bool condition, std::string_view message) {
  if (!condition) throw std::runtime_error(std::string(message));
}

void expectReadCancellation(const std::function<void()>& read, std::string_view phase) {
  try {
    read();
  } catch (const RecordedVideoReadCancelled&) {
    return;
  }
  throw std::runtime_error(std::string(phase) + " did not throw RecordedVideoReadCancelled.");
}

bool sameFrame(const std::optional<RecordedVideoFrame>& actual, const RecordedVideoFrame& expected) {
  return actual && actual->sampleIndex == expected.sampleIndex && actual->tick == expected.tick &&
      actual->width == expected.width && actual->height == expected.height && actual->rgba == expected.rgba;
}

Json verifyReader(const VideoExportJob& job) {
  RecordedVideoSource reference(job.input, job.sourceTimeBase);
  require(reference.frameCount() >= 3, "Choose a calibrated fixture with at least three frames.");
  const auto first = reference.next();
  const auto second = reference.next();
  const auto third = reference.next();
  require(first && first->sampleIndex == 0 && first->height >= 2 && second && second->sampleIndex == 1 &&
              second->height >= 2 && second->tick > first->tick && third && third->height >= 2,
          "Choose a calibrated fixture with ordered frames of at least two rows each.");

  RecordedVideoSource reader(job.input, job.sourceTimeBase);
  unsigned polls{};
  expectReadCancellation([&] {
    (void)reader.nextCancellable([&] { return ++polls == 3; });
  }, "Cancelling after the first scanline");
  require(polls == 3, "The reader polled again after the one-shot scanline cancellation.");
  require(sameFrame(reader.next(), *first), "Retry after scanline cancellation changed the first frame or cursor.");

  std::stop_source cancelledToken;
  cancelledToken.request_stop();
  expectReadCancellation([&] {
    (void)reader.next(cancelledToken.get_token());
  }, "Cancelling through the stop-token overload");

  unsigned commitPolls{};
  expectReadCancellation([&] {
    (void)reader.nextCancellable([&] { return ++commitPolls == second->height + 2; });
  }, "Cancelling before the reader commits the frame cursor");
  require(sameFrame(reader.next(), *second), "Retry after cancellation changed the second frame or cursor.");
  return {{"scanlineCancelPolls", polls}, {"commitCancelPolls", commitPolls}, {"tokenCancelled", true},
          {"retriedSampleIndices", {0, 1}}, {"retriedTicks", {first->tick, second->tick}},
          {"retryPixelsMatchReference", true}};
}

Json verifyExport(VideoExportJob job, const fs::path& directory, bool variable,
                  std::uint64_t stopAfterFrames, unsigned stopAtPoll) {
  require(fs::create_directory(directory), "Choose a fresh directory for each cancellation case.");
  job.output = directory / "movie.mkv";
  if (!variable) {
    job.encoder.timeBase = TimeBase{1, 1000};
    job.encoder.frameRate = TimeBase{25, 1};
    job.finalDurationPts = 0;
  } else {
    job.encoder.frameRate.reset();
    if (job.finalDurationPts <= 0) job.finalDurationPts = 40;
  }

  const auto receipt = videoExportReceiptPath(job.output);
  std::uint64_t progressFrames{};
  unsigned armedPolls{};
  bool stopped{}, hadStage{}, hadStagedMovie{}, hadStagedReceipt{};
  const auto result = runVideoExport(job, [&] {
    if (progressFrames != stopAfterFrames || ++armedPolls != stopAtPoll) return false;
    stopped = true;
    require(!fs::exists(job.output) && !fs::exists(receipt), "The export published a final file before cancellation.");
    for (const auto& entry : fs::directory_iterator(directory)) {
      if (!entry.is_directory() || !entry.path().filename().string().starts_with(".container-video-")) continue;
      hadStage = true;
      hadStagedMovie = fs::is_regular_file(entry.path() / "movie.mkv");
      hadStagedReceipt = fs::is_regular_file(entry.path() / "receipt.json");
    }
    return true;
  }, [&](const VideoExportProgress& progress) {
    progressFrames = progress.framesWritten;
  });

  require(stopped && hadStage, "The export did not reach the selected cancellation checkpoint with an active stage.");
  require(result.stopReason == "cancelled", "The one-shot cancellation did not return stopReason=cancelled.");
  require(progressFrames == stopAfterFrames && result.framesWritten == stopAfterFrames,
          "The export processed more frames after the cancellation checkpoint.");
  const bool expectedEncoder = stopAfterFrames != 0;
  require(result.encodeHardware.has_value() == expectedEncoder && hadStagedMovie == expectedEncoder &&
              hadStagedReceipt == expectedEncoder,
          "The encoder or staged files appeared on the wrong side of the cancellation checkpoint.");
  require(fs::is_empty(directory), "Cancelled export left a published movie, receipt, or staging directory.");
  return {{"stopReason", result.stopReason}, {"framesWritten", result.framesWritten}, {"cancelPoll", stopAtPoll},
          {"encoderInitialized", expectedEncoder}, {"stagedMovieAtCancel", hadStagedMovie},
          {"stagedReceiptAtCancel", hadStagedReceipt}, {"outputDirectoryEmpty", true}};
}

Json verifyLateConflict(VideoExportJob job, const fs::path& directory, bool conflictOnReceipt) {
  require(fs::create_directory(directory), "Choose a fresh directory for each publication conflict.");
  job.output = directory / "movie.mkv";
  const auto receipt = videoExportReceiptPath(job.output);
  const auto& conflict = conflictOnReceipt ? receipt : job.output;
  constexpr std::string_view sentinel = "another writer owns this file";
  bool injected = false, rejected = false;
  try {
    (void)runVideoExport(job, {}, [&](const VideoExportProgress&) {
      if (injected) return;
      // The exporter has passed its upfront existence checks and encoded a frame.
      require(!fs::exists(job.output) && !fs::exists(receipt), "Premature video publication.");
      std::ofstream file(conflict, std::ios::binary | std::ios::noreplace);
      file.exceptions(std::ios::badbit | std::ios::failbit);
      file << sentinel;
      file.close();
      injected = true;
    });
  } catch (const fs::filesystem_error& error) {
    if (error.code() != std::errc::file_exists || error.path1() != fs::absolute(conflict).lexically_normal()) throw;
    rejected = true;
  }
  require(injected && rejected, "Video export did not reject a late destination conflict.");
  std::ifstream file(conflict, std::ios::binary);
  const std::string contents(std::istreambuf_iterator<char>(file), {});
  require(contents == sentinel, "Video export removed or replaced another writer's output.");
  for (const auto& entry : fs::directory_iterator(directory))
    require(entry.path() == conflict, "Conflict left an unpaired output or staging directory.");
  return {{"conflict", conflictOnReceipt ? "receipt" : "movie"}, {"sentinelIntact", true}, {"stagingRemoved", true}};
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "Usage: video_export_cancellation_probe JOB OUTPUT_DIRECTORY\n";
    return 2;
  }
  try {
    const auto job = readVideoExportJob(container::util::pathFromUtf8(argv[1]));
    require(job.source == VideoExportSource::RecordedCamera && job.encoder.encoding == VideoEncoding::Ffv1Matroska,
            "Supply a recordedCamera FFV1 Matroska export job from the calibrated fixture.");
    const auto directory = container::util::pathFromUtf8(argv[2]);
    require(fs::create_directories(directory), "Choose a new probe output directory.");

    Json evidence;
    evidence["reader"] = verifyReader(job);
    // Cancel after the first row in each case. The exporter checks stop before
    // its initial read and at the start of each encode/lookahead iteration.
    evidence["initialCfr"] = verifyExport(job, directory / "initial-cfr", false, 0, 4);
    evidence["laterCfr"] = verifyExport(job, directory / "later-cfr", false, 1, 3);
    evidence["laterVfrLookahead"] = verifyExport(job, directory / "later-vfr-lookahead", true, 1, 4);
    evidence["lateMovieConflict"] = verifyLateConflict(job, directory / "late-movie-conflict", false);
    evidence["lateReceiptConflict"] = verifyLateConflict(job, directory / "late-receipt-conflict", true);
    evidence["passed"] = true;

    const auto report = evidence.dump(2);
    std::ofstream receipt(directory / "results.json", std::ios::binary);
    receipt.exceptions(std::ios::badbit | std::ios::failbit);
    receipt << report << '\n';
    receipt.close();
    std::cout << report << '\n';
  } catch (const std::exception& error) {
    std::cerr << "Video export cancellation probe failed: " << error.what() << '\n';
    return 1;
  }
  return 0;
}
