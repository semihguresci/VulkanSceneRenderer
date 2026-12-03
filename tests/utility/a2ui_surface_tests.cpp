#include "Container/utility/A2uiSurface.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

namespace {

namespace a2ui = container::ui::a2ui;
using Json = nlohmann::json;

Json message(std::string_view kind, Json body) {
  return {{"version", "1.0"}, {std::string(kind), std::move(body)}};
}

Json create(std::string_view id, Json model = Json::object()) {
  return message("createSurface", {{"surfaceId", id}, {"catalogId", a2ui::kCatalogId}, {"dataModel", model}});
}

Json components(std::string_view id, Json rows) {
  return message("updateComponents", {{"surfaceId", id}, {"components", rows}});
}

Json update(std::string_view id, std::string_view path, Json value) {
  return message("updateDataModel", {{"surfaceId", id}, {"path", path}, {"value", value}});
}

Json remove(std::string_view id) {
  return message("deleteSurface", {{"surfaceId", id}});
}

Json timingTree() {
  return Json::parse(R"([
    {"id":"root","component":"Column","children":["reading","selector","refresh"]},
    {"id":"reading","component":"Value","label":"Measured GPU pass sum","unit":"ms","value":{"@path":"/host/gpuPassSumMs"}},
    {"id":"selector","component":"Select","label":"Detail","value":{"@path":"/detail"},
     "options":[{"label":"Summary","value":"summary"},{"label":"Full","value":"full"}]},
    {"id":"refresh","component":"Button","label":"Read GPU timing","action":{"functionCall":{"@call":"refreshGpuTimings"}}}
  ])");
}

const Json& data(const a2ui::SurfaceStore& store, std::string_view surfaceId) {
  return store.surfaces().find(surfaceId)->second.dataModel;
}

std::vector<Json> fixtureMessages() {
  std::ifstream input(std::filesystem::path(CONTAINER_A2UI_FIXTURE_DIR) / "editor-surfaces.jsonl");
  std::vector<Json> messages;
  for (std::string line; std::getline(input, line);) {
    if (!line.empty()) messages.push_back(Json::parse(line));
  }
  return messages;
}

TEST(A2uiSurface, ReplaysTheSchemaCheckedFixture) {
  a2ui::SurfaceStore store;
  const auto session = store.beginSession();
  const auto messages = fixtureMessages();
  ASSERT_FALSE(messages.empty());
  std::size_t maxSurfaces = 0;
  bool initialTiming = false;
  bool updatedTiming = false;
  for (const auto& entry : messages) {
    ASSERT_TRUE(store.apply(session, entry)) << store.lastError() << "\n" << entry;
    maxSurfaces = std::max(maxSurfaces, store.surfaces().size());
    for (const auto& [id, surface] : store.surfaces()) {
      for (const auto& [componentId, component] : surface.components) {
        const auto* value = store.resolve(surface, component.value);
        initialTiming |= value && value->is_number() && value->get<double>() == 8.4;
        updatedTiming |= value && value->is_number() && value->get<double>() == 7.6;
      }
    }
  }
  EXPECT_GE(maxSurfaces, 2u);
  EXPECT_TRUE(initialTiming);
  EXPECT_TRUE(updatedTiming);
}

TEST(A2uiSurface, RejectsEachPinnedNegativeFixture) {
  const auto messages = fixtureMessages();
  std::ifstream input(std::filesystem::path(CONTAINER_A2UI_FIXTURE_DIR) / "negative-cases.json");
  ASSERT_TRUE(input.is_open());
  const auto cases = Json::parse(input);
  ASSERT_FALSE(cases.empty());
  for (const auto& entry : cases) {
    SCOPED_TRACE(entry.at("name").get<std::string>());
    a2ui::SurfaceStore store;
    const auto session = store.beginSession();
    const auto prefix = entry.at("afterMessages").get<std::size_t>();
    ASSERT_LE(prefix, messages.size());
    for (std::size_t index = 0; index < prefix; ++index)
      ASSERT_TRUE(store.apply(session, messages[index])) << store.lastError();
    const auto count = store.surfaces().size();
    EXPECT_FALSE(store.apply(session, entry.at("message")));
    EXPECT_FALSE(store.lastError().empty());
    EXPECT_EQ(store.surfaces().size(), count);
  }
}

TEST(A2uiSurface, KeepsSelectionAndIdentityAcrossIncrementalComponents) {
  a2ui::SurfaceStore store;
  const auto session = store.beginSession();
  ASSERT_TRUE(store.apply(session, create("metrics", {{"detail", "summary"}}))) << store.lastError();
  ASSERT_TRUE(store.apply(session, components("metrics", timingTree()))) << store.lastError();
  const auto generation = store.surfaces().at("metrics").generation;

  EXPECT_FALSE(store.setSelection(session, "metrics", "selector", "unsupported"));
  EXPECT_EQ(data(store, "metrics").at("detail"), "summary");
  ASSERT_TRUE(store.setSelection(session, "metrics", "selector", "full"));
  EXPECT_EQ(data(store, "metrics").at("detail"), "full");

  auto row = timingTree().at(2);
  row["label"] = "Presentation detail";
  ASSERT_TRUE(store.apply(session, components("metrics", Json::array({row})))) << store.lastError();
  EXPECT_EQ(store.surfaces().at("metrics").generation, generation);
  EXPECT_EQ(store.surfaces().at("metrics").components.at("selector").label, "Presentation detail");
  EXPECT_EQ(data(store, "metrics").at("detail"), "full");
}

