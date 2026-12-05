#pragma once

#include <filesystem>

namespace container::util {

// Keep extended-length Windows paths at filesystem boundaries. Receipts and
// user-facing paths can retain their normal spelling.
[[nodiscard]] inline std::filesystem::path nativeFilePath(const std::filesystem::path& path) {
#ifdef _WIN32
  auto preferred = path;
  preferred.make_preferred();
  if (preferred.native().starts_with(L"\\\\?\\") || preferred.native().starts_with(L"\\\\.\\"))
    return preferred;
  auto absolute = std::filesystem::absolute(preferred).lexically_normal();
  absolute.make_preferred();
  const auto& text = absolute.native();
  constexpr auto legacyPathLimit = 260;
  if (text.size() < legacyPathLimit)
    return preferred;
  // The extended namespace requires absolute paths and backslashes.
  if (text.starts_with(L"\\\\"))
    return std::filesystem::path(L"\\\\?\\UNC\\" + text.substr(2));
  return std::filesystem::path(L"\\\\?\\" + text);
#else
  return path;
#endif
}

}  // namespace container::util
