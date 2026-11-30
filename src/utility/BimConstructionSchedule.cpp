#include "Container/utility/BimConstructionSchedule.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <ranges>
#include <set>
#include <stdexcept>
#include <unordered_set>

namespace container::util {
namespace {

using namespace std::chrono;
constexpr auto kFirstDay = sys_days{year{1}/January/1}.time_since_epoch().count();
constexpr auto kLastDay = sys_days{year{9999}/December/31}.time_since_epoch().count();
constexpr std::array<std::string_view, 7> kColumns{
    "task_id", "action", "planned_start", "planned_finish", "actual_start", "actual_finish", "bindings"};

[[nodiscard]] bool validDay(int32_t value) {
  return value >= kFirstDay && value <= kLastDay;
}

[[nodiscard]] std::string_view trim(std::string_view value) {
  const auto first = value.find_first_not_of(" \t");
  if (first == std::string_view::npos) return {};
  return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

[[nodiscard]] bool validText(std::string_view value, size_t limit) {
  if (value.empty() || value.size() > limit || trim(value) != value) return false;
  for (size_t i = 0; i < value.size();) {
    const auto first = static_cast<uint8_t>(value[i++]);
    if (first < 0x20 || first == 0x7f) return false;
    if (first < 0x80) continue;
    if (first < 0xc2 || first > 0xf4) return false;
    size_t continuation = first < 0xe0 ? 1 : (first < 0xf0 ? 2 : 3);
    if (continuation > value.size() - i) return false;
    const auto second = static_cast<uint8_t>(value[i++]);
    const uint8_t minimum = first == 0xe0 ? 0xa0 : (first == 0xf0 ? 0x90 : 0x80);
    const uint8_t maximum = first == 0xed ? 0x9f : (first == 0xf4 ? 0x8f : 0xbf);
    if (second < minimum || second > maximum) return false;
    while (--continuation) {
      const auto byte = static_cast<uint8_t>(value[i++]);
      if (byte < 0x80 || byte > 0xbf) return false;
    }
  }
  return true;
}

[[nodiscard]] bool validGuid(std::string_view value) {
  return !value.empty() && value.size() <= kMaxBimScheduleGuidBytes &&
      std::ranges::all_of(value, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
               ch == '_' || ch == '$';
      });
}

[[noreturn]] void rowError(size_t line, std::string_view error) {
  throw std::runtime_error("Schedule CSV row " + std::to_string(line) + ". " + std::string(error));
}

struct CsvRow {
  size_t line{};
  std::vector<std::string> fields;
};

class CsvRows {
public:
  explicit CsvRows(std::string_view csv) : remaining_(csv) {
    if (remaining_.starts_with("\xef\xbb\xbf")) remaining_.remove_prefix(3);
  }

  [[nodiscard]] std::optional<CsvRow> next() {
    while (!remaining_.empty()) {
      CsvRow row{.line = line_};
      for (;;) {
        if (row.fields.size() == kColumns.size()) rowError(row.line, "Expected seven CSV fields.");
        row.fields.push_back(readField(row.line));
        if (remaining_.empty() || remaining_.front() == '\r' || remaining_.front() == '\n') {
          if (!remaining_.empty()) consumeLineBreak();
          break;
        }
        if (remaining_.front() != ',') rowError(row.line, "Expected a delimiter after the quoted field.");
        remaining_.remove_prefix(1);
      }
      if (row.fields.size() != 1 || !row.fields[0].empty()) return row;
    }
    return std::nullopt;
  }

private:
  void consumeLineBreak() {
    const bool crlf = remaining_.starts_with("\r\n");
    remaining_.remove_prefix(crlf ? 2 : 1);
    ++line_;
  }

  [[nodiscard]] std::string readField(size_t rowLine) {
    if (remaining_.empty() || remaining_.front() != '"') {
      const size_t length = remaining_.find_first_of(",\r\n");
      const auto field = remaining_.substr(0, length);
      if (field.find('"') != std::string_view::npos) rowError(rowLine, "Unexpected quote in an unquoted field.");
      remaining_.remove_prefix(field.size());
      return std::string(trim(field));
    }

    remaining_.remove_prefix(1);
    std::string field;
    while (!remaining_.empty()) {
      if (remaining_.front() == '\r' || remaining_.front() == '\n') {
        field.push_back('\n');
        consumeLineBreak();
        continue;
      }
      const char ch = remaining_.front();
      remaining_.remove_prefix(1);
      if (ch == '"') {
        if (!remaining_.starts_with('"')) return std::string(trim(field));
        remaining_.remove_prefix(1);
      }
      field.push_back(ch);
    }
    rowError(rowLine, "Unterminated quoted field.");
  }

