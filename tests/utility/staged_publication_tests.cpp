#include "Container/utility/NativeFilePath.h"
#include "Container/utility/StagedPublication.h"

#include <gtest/gtest.h>

#include <barrier>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#include <Windows.h>
#elif defined(__linux__)
#include <sys/stat.h>
#endif

namespace {
namespace fs = std::filesystem;
using container::util::nativeFilePath;
using namespace container::util::publication;

void writeFile(const fs::path& path, std::string_view contents) {
  std::ofstream output(nativeFilePath(path), std::ios::binary);
  output << contents;
  output.close();
  ASSERT_TRUE(output) << path;
}

std::string readFile(const fs::path& path) {
  std::ifstream input(nativeFilePath(path), std::ios::binary);
  EXPECT_TRUE(input) << path;
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void expectPublished(const Result& result, bool retained = false) {
  EXPECT_EQ(result.status, Status::Published) << result.error.message();
  EXPECT_TRUE(result.published());
  EXPECT_FALSE(result.error);
  EXPECT_EQ(result.staged, retained);
}

void expectRejected(const Result& result, Status expected, bool ownsStage = true) {
  EXPECT_EQ(result.status, expected) << result.error.message();
  EXPECT_FALSE(result.published());
  EXPECT_TRUE(result.error);
  EXPECT_EQ(result.staged, ownsStage);
}

class StagedPublicationTest : public testing::Test {
protected:
  void SetUp() override {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto candidate = fs::temp_directory_path() / ("staged-publication-" + std::to_string(stamp));
    ASSERT_TRUE(fs::create_directory(candidate));
    root = candidate;
    stage = root / "staged";
    target = root / "final";
  }

  void TearDown() override {
    if (!root.empty()) {
      std::error_code error;
      fs::remove_all(root, error);
      EXPECT_FALSE(error) << error.message();
    }
  }

  fs::path root, stage, target;
};

TEST_F(StagedPublicationTest, ExclusiveFilePreservesCompetitorUntilExplicitReplacement) {
  writeFile(stage, "new bytes");
  writeFile(target, "competitor");
  expectRejected(publish(stage, target, Kind::File, Mode::CreateNew, Staging::Consume, Durability::Visible),
                 Status::Conflict);
  EXPECT_EQ(readFile(target), "competitor");
  EXPECT_EQ(readFile(stage), "new bytes");
  expectPublished(publish(stage, target, Kind::File, Mode::Replace, Staging::Consume, Durability::Visible));
  EXPECT_FALSE(fs::exists(stage));
  EXPECT_EQ(readFile(target), "new bytes");
}

TEST_F(StagedPublicationTest, PublishesUnicodeFileUsingOrdinaryLongPathSpelling) {
  const auto folder = root / std::string(240, 'a');
  ASSERT_TRUE(fs::create_directory(nativeFilePath(folder)));
  const auto source = folder / u8"\u00e9tage.tmp";
  const auto destination = folder / u8"\u5efa\u7bc9.gltf";
  writeFile(source, "complete");
  EXPECT_FALSE(flush(source, Kind::File));
  expectPublished(publish(source, destination, Kind::File, Mode::CreateNew, Staging::Consume, Durability::Visible));
  EXPECT_FALSE(fs::exists(nativeFilePath(source)));
  EXPECT_EQ(readFile(destination), "complete");
  fs::remove_all(nativeFilePath(folder));
}

TEST_F(StagedPublicationTest, ConcurrentExclusiveWritersLeaveOnlyTheWinnerAtTheDestination) {
  const auto other = root / "other";
  writeFile(stage, "first");
  writeFile(other, "second");
  std::barrier ready(2);
  const auto compete = [&](const fs::path& source) {
    ready.arrive_and_wait();
    return publish(source, target, Kind::File, Mode::CreateNew, Staging::Consume, Durability::Visible);
  };
  auto pending = std::async(std::launch::async, compete, stage);
  const auto second = compete(other);
  const auto first = pending.get();
  const bool won = first.published();
  expectPublished(won ? first : second);
  expectRejected(won ? second : first, Status::Conflict);
  EXPECT_FALSE(fs::exists(won ? stage : other));
  EXPECT_EQ(readFile(won ? other : stage), won ? "second" : "first");
  EXPECT_EQ(readFile(target), won ? "first" : "second");
}

TEST_F(StagedPublicationTest, ExclusiveDirectoryCannotReplaceEvenAnEmptyDirectory) {
  ASSERT_TRUE(fs::create_directory(stage));
  ASSERT_TRUE(fs::create_directory(target));
  writeFile(stage / "receipt", "complete");
  const auto commit = [&] {
    return publish(stage, target, Kind::Directory, Mode::CreateNew, Staging::Consume, Durability::Visible);
  };
  expectRejected(commit(), Status::Conflict);
  ASSERT_TRUE(fs::is_empty(target));
  EXPECT_EQ(readFile(stage / "receipt"), "complete");
  ASSERT_TRUE(fs::remove(target));
  expectPublished(commit());
  EXPECT_FALSE(fs::exists(stage));
  EXPECT_EQ(readFile(target / "receipt"), "complete");
}

TEST_F(StagedPublicationTest, UnsupportedModesAndWrongKindsLeaveStagingUntouched) {
  writeFile(stage, "payload");
  expectRejected(publish(stage, target, Kind::Directory, Mode::CreateNew, Staging::Consume, Durability::Visible),
                 Status::Failed, false);
  expectRejected(publish(stage, target, Kind::File, Mode::Replace, Staging::Retain, Durability::Visible),
                 Status::Unsupported);
  EXPECT_EQ(readFile(stage), "payload");
  const auto directory = root / "directory";
  ASSERT_TRUE(fs::create_directory(directory));
  expectRejected(publish(directory, target, Kind::Directory, Mode::Replace, Staging::Consume, Durability::Visible),
                 Status::Unsupported);
  expectRejected(publish(directory, target, Kind::Directory, Mode::CreateNew, Staging::Retain, Durability::Visible),
                 Status::Unsupported);
  EXPECT_TRUE(fs::is_directory(directory));
  EXPECT_FALSE(fs::exists(target));
}

TEST_F(StagedPublicationTest, RejectsStagedSymlinkAndReplacesOnlyDestinationLink) {
  const auto backing = root / "backing";
  writeFile(backing, "untouched");
  writeFile(stage, "new");
  std::error_code error;
  fs::create_symlink(backing, target, error);
  if (error) GTEST_SKIP() << "Symlink creation unavailable: " << error.message();
  expectRejected(publish(target, stage, Kind::File, Mode::Replace, Staging::Consume, Durability::Visible),
                 Status::Failed, false);
  ASSERT_TRUE(fs::is_symlink(target));
  EXPECT_EQ(readFile(stage), "new");
  expectRejected(publish(stage, target, Kind::File, Mode::CreateNew, Staging::Consume, Durability::Visible),
                 Status::Conflict);
  expectPublished(publish(stage, target, Kind::File, Mode::Replace, Staging::Consume, Durability::Visible));
  EXPECT_FALSE(fs::is_symlink(target));
  EXPECT_EQ(readFile(target), "new");
  EXPECT_EQ(readFile(backing), "untouched");
}

#ifdef _WIN32
TEST_F(StagedPublicationTest, UnsupportedWindowsGuaranteesFailBeforePublication) {
  writeFile(stage, "payload");
  expectRejected(publish(stage, target, Kind::File, Mode::CreateNew, Staging::Retain, Durability::Visible),
                 Status::Unsupported);
  expectRejected(publish(stage, target, Kind::File, Mode::CreateNew, Staging::Consume, Durability::SyncParent),
                 Status::Unsupported);
  EXPECT_FALSE(fs::exists(target));
  EXPECT_EQ(readFile(stage), "payload");
}

TEST_F(StagedPublicationTest, WindowsReaderWithoutDeleteSharingBlocksReplacement) {
  writeFile(stage, "new");
  writeFile(target, "old");
  const auto reader = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(reader, INVALID_HANDLE_VALUE);
  const auto replace = [&] {
    return publish(stage, target, Kind::File, Mode::Replace, Staging::Consume, Durability::Visible);
  };
  const auto blocked = replace();
  expectRejected(blocked, Status::Failed);
  EXPECT_TRUE(blocked.error.value() == ERROR_SHARING_VIOLATION || blocked.error.value() == ERROR_ACCESS_DENIED);
  EXPECT_EQ(readFile(target), "old");
  EXPECT_EQ(readFile(stage), "new");
  // Keep the same handle open briefly during the next call to exercise transient retries.
  auto released = std::async(std::launch::async, [reader] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    return CloseHandle(reader);
  });
  expectPublished(replace());
  EXPECT_TRUE(released.get());
  EXPECT_EQ(readFile(target), "new");
}
#else
TEST_F(StagedPublicationTest, ExclusiveRetainedFileSharesIdentityUntilCallerRemovesStage) {
  writeFile(stage, "segment");
  expectPublished(publish(stage, target, Kind::File, Mode::CreateNew, Staging::Retain, Durability::SyncParent), true);
  ASSERT_TRUE(fs::equivalent(stage, target));
  // Renaming a hard link over its peer can silently leave both names in place.
  expectRejected(publish(stage, target, Kind::File, Mode::Replace, Staging::Consume, Durability::Visible),
                 Status::Failed);
  ASSERT_TRUE(fs::remove(stage));
  EXPECT_EQ(readFile(target), "segment");
}
#endif

#ifdef __linux__
TEST_F(StagedPublicationTest, CrossDevicePublicationCannotFallBackToCopyAndDelete) {
  struct stat local{}, shared{};
  ASSERT_EQ(::stat(root.c_str(), &local), 0);
  if (::stat("/dev/shm", &shared) != 0 || local.st_dev == shared.st_dev)
    GTEST_SKIP() << "No distinct shared-memory filesystem";
  const auto directory = fs::path("/dev/shm") / root.filename();
  std::error_code error;
  if (!fs::create_directory(directory, error)) GTEST_SKIP() << "Cannot create a private cross-device fixture";
  const auto destination = directory / "result";
  writeFile(stage, "payload");
  expectRejected(publish(stage, destination, Kind::File, Mode::CreateNew, Staging::Consume, Durability::Visible),
                 Status::Unsupported);
  EXPECT_FALSE(fs::exists(destination));
  EXPECT_EQ(readFile(stage), "payload");
  fs::remove_all(directory);
}
#endif
}  // namespace
