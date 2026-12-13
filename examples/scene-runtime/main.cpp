// An independent host. No application, graphics SDK or windowing headers.
#include <Container/renderer/runtime/SceneRuntime.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {
namespace fs = std::filesystem;
using namespace container::renderer;
using Position = std::array<float, 3>;

void require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

template<class Action>
void expectError(Action action, std::string_view reason) {
  try {
    action();
  } catch (const std::exception& e) {
    if (std::string_view(e.what()).find(reason) == std::string_view::npos) throw;
    std::cout << "rejected " << e.what() << '\n';
    return;
  }
  throw std::runtime_error("Expected failure was accepted");
}

void capture(const RuntimeFrame& frame, const fs::path& output, std::string_view name) {
  const auto path = output / (std::string(name) + ".ppm");
  std::ofstream file;
  file.exceptions(std::ios::failbit | std::ios::badbit);
  file.open(path, std::ios::binary);
  file << "P6\n" << frame.width << ' ' << frame.height << "\n255\n";
  for (size_t i = 0; i < frame.rgba.size(); i += 4)
    file.write(reinterpret_cast<const char*>(frame.rgba.data() + i), 3);
  file.close();
  std::cout << name << " frame=" << frame.frame << " scene=" << frame.sceneRevision
            << " target=" << frame.targetGeneration << " " << frame.width << 'x' << frame.height << '\n';
}

void exercise(const fs::path& shaders, const fs::path& output, bool validation) {
  fs::create_directories(output);
  // Only disrupt a private copy. Keep the installed shaders read-only.
  auto stages = shaders;
  if (validation) {
    stages = output / ("stages-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    require(fs::create_directory(stages), "Could not create private shader directory");
    for (auto name : {"geometry_debug.vert.spv", "geometry_debug.frag.spv"})
      fs::copy_file(shaders / name, stages / name);
  }
  SceneRuntime session(stages, 160, 96, validation);
  auto device = session.device();
  require(!device.surface && !device.swapchain && !device.presentationQueue && device.validation == validation,
          "Unexpected presentation resources or validation state");
  std::cout << "device=" << device.name << " driver=" << device.driverVersion
            << " surface=none swapchain=none presentQueue=none validation=" << device.validation << '\n';
  expectError([&] { (void)session.render(); }, "scene");
  bool refused = false;
  std::thread other([&] {
    try { session.resize(17, 13); }
    catch (const std::logic_error&) { refused = true; }
  });
  other.join();
  require(refused, "A foreign thread accessed the runtime");

  // A near triangle is drawn first. The farther panel must stay behind it.
  constexpr Position nearTriangle[]{{-.4f, -.5f, .8f}, {.4f, -.5f, .8f}, {0, .75f, .8f}};
  constexpr Position backPanel[]{{-.8f, -.65f, .2f}, {.8f, -.65f, .2f},
                                 {.8f, .65f, .2f}, {-.8f, .65f, .2f}};
  constexpr std::uint32_t triangle[]{0, 1, 2}, quad[]{0, 1, 2, 0, 2, 3}, invalid[]{0, 1, 3};
  RuntimeMesh scene[]{{nearTriangle, triangle}, {backPanel, quad}};
  scene[0].worldFromLocal[12] = -.25f;
  session.submit(scene);
  auto first = session.render();
  capture(first, output, "first");
  const RuntimeMesh malformed[]{{nearTriangle, invalid}};
  expectError([&] { session.submit(malformed); }, "index");
  expectError([&] { session.resize(0, 96); }, "extent");
  expectError([&] { session.resize(UINT32_MAX, UINT32_MAX); }, "readback buffer size");
  if (validation) {
    // Fail after allocating replacement targets, descriptors and a vertex module.
    const auto fragment = stages / "geometry_debug.frag.spv";
    const auto held = stages / "held.spv";
    fs::rename(fragment, held);
    expectError([&] { session.resize(224, 128); }, "geometry_debug.frag.spv");
    fs::rename(held, fragment);
  }
  session.resize(160, 96);
  auto retained = session.render();
  require(first.rgba == retained.rgba && first.targetGeneration == retained.targetGeneration &&
          first.sceneRevision == retained.sceneRevision, "Failed update replaced published state");
  capture(retained, output, "retained");

  scene[0].worldFromLocal[12] = .25f;
  session.submit(scene);
  capture(session.render(), output, "moved");
  session.resize(224, 128);
  auto camera = runtimeIdentity;
  camera[13] = .125f;
  capture(session.render(camera), output, "resized");
}
} // namespace

int main(int argc, char** argv) {
  try {
    if (argc < 3 || argc > 4 || (argc == 4 && std::string_view(argv[3]) != "--validation"))
      throw std::invalid_argument("Usage: scene_runtime_host <shader-directory> <output> [--validation]");
    const fs::path shaders = argv[1], output = argv[2];
    const bool validation = argc == 4;
    expectError([&] { SceneRuntime bad(shaders / "missing", 32, 32, validation); }, "geometry_debug");
    for (int cycle = 1; cycle <= 2; ++cycle) {
      exercise(shaders, output / std::to_string(cycle), validation);
      std::cout << "cycle=" << cycle << " teardown=complete\n";
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "Scene host failed: " << e.what() << '\n';
    return 1;
  }
}