TEST(A2uiSurface, ReservesHostBindingsAndLocalActions) {
  a2ui::SurfaceStore store;
  const auto session = store.beginSession();
  ASSERT_TRUE(store.apply(session, create("metrics", {{"detail", "summary"}})));
  ASSERT_TRUE(store.apply(session, components("metrics", timingTree()))) << store.lastError();

  EXPECT_FALSE(store.apply(session, update("metrics", "/host/gpuPassSumMs", 123)));
  EXPECT_FALSE(store.apply(session, update("metrics", "/", {{"host", {{"gpuPassSumMs", 123}}}})));
  EXPECT_FALSE(store.apply(session, message("callRendererFunction", {{"surfaceId", "metrics"},
                                                                      {"functionCall", {{"@call", "refreshGpuTimings"}}}})));
  EXPECT_EQ(store.activate(session, "metrics", "refresh"), a2ui::Action::RefreshGpuTimings);
  EXPECT_FALSE(store.activate(session, "metrics", "reading").has_value());
  EXPECT_FALSE(store.activate(session + 1, "metrics", "refresh").has_value());
  store.setGpuPassSumMs(1.25);
  const auto& surface = store.surfaces().at("metrics");
  ASSERT_NE(store.resolve(surface, surface.components.at("reading").value), nullptr);
  EXPECT_EQ(*store.resolve(surface, surface.components.at("reading").value), 1.25);
  EXPECT_FALSE(data(store, "metrics").contains("host"));
}

TEST(A2uiSurface, RejectsUnsupportedAndCyclicUpdatesWithoutLosingTheSurface) {
  a2ui::SurfaceStore store;
  const auto session = store.beginSession();
  ASSERT_TRUE(store.apply(session, create("metrics", {{"detail", "summary"}})));
  ASSERT_TRUE(store.apply(session, components("metrics", timingTree()))) << store.lastError();
  const auto count = store.surfaces().at("metrics").components.size();

  auto unknown = create("unsupported");
  unknown["createSurface"]["catalogId"] = "https://invalid.example/catalog";
  EXPECT_FALSE(store.apply(session, unknown));
  EXPECT_FALSE(store.lastError().empty());
  EXPECT_FALSE(store.apply(session, components("metrics", Json::parse(R"([{"id":"selector","component":"Script"}])"))));
  EXPECT_FALSE(store.apply(session, components("metrics", Json::parse(R"([{"id":"root","component":"Column","children":["root"]}])"))));
  auto invalid = timingTree().at(3);
  invalid["unknownProperty"] = true;
  EXPECT_FALSE(store.apply(session, components("metrics", Json::array({invalid}))));
  EXPECT_EQ(store.surfaces().at("metrics").components.size(), count);
  EXPECT_EQ(store.surfaces().at("metrics").components.at("selector").type, a2ui::ComponentType::Select);
  EXPECT_EQ(data(store, "metrics").at("detail"), "summary");
}

TEST(A2uiSurface, CancelsLateMessagesAndAllowsOrderedIdReuse) {
  a2ui::SurfaceStore store;
  const auto first = store.beginSession();
  ASSERT_TRUE(store.apply(first, create("metrics")));
  const auto retired = store.surfaces().at("metrics").generation;
  EXPECT_FALSE(store.apply(first, create("metrics")));
  ASSERT_TRUE(store.apply(first, remove("metrics")));
  ASSERT_TRUE(store.apply(first, create("metrics", {{"value", 8.4}})));
  EXPECT_NE(store.surfaces().at("metrics").generation, retired);

  store.cancelSession();
  EXPECT_TRUE(store.surfaces().empty());
  EXPECT_FALSE(store.apply(first, update("metrics", "/value", 2)));
  const auto replacement = store.beginSession();
  ASSERT_TRUE(store.apply(replacement, create("metrics", {{"value", 7.6}})));
  EXPECT_FALSE(store.apply(first, update("metrics", "/value", 2)));
  EXPECT_EQ(data(store, "metrics").at("value"), 7.6);
  ASSERT_TRUE(store.apply(replacement, update("metrics", "/value", nullptr)));
  EXPECT_FALSE(data(store, "metrics").contains("value"));
  ASSERT_TRUE(store.apply(replacement, update("metrics", "/", {{"value", 4}})));
  EXPECT_EQ(data(store, "metrics").at("value"), 4);
}

} // namespace
