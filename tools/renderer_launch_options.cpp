#include "Container/launch/LaunchRequest.h"

#include <fstream>
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
  if (argc != 3 || (std::string_view(argv[1]) != "--check" && std::string_view(argv[1]) != "--write")) {
    std::cerr << "Usage: RendererLaunchOptions --check|--write renderer_launch_options.json\n";
    return 2;
  }
  const auto json = container::launch::description();
  if (std::string_view(argv[1]) == "--write") {
    std::ofstream out(argv[2], std::ios::binary);
    out << json;
    out.close();
    if (out) return 0;
    std::cerr << "Cannot write " << argv[2] << '\n';
    return 1;
  }
  std::ifstream in(argv[2]);
  if (in && std::string(std::istreambuf_iterator<char>(in), {}) == json && !in.bad()) return 0;
  std::cerr << "Missing or stale renderer launch description. Run RendererLaunchOptions --write " << argv[2] << '\n';
  return 1;
}