  std::string_view remaining_;
  size_t line_{1};
};

[[nodiscard]] BimTaskAction parseAction(std::string_view value) {
  if (value == "install") return BimTaskAction::Install;
  if (value == "remove") return BimTaskAction::Remove;
  if (value == "temporary") return BimTaskAction::Temporary;
  throw std::runtime_error("Action must be install, remove, or temporary.");
}

[[nodiscard]] std::optional<int32_t> optionalDate(std::string_view value) {
  return value.empty() ? std::nullopt : std::optional{ParseBimScheduleDate(value)};
}

[[nodiscard]] std::vector<BimScheduleBinding> parseBindings(std::string_view text) {
  std::vector<BimScheduleBinding> bindings;
  while (true) {
    const auto separator = text.find(';');
    const auto binding = trim(text.substr(0, separator));
    const auto qualifier = binding.find('|');
    const auto guid = trim(binding.substr(0, qualifier));
    const auto sourceId = qualifier == std::string_view::npos ? std::string_view{} : trim(binding.substr(qualifier + 1));
    if (guid.empty() || (qualifier != std::string_view::npos && sourceId.empty()))
      throw std::runtime_error("Expected an IFC GUID or GUID|sourceId for each binding.");
    if (bindings.size() == kMaxBimScheduleBindingsPerTask)
      throw std::runtime_error("Too many bindings for one task.");
    bindings.push_back({std::string(guid), std::string(sourceId)});
    if (separator == std::string_view::npos) return bindings;
    text.remove_prefix(separator + 1);
  }
}

void validateTask(const BimScheduleTask& task, size_t& remainingBindings) {
  if (!validText(task.id, kMaxBimScheduleTaskIdBytes))
    throw std::runtime_error("Task ID is empty, too long, or contains invalid text.");
  if (task.action != BimTaskAction::Install && task.action != BimTaskAction::Remove && task.action != BimTaskAction::Temporary)
    throw std::runtime_error("Action must be install, remove, or temporary.");
  if (!validDay(task.plannedStart) || !validDay(task.plannedFinish) || task.plannedStart > task.plannedFinish)
    throw std::runtime_error("Planned start and finish must be valid dates in chronological order.");
  if ((task.actualStart && !validDay(*task.actualStart)) || (task.actualFinish && !validDay(*task.actualFinish)) ||
      (task.actualStart && task.actualFinish && *task.actualStart > *task.actualFinish))
    throw std::runtime_error("Actual dates must be valid and in chronological order when both are given.");
  if (task.bindings.empty() || task.bindings.size() > kMaxBimScheduleBindingsPerTask || task.bindings.size() > remainingBindings)
    throw std::runtime_error("The schedule requires at least one binding per task and must stay within the binding limits.");
  remainingBindings -= task.bindings.size();
  std::set<std::pair<std::string_view, std::string_view>> bindings;
  for (const auto& binding : task.bindings) {
    if (!validGuid(binding.ifcGuid) || (!binding.ifcSourceId.empty() &&
        (!validText(binding.ifcSourceId, kMaxBimScheduleSourceIdBytes) ||
         binding.ifcSourceId.find_first_of("|;") != std::string::npos)))
      throw std::runtime_error("Invalid IFC GUID or source qualifier.");
    if (!bindings.emplace(binding.ifcGuid, binding.ifcSourceId).second)
      throw std::runtime_error("Duplicate IFC binding in one task.");
  }
}

[[nodiscard]] std::optional<std::pair<int32_t, int32_t>> dates(const BimScheduleTask& task, BimScheduleTrack track) {
  if (track == BimScheduleTrack::Planned) return std::pair{task.plannedStart, task.plannedFinish};
  if (!task.actualStart || !task.actualFinish) return std::nullopt;
  return std::pair{*task.actualStart, *task.actualFinish};
}

} // namespace

int32_t ParseBimScheduleDate(std::string_view date) {
  constexpr std::string_view error = "Expected a valid Gregorian date in YYYY-MM-DD form.";
  if (date.size() != 10 || date[4] != '-' || date[7] != '-') throw std::runtime_error(error.data());
  const auto digits = [&](size_t first, size_t count) {
    int number = 0;
    for (const char ch : date.substr(first, count)) {
      if (ch < '0' || ch > '9') throw std::runtime_error(error.data());
      number = number * 10 + (ch - '0');
    }
    return number;
  };
  const auto y = year{digits(0, 4)};
  const auto calendar = y/month{static_cast<unsigned>(digits(5, 2))}/day{static_cast<unsigned>(digits(8, 2))};
  if (y < year{1} || !calendar.ok()) throw std::runtime_error(error.data());
  return static_cast<int32_t>(sys_days{calendar}.time_since_epoch().count());
}

std::string FormatBimScheduleDate(int32_t value) {
  if (!validDay(value)) throw std::runtime_error("Schedule day is outside the supported Gregorian date range.");
  const year_month_day calendar{sys_days{days{value}}};
  std::string text = "0000-00-00";
  const auto write = [&](unsigned number, size_t offset, size_t count) {
    for (size_t i = offset + count; i > offset;) {
      text[--i] = static_cast<char>('0' + number % 10);
      number /= 10;
    }
  };
  write(static_cast<unsigned>(static_cast<int>(calendar.year())), 0, 4);
  write(static_cast<unsigned>(calendar.month()), 5, 2);
  write(static_cast<unsigned>(calendar.day()), 8, 2);
  return text;
}

std::vector<BimScheduleTask> ParseBimConstructionScheduleCsv(std::string_view csv) {
  if (csv.size() > kMaxBimScheduleCsvBytes) rowError(1, "The file exceeds the 8 MiB schedule limit.");
  CsvRows rows(csv);
  const auto header = rows.next();
  if (!header || !std::ranges::equal(header->fields, kColumns))
    rowError(header ? header->line : 1, "Expected task_id,action,planned_start,planned_finish,actual_start,actual_finish,bindings.");
  std::vector<BimScheduleTask> result;
  std::unordered_set<std::string> ids;
  size_t remainingBindings = kMaxBimScheduleBindings;
  while (const auto row = rows.next()) {
    if (row->fields.size() != kColumns.size()) rowError(row->line, "Expected seven CSV fields.");
    if (result.size() == kMaxBimScheduleTasks) rowError(row->line, "Too many schedule tasks.");
    const auto& fields = row->fields;
    try {
      BimScheduleTask task{.id = fields[0], .action = parseAction(fields[1]),
          .plannedStart = ParseBimScheduleDate(fields[2]), .plannedFinish = ParseBimScheduleDate(fields[3]),
          .actualStart = optionalDate(fields[4]), .actualFinish = optionalDate(fields[5]), .bindings = parseBindings(fields[6])};
      validateTask(task, remainingBindings);
      if (!ids.insert(task.id).second) throw std::runtime_error("Duplicate task ID.");
      result.push_back(std::move(task));
    } catch (const std::runtime_error& error) {
      rowError(row->line, error.what());
    }
  }
  if (result.empty()) rowError(header->line, "The schedule requires at least one task.");
  return result;
}

void ValidateBimConstructionScheduleTasks(std::span<const BimScheduleTask> tasks) {
  if (tasks.empty() || tasks.size() > kMaxBimScheduleTasks)
    throw std::runtime_error("The schedule requires at least one task and must stay within the task limit.");
  std::unordered_set<std::string_view> ids;
  size_t remaining = kMaxBimScheduleBindings;
  for (const auto& task : tasks) {
    validateTask(task, remaining);
    if (!ids.insert(task.id).second) throw std::runtime_error("Duplicate schedule task ID.");
  }
}

std::pair<int32_t, int32_t> BimScheduleDateRange(std::span<const BimScheduleTask> tasks) {
  if (tasks.empty()) return {};
  auto minimum = tasks.front().plannedStart;
  auto maximum = tasks.front().plannedFinish;
  const auto include = [&](int32_t value) {
    minimum = std::min(minimum, value);
    maximum = std::max(maximum, value);
  };
  for (const auto& task : tasks) {
    include(task.plannedStart);
    include(task.plannedFinish);
    if (task.actualStart) include(*task.actualStart);
    if (task.actualFinish) include(*task.actualFinish);
  }
  return {minimum, maximum};
}

BimSchedulePresence EvaluateBimSchedulePresence(std::span<const BimScheduleTask* const> tasks,
                                               int32_t day, BimScheduleTrack track) {
  struct Event {
    int32_t date;
    bool removal;
  };
  std::optional<Event> earliest, latest;
  bool temporary = false;
  bool bound = false;
  for (const auto* task : tasks) {
    if (!task) continue;
    bound = true;
    const auto interval = dates(*task, track);
    if (!interval) return BimSchedulePresence::Unknown;
    const auto [start, finish] = *interval;
    if (task->action == BimTaskAction::Temporary) {
      temporary |= day >= start && day < finish;
      continue;
    }
    const bool removal = task->action == BimTaskAction::Remove;
    const Event event{removal ? start : finish, removal};
    if (!earliest || event.date < earliest->date || (event.date == earliest->date && removal)) earliest = event;
    if (event.date <= day && (!latest || event.date > latest->date || (event.date == latest->date && removal))) latest = event;
  }
  if (!bound) return BimSchedulePresence::Unknown;
  const bool permanent = latest ? !latest->removal : (earliest && earliest->removal);
  return temporary || permanent ? BimSchedulePresence::Present : BimSchedulePresence::Absent;
}

BimScheduleTaskState EvaluateBimScheduleTaskState(const BimScheduleTask& task, int32_t day, BimScheduleTrack track) {
  const auto interval = dates(task, track);
  if (!interval) return BimScheduleTaskState::Unknown;
  if (day < interval->first) return BimScheduleTaskState::Pending;
  return day >= interval->second ? BimScheduleTaskState::Complete : BimScheduleTaskState::InProgress;
}

} // namespace container::util
