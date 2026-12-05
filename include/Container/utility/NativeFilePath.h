#pragma once

#include <filesystem>
#include <system_error>

namespace container::util {

// Keep extended-length Windows paths at filesystem boundaries. Receipts and
// user-facing paths can retain their normal spelling.
[[nodiscard]] inline std::filesystem::path nativeFilePath(const std::filesystem::path& path) {
#ifdef _WIN32
  constexpr auto legacyPathLimit = 260;
  auto preferred = path;
  preferred.make_preferred();
  if (preferred.empty() || (preferred.is_absolute() && preferred.native().size() < legacyPathLimit) ||
      preferred.native().starts_with(L"\\\\?\\") || preferred.native().starts_with(L"\\\\.\\"))
    return preferred;
  std::error_code error;
  auto absolute = std::filesystem::absolute(preferred, error);
  if (error)
    return preferred;
  absolute = absolute.lexically_normal();
  absolute.make_preferred();
  const auto& text = absolute.native();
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
