#include "VideoExportRollback.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace container::video {
namespace {

namespace fs = std::filesystem;
namespace pub = util::publication;

class VideoExportRollbackTest : public testing::Test {
 protected:
  void SetUp() override {
    const auto serial = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = fs::temp_directory_path() / ("video-rollback-" + std::to_string(serial));
    ASSERT_TRUE(fs::create_directory(directory));
    root = directory;
    ASSERT_TRUE(fs::create_directory(root / "stage"));
    staged = root / "stage/movie.mkv";
    quarantine = root / "stage/rollback";
    movie = root / "movie.mkv";
    sentinel = root / "sentinel";
    std::ofstream(staged) << "export";
    std::ofstream(sentinel) << "replacement";
    const auto result = pub::publish(staged, movie, pub::Kind::File, pub::Mode::CreateNew,
                                     pub::Staging::Retain, pub::Durability::Visible);
    ASSERT_EQ(result.status, pub::Status::Published);
    ASSERT_TRUE(result.staged);
  }

  void TearDown() override {
    if (!root.empty()) fs::remove_all(root);
  }

  // Change the public name between the ownership check and the real rename.
  void raceReplacement(bool blockRestore) {
    const auto later = root / "later";
    std::ofstream(later) << "later writer";
    detail::VideoExportRollback(staged).rollback(movie, [&](const fs::path& from, const fs::path& to) {
      if (from == movie) {
        fs::rename(movie, root / "moved");
        fs::create_hard_link(sentinel, movie);
      } else if (blockRestore) {
        fs::create_hard_link(later, movie);
      }
      return pub::moveExclusive(from, to);
    });
  }

  fs::path root, staged, quarantine, movie, sentinel;
};

TEST_F(VideoExportRollbackTest, RetiresOnlyThePublishedLink) {
  detail::VideoExportRollback(staged).rollback(movie);
  EXPECT_FALSE(fs::exists(movie));
  EXPECT_FALSE(fs::exists(quarantine));
  EXPECT_TRUE(fs::is_regular_file(staged));
}

TEST_F(VideoExportRollbackTest, LeavesSymlinkToOriginalUntouched) {
  fs::rename(movie, root / "moved");
  fs::create_symlink(staged, movie);
  detail::VideoExportRollback(staged).rollback(movie);
  EXPECT_TRUE(fs::is_symlink(movie));
  EXPECT_EQ(fs::read_symlink(movie), staged);
}

TEST_F(VideoExportRollbackTest, DoesNotOverwriteOccupiedQuarantine) {
  fs::create_hard_link(sentinel, quarantine);
  EXPECT_THROW(detail::VideoExportRollback(staged).rollback(movie), fs::filesystem_error);
  EXPECT_TRUE(fs::equivalent(sentinel, quarantine));
  EXPECT_TRUE(fs::equivalent(staged, movie));
}

TEST_F(VideoExportRollbackTest, NoPublicUnlinkWhenExclusiveRenameIsUnsupported) {
  const auto unsupported = [](const fs::path&, const fs::path&) {
    return std::make_error_code(std::errc::operation_not_supported);
  };
  EXPECT_THROW(detail::VideoExportRollback(staged).rollback(movie, unsupported), fs::filesystem_error);
  EXPECT_TRUE(fs::equivalent(staged, movie));
  EXPECT_FALSE(fs::exists(quarantine));
}

TEST_F(VideoExportRollbackTest, RestoresReplacementThatWonTheRace) {
  raceReplacement(false);
  EXPECT_TRUE(fs::equivalent(sentinel, movie));
  EXPECT_TRUE(fs::equivalent(staged, root / "moved"));
  EXPECT_FALSE(fs::exists(quarantine));
}

TEST_F(VideoExportRollbackTest, PreservesBothReplacementsWhenRestoreConflicts) {
  try {
    raceReplacement(true);
    FAIL() << "The second writer must block restoration.";
  } catch (const fs::filesystem_error& error) {
    EXPECT_EQ(error.code(), std::errc::file_exists);
    EXPECT_EQ(error.path1(), quarantine);
    EXPECT_EQ(error.path2(), movie);
  }
  EXPECT_TRUE(fs::equivalent(sentinel, quarantine));
  EXPECT_TRUE(fs::equivalent(root / "later", movie));
}

} // namespace
} // namespace container::video
