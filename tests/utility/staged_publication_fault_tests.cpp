#include "Container/utility/StagedPublication.h"

#include <gtest/gtest.h>

#include <chrono>
#include <fstream>

namespace {
namespace fs = std::filesystem;
namespace pub = container::util::publication;

struct PublicationFault : testing::Test {
  fs::path root;
  void SetUp() override {
    const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = fs::temp_directory_path() / ("publication-fault-" + std::to_string(id));
    ASSERT_TRUE(fs::create_directory(path));
    root = path;
  }
  void TearDown() override {
    if (!root.empty()) fs::remove_all(root);
  }
};

TEST_F(PublicationFault, DirectoryCreatedImmediatelyBeforeCommitRemainsEmpty) {
  const auto stage = root / "staging";
  const auto destination = root / "sample";
  ASSERT_TRUE(fs::create_directory(stage));
  ASSERT_TRUE(std::ofstream(stage / "sample.json") << "{}");
  ASSERT_FALSE(fs::exists(destination));
  bool raced = false;
  const auto result = pub::detail::publishImpl(stage, destination, pub::Kind::Directory, pub::Mode::CreateNew,
      pub::Staging::Consume, pub::Durability::Visible,
      [&] { raced = fs::create_directory(destination); }, [] { return std::error_code{}; });
  EXPECT_TRUE(raced);
  EXPECT_EQ(result.status, pub::Status::Conflict);
  EXPECT_FALSE(result.published());
  EXPECT_TRUE(result.staged);
  EXPECT_TRUE(fs::is_empty(destination));
  EXPECT_TRUE(fs::exists(stage / "sample.json"));
}

TEST_F(PublicationFault, CleanupFailureLeavesBothNamesAndStillAttemptsParentSync) {
  const auto staged = root / "private";
  const auto final = root / "movie";
  ASSERT_TRUE(std::ofstream(staged) << "complete");
  fs::create_hard_link(staged, final);
  bool synced = false;
  const auto result = pub::detail::finish(true, pub::Staging::Consume, pub::Durability::SyncParent,
      [] { return std::make_error_code(std::errc::permission_denied); },
      [&] { synced = true; return std::error_code{}; });
  EXPECT_TRUE(synced);
  EXPECT_EQ(result.status, pub::Status::CleanupFailed);
  EXPECT_EQ(result.error, std::errc::permission_denied);
  EXPECT_TRUE(result.published());
  EXPECT_TRUE(result.staged);
  EXPECT_TRUE(fs::equivalent(staged, final));
}

TEST_F(PublicationFault, FlushFailureAfterCommitDoesNotUndoPublication) {
  const auto staged = root / "private";
  const auto final = root / "sample";
  ASSERT_TRUE(std::ofstream(staged) << "complete");
  const auto failSync = [&] {
    EXPECT_TRUE(fs::exists(final));
    EXPECT_FALSE(fs::exists(staged));
    return std::make_error_code(std::errc::io_error);
  };
#ifdef _WIN32
  // Windows never offers parent fsync. Exercise the common post-commit
  // decision after a real move without pretending Windows can sync a directory.
  ASSERT_TRUE(pub::publish(staged, final, pub::Kind::File, pub::Mode::CreateNew,
                           pub::Staging::Consume, pub::Durability::Visible).published());
  const auto result = pub::detail::finish(false, pub::Staging::Consume, pub::Durability::SyncParent,
      [] { return std::error_code{}; }, failSync);
#else
  const auto result = pub::detail::publishImpl(staged, final, pub::Kind::File, pub::Mode::CreateNew,
      pub::Staging::Consume, pub::Durability::SyncParent, [] {}, failSync);
#endif
  EXPECT_EQ(result.status, pub::Status::DurabilityFailed);
  EXPECT_TRUE(result.published());
  EXPECT_FALSE(result.staged);
  EXPECT_EQ(result.error, std::errc::io_error);
  EXPECT_EQ(fs::file_size(final), 8u);
}

} // namespace
