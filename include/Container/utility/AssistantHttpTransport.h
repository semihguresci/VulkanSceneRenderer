#pragma once

#include <chrono>
#include <cstddef>
#include <exception>
#include <stop_token>
#include <string>

namespace container::ui::assistant {

enum class HttpTarget { Gemini, Loopback };
enum class HttpFailure { Unavailable, InvalidRequest, Timeout, Cancelled, Connection, ResponseTooLarge };

class HttpError : public std::exception {
 public:
  explicit HttpError(HttpFailure failure) noexcept : failure_(failure) {}
  [[nodiscard]] HttpFailure failure() const noexcept { return failure_; }
  [[nodiscard]] const char* what() const noexcept override;

 private:
  HttpFailure failure_;
};

struct HttpRequest {
  HttpTarget target{HttpTarget::Loopback};
  std::string endpoint;
  std::string body;
  std::string apiKey;
  std::chrono::milliseconds connectTimeout{5000};
  std::chrono::milliseconds totalTimeout{30000};
  std::size_t responseLimit{1024 * 1024};
};

struct HttpResponse {
  unsigned statusCode{};
  std::string body;
};

[[nodiscard]] bool assistantHttpAvailable() noexcept;

// Call on the provider worker. Only 2xx responses carry a body. Transport
// failures throw HttpError with fixed messages suitable for display.
[[nodiscard]] HttpResponse postAssistantJson(const HttpRequest& request, std::stop_token stop = {});

} // namespace container::ui::assistant
