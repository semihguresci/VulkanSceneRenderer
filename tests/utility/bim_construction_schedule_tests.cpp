#include "Container/utility/BimConstructionSchedule.h"

#include <gtest/gtest.h>

#include <array>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>

namespace container::util {
namespace {

constexpr std::string_view kHeader = "task_id,action,planned_start,planned_finish,actual_start,actual_finish,bindings";
using Presence = BimSchedulePresence;
using Track = BimScheduleTrack;
using State = BimScheduleTaskState;

int32_t day(int number) {
  return ParseBimScheduleDate("2026-01-01") + number - 1;
}

TEST(BimConstructionScheduleTest, ReadsDatesWithoutLocalTimeOrLocale) {
  EXPECT_EQ(ParseBimScheduleDate("1970-01-01"), 0);
  EXPECT_EQ(ParseBimScheduleDate("1969-12-31"), -1);
  for (const auto text : {"0001-01-01", "1900-03-01", "2000-02-29", "2024-02-29", "9999-12-31"})
    EXPECT_EQ(FormatBimScheduleDate(ParseBimScheduleDate(text)), text);
  for (const auto invalid : {"0000-01-01", "2026-02-29", "1900-02-29", "2026-01-32", "2026-1-01", "26-01-01",
                             "2026-00-08", "2026-01-00", "2026/01/08", "2026-01-08T00:00:00"})
    EXPECT_THROW((void)ParseBimScheduleDate(invalid), std::runtime_error) << invalid;
  EXPECT_THROW((void)FormatBimScheduleDate(std::numeric_limits<int32_t>::max()), std::runtime_error);
}

TEST(BimConstructionScheduleTest, ParsesQuotedUtf8CsvAndQualifiedBindings) {
  const auto csv = "\xef\xbb\xbf" + std::string(kHeader) + "\r\n"
      "\"Ground, phase \"\"A\"\"\",install,2026-01-02,2026-01-02,,2026-01-03,\" A$_1|east; A$_1|west \"\r\n";
  const auto tasks = ParseBimConstructionScheduleCsv(csv);
  ASSERT_EQ(tasks.size(), 1u);
  EXPECT_EQ(tasks.front().id, "Ground, phase \"A\"");
  EXPECT_EQ(tasks.front().plannedStart, day(2));
  EXPECT_FALSE(tasks.front().actualStart);
  EXPECT_EQ(tasks.front().actualFinish, day(3));
  EXPECT_EQ(tasks.front().bindings, (std::vector<BimScheduleBinding>{{"A$_1", "east"}, {"A$_1", "west"}}));
  EXPECT_NO_THROW(ValidateBimConstructionScheduleTasks(tasks));
  EXPECT_EQ(BimScheduleDateRange(tasks), (std::pair{day(2), day(3)}));
}

TEST(BimConstructionScheduleTest, RejectsInvalidCsvWithPhysicalRow) {
  const auto prefix = std::string(kHeader) + "\nGood,install,2026-01-01,2026-01-02,,,valid\n\n";
  for (const auto invalid : {"Good,install,2026-01-01,2026-01-02,,,valid",
                             "Bad,paint,2026-01-01,2026-01-02,,,valid",
                             "Bad,install,2026-02-29,2026-03-02,,,valid",
                             "Bad,install,2026-01-02,2026-01-01,,,valid",
                             "Bad,install,2026-01-01,2026-01-02,2026-01-04,2026-01-03,valid",
                             "Bad,install,2026-01-01,2026-01-02,,,valid|",
                             "Bad,install,2026-01-01,2026-01-02,,,valid;",
                             "Bad,install,2026-01-01,2026-01-02,,,valid|east;valid|east",
                             "Bad,install,2026-01-01,2026-01-02,,,valid|east|floor",
                             "Bad,install,2026-01-01,2026-01-02,,,\"missing closing quote",
                             "Bad,install,2026-01-01,2026-01-02,,,\"valid\"x",
                             "Bad,install,2026-01-01,2026-01-02,,,valid,extra"}) {
    try {
      (void)ParseBimConstructionScheduleCsv(prefix + invalid);
      ADD_FAILURE() << "CSV accepted invalid row " << invalid;
    } catch (const std::runtime_error& error) {
      EXPECT_TRUE(std::string_view(error.what()).starts_with("Schedule CSV row 4.")) << error.what();
    }
  }
  EXPECT_THROW((void)ParseBimConstructionScheduleCsv(kHeader), std::runtime_error);
  auto tasks = ParseBimConstructionScheduleCsv(prefix);
  tasks.push_back(tasks.front());
  EXPECT_THROW(ValidateBimConstructionScheduleTasks(tasks), std::runtime_error);
  tasks = ParseBimConstructionScheduleCsv(prefix);
  tasks.front().bindings.front().ifcSourceId = "\xff";
  EXPECT_THROW(ValidateBimConstructionScheduleTasks(tasks), std::runtime_error);
}

TEST(BimConstructionScheduleTest, EvaluatesRecordedFixtureOnBothSidesOfItsBoundaries) {
  std::ifstream file(CONTAINER_SCHEDULE_FIXTURES "/bim-construction-schedule.csv", std::ios::binary);
  ASSERT_TRUE(file);
  const std::string csv{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  const auto tasks = ParseBimConstructionScheduleCsv(csv);
  ASSERT_EQ(tasks.size(), 5u);
  EXPECT_EQ(tasks[4].bindings[0].ifcGuid, "3ZZZZZZZZZZZZZZZZZZZZZ");
  const std::array shell{&tasks[0], &tasks[1]};
  const std::array access{&tasks[2]};
  const std::array fitout{&tasks[3]};

  // The first event is removal, so the element starts present. The later install finish wins.
  EXPECT_EQ(EvaluateBimSchedulePresence(shell, day(5), Track::Planned), Presence::Present);
  for (const auto d : {6, 7}) EXPECT_EQ(EvaluateBimSchedulePresence(shell, day(d), Track::Planned), Presence::Absent);
  for (const auto d : {8, 9}) EXPECT_EQ(EvaluateBimSchedulePresence(shell, day(d), Track::Planned), Presence::Present);
  EXPECT_EQ(EvaluateBimSchedulePresence(shell, day(9), Track::Actual), Presence::Present);
  for (const auto d : {10, 11}) EXPECT_EQ(EvaluateBimSchedulePresence(shell, day(d), Track::Actual), Presence::Absent);
  for (const auto d : {12, 13}) EXPECT_EQ(EvaluateBimSchedulePresence(shell, day(d), Track::Actual), Presence::Present);
  EXPECT_EQ(EvaluateBimScheduleTaskState(tasks[0], day(2), Track::Planned), State::InProgress);
  EXPECT_EQ(EvaluateBimScheduleTaskState(tasks[0], day(8), Track::Planned), State::Complete);
  EXPECT_EQ(EvaluateBimScheduleTaskState(tasks[0], day(8), Track::Actual), State::InProgress);

  EXPECT_EQ(EvaluateBimSchedulePresence(access, day(3), Track::Planned), Presence::Absent);
  EXPECT_EQ(EvaluateBimSchedulePresence(access, day(4), Track::Planned), Presence::Present);
  EXPECT_EQ(EvaluateBimSchedulePresence(access, day(9), Track::Planned), Presence::Present);
  EXPECT_EQ(EvaluateBimSchedulePresence(access, day(10), Track::Planned), Presence::Absent);
  EXPECT_EQ(EvaluateBimSchedulePresence(access, day(11), Track::Planned), Presence::Absent);
  EXPECT_EQ(EvaluateBimSchedulePresence(fitout, day(12), Track::Planned), Presence::Present);
  EXPECT_EQ(EvaluateBimSchedulePresence(fitout, day(12), Track::Actual), Presence::Unknown);
  EXPECT_EQ(EvaluateBimScheduleTaskState(tasks[3], day(12), Track::Actual), State::Unknown);
  EXPECT_EQ(BimScheduleDateRange(tasks), (std::pair{day(2), day(15)}));
}

TEST(BimConstructionScheduleTest, ResolvesRemovalTiesAndActiveTemporaryOverlaysIndependentlyOfRowOrder) {
  const auto install = BimScheduleTask{.action = BimTaskAction::Install, .plannedStart = day(3), .plannedFinish = day(5)};
  const auto remove = BimScheduleTask{.action = BimTaskAction::Remove, .plannedStart = day(5), .plannedFinish = day(7)};
  const auto temporary = BimScheduleTask{.action = BimTaskAction::Temporary, .plannedStart = day(5), .plannedFinish = day(6)};
  for (const auto ordering : {std::array{&install, &remove}, std::array{&remove, &install}}) {
    EXPECT_EQ(EvaluateBimSchedulePresence(ordering, day(4), Track::Planned), Presence::Present);
    EXPECT_EQ(EvaluateBimSchedulePresence(ordering, day(5), Track::Planned), Presence::Absent);
    EXPECT_EQ(EvaluateBimSchedulePresence(ordering, day(6), Track::Planned), Presence::Absent);
    EXPECT_EQ(EvaluateBimSchedulePresence(ordering, day(5), Track::Actual), Presence::Unknown);
  }
  const std::array overlay{&install, &remove, &temporary};
  EXPECT_EQ(EvaluateBimSchedulePresence(overlay, day(5), Track::Planned), Presence::Present);
  EXPECT_EQ(EvaluateBimSchedulePresence(overlay, day(6), Track::Planned), Presence::Absent);
  EXPECT_EQ(EvaluateBimSchedulePresence({}, day(1), Track::Planned), Presence::Unknown);
}

} // namespace
} // namespace container::util
