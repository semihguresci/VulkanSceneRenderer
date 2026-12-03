#include "Container/utility/AssistantHttpTransport.h"

#include <algorithm>
#include <charconv>
#include <string_view>
#include <utility>

#if defined(_WIN32)
#include <Windows.h>
#include <winhttp.h>

#include <array>
#include <condition_variable>
#include <memory>
#include <mutex>
#elif defined(CONTAINER_ASSISTANT_HAS_CURL)
#include <curl/curl.h>

#include <memory>
#endif

namespace container::ui::assistant {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr std::size_t kMaxRequestBytes = 1024 * 1024;
constexpr std::size_t kMaxResponseBytes = 4 * 1024 * 1024;
constexpr auto kMaxConnectTimeout = 30s;
constexpr auto kMaxTotalTimeout = 120s;
constexpr std::string_view kGeminiHost = "generativelanguage.googleapis.com";
constexpr std::string_view kGeminiOrigin = "https://generativelanguage.googleapis.com";
constexpr std::string_view kGeminiModels = "/v1beta/models/";
constexpr std::string_view kGeminiMethod = ":generateContent";
constexpr std::string_view kLocalHost = "127.0.0.1";
constexpr std::string_view kLocalOrigin = "http://127.0.0.1:";
constexpr std::string_view kLocalMethod = "/v1/chat/completions";

struct Destination {
  std::string_view host, path;
  unsigned port;
  bool secure;
};

bool safeToken(std::string_view value, std::size_t maxLength) {
  return !value.empty() && value.size() <= maxLength &&
      std::ranges::all_of(value, [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
      });
}

Destination checkRequest(const HttpRequest& request) {
  if (request.body.empty() || request.body.size() > kMaxRequestBytes ||
      request.responseLimit == 0 || request.responseLimit > kMaxResponseBytes)
    throw HttpError(HttpFailure::InvalidRequest);
  if (request.connectTimeout <= 0ms || request.connectTimeout > kMaxConnectTimeout ||
      request.totalTimeout <= 0ms || request.totalTimeout > kMaxTotalTimeout)
    throw HttpError(HttpFailure::InvalidRequest);

  std::string_view endpoint = request.endpoint;
  if (request.target == HttpTarget::Gemini) {
    if (!safeToken(request.apiKey, 512))
      throw HttpError(HttpFailure::InvalidRequest);
    if (!endpoint.starts_with(kGeminiOrigin))
      throw HttpError(HttpFailure::InvalidRequest);
    endpoint.remove_prefix(kGeminiOrigin.size());
    if (!endpoint.starts_with(kGeminiModels) || !endpoint.ends_with(kGeminiMethod) ||
        endpoint.size() <= kGeminiModels.size() + kGeminiMethod.size() ||
        !safeToken(endpoint.substr(kGeminiModels.size(), endpoint.size() - kGeminiModels.size() -
                 kGeminiMethod.size()), 128))
      throw HttpError(HttpFailure::InvalidRequest);
    return {kGeminiHost, endpoint, 443, true};
  }
  if (request.target != HttpTarget::Loopback || !endpoint.starts_with(kLocalOrigin) ||
      !endpoint.ends_with(kLocalMethod) || endpoint.size() <= kLocalOrigin.size() + kLocalMethod.size())
    throw HttpError(HttpFailure::InvalidRequest);
  if (!request.apiKey.empty())
    throw HttpError(HttpFailure::InvalidRequest);
  const auto portText = endpoint.substr(kLocalOrigin.size(), endpoint.size() - kLocalOrigin.size() -
                                       kLocalMethod.size());
  unsigned port{};
  const auto [end, error] = std::from_chars(portText.data(), portText.data() + portText.size(), port);
  if (error != std::errc{} || end != portText.data() + portText.size() ||
      portText.front() == '0' || port > 65535)
    throw HttpError(HttpFailure::InvalidRequest);
  return {kLocalHost, kLocalMethod, port, false};
}

void checkDeadline(Clock::time_point deadline, std::stop_token stop) {
  if (stop.stop_requested()) throw HttpError(HttpFailure::Cancelled);
  if (Clock::now() >= deadline) throw HttpError(HttpFailure::Timeout);
}

#if defined(_WIN32)

class InternetHandle {
 public:
  explicit InternetHandle(HINTERNET handle) : handle_(handle) {
    if (!handle_) throw HttpError(HttpFailure::Connection);
  }
  ~InternetHandle() { WinHttpCloseHandle(handle_); }
  InternetHandle(const InternetHandle&) = delete;
  InternetHandle& operator=(const InternetHandle&) = delete;
  [[nodiscard]] HINTERNET get() const { return handle_; }

 private:
  HINTERNET handle_;
};

struct WinRequestState {
  explicit WinRequestState(const std::string& data) : requestBody(data) {}
  std::string requestBody;
  std::array<char, 8192> readBuffer{};
  std::mutex mutex;
  std::condition_variable_any changed;
  DWORD status{}, count{}, error{};
};

void CALLBACK winStatus(HINTERNET, DWORD_PTR context, DWORD status, LPVOID detail, DWORD size) noexcept {
  if (!context) return;
  const auto owner = reinterpret_cast<std::shared_ptr<WinRequestState>*>(context);
  if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
    // WinHTTP guarantees this notification is delivered after all others.
    delete owner;
    return;
  }
  if (status != WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE &&
      status != WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE &&
      status != WINHTTP_CALLBACK_STATUS_READ_COMPLETE &&
      status != WINHTTP_CALLBACK_STATUS_REQUEST_ERROR)
    return;
  auto& state = **owner;
  {
    const std::lock_guard lock(state.mutex);
    state.status = status;
    state.count = size;
    if (status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR && detail && size >= sizeof(WINHTTP_ASYNC_RESULT))
      state.error = static_cast<const WINHTTP_ASYNC_RESULT*>(detail)->dwError;
  }
  state.changed.notify_one();
}

[[noreturn]] void winRequestError(DWORD error) {
  throw HttpError(error == ERROR_WINHTTP_TIMEOUT ? HttpFailure::Timeout : HttpFailure::Connection);
}

template <typename Start>
DWORD waitForWinOperation(WinRequestState& state, DWORD expected, Clock::time_point deadline,
                          std::stop_token stop, Start start) {
  checkDeadline(deadline, stop);
  {
    const std::lock_guard lock(state.mutex);
    state.status = state.count = state.error = 0;
  }
  // WinHTTP may run the callback inline, so initiate the call outside the lock.
  if (!start()) winRequestError(GetLastError());
  std::unique_lock lock(state.mutex);
  state.changed.wait_until(lock, stop, deadline, [&] { return state.status != 0; });
  checkDeadline(deadline, stop);
  if (state.status != expected) winRequestError(state.error);
  return state.count;
}

void setWinOption(HINTERNET request, DWORD option, DWORD value) {
  if (!WinHttpSetOption(request, option, &value, sizeof(value)))
    throw HttpError(HttpFailure::Connection);
}

HttpResponse postImpl(const HttpRequest& options, const Destination& destination,
                      Clock::time_point deadline, std::stop_token stop) {
  const InternetHandle session(WinHttpOpen(L"VulkanSceneRenderer Assistant",
      WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS,
      destination.secure ? WINHTTP_FLAG_SECURE_DEFAULTS : WINHTTP_FLAG_ASYNC));
  const auto connect = static_cast<int>((std::min)(options.connectTimeout, options.totalTimeout).count());
  const auto total = static_cast<int>(options.totalTimeout.count());
  if (!WinHttpSetTimeouts(session.get(), connect, connect, total, total))
    throw HttpError(HttpFailure::Connection);

  const std::wstring host(destination.host.begin(), destination.host.end());
  const std::wstring path(destination.path.begin(), destination.path.end());
  const InternetHandle connection(WinHttpConnect(session.get(), host.c_str(),
      static_cast<INTERNET_PORT>(destination.port), 0));
  const InternetHandle request(WinHttpOpenRequest(connection.get(), L"POST", path.c_str(), nullptr,
      WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, destination.secure ? WINHTTP_FLAG_SECURE : 0));
  setWinOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE,
               WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION);
  setWinOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, WINHTTP_OPTION_REDIRECT_POLICY_NEVER);
  setWinOption(request.get(), WINHTTP_OPTION_MAX_RESPONSE_HEADER_SIZE, 16 * 1024);

  std::wstring headers = L"Content-Type: application/json\r\nAccept: application/json\r\n";
  if (destination.secure) {
    headers += L"x-goog-api-key: ";
    headers.append(options.apiKey.begin(), options.apiKey.end());
    headers += L"\r\n";
  }
  const bool added = WinHttpAddRequestHeaders(request.get(), headers.c_str(), static_cast<DWORD>(headers.size()),
                                              WINHTTP_ADDREQ_FLAG_ADD) != FALSE;
  SecureZeroMemory(headers.data(), headers.size() * sizeof(wchar_t));
  if (!added) throw HttpError(HttpFailure::Connection);

  auto state = std::make_shared<WinRequestState>(options.body);
  auto owner = std::make_unique<std::shared_ptr<WinRequestState>>(state);
  auto context = reinterpret_cast<DWORD_PTR>(owner.get());
  if (!WinHttpSetOption(request.get(), WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)) ||
      WinHttpSetStatusCallback(request.get(), winStatus,
          WINHTTP_CALLBACK_FLAG_HANDLES | WINHTTP_CALLBACK_FLAG_SENDREQUEST_COMPLETE |
          WINHTTP_CALLBACK_FLAG_HEADERS_AVAILABLE | WINHTTP_CALLBACK_FLAG_READ_COMPLETE |
          WINHTTP_CALLBACK_FLAG_REQUEST_ERROR, 0) == WINHTTP_INVALID_STATUS_CALLBACK)
    throw HttpError(HttpFailure::Connection);
  // The pending operation can still use its buffers after request handle close.
  // The callback owns this reference until it receives HANDLE_CLOSING.
  owner.release();
  const auto length = static_cast<DWORD>(state->requestBody.size());
  waitForWinOperation(*state, WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, deadline, stop, [&] {
    return WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                              state->requestBody.data(), length, length, context);
  });
  waitForWinOperation(*state, WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, deadline, stop, [&] {
    return WinHttpReceiveResponse(request.get(), nullptr);
  });
  DWORD status{}, size = sizeof(status);
  if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
    throw HttpError(HttpFailure::Connection);
  HttpResponse response{static_cast<unsigned>(status), {}};
  if (status < 200 || status >= 300) return response;

  for (;;) {
    const auto count = waitForWinOperation(*state, WINHTTP_CALLBACK_STATUS_READ_COMPLETE, deadline, stop, [&] {
      return WinHttpReadData(request.get(), state->readBuffer.data(), static_cast<DWORD>(state->readBuffer.size()),
                             nullptr);
    });
    if (!count) return response;
    if (count > state->readBuffer.size() || count > options.responseLimit - response.body.size())
      throw HttpError(HttpFailure::ResponseTooLarge);
    response.body.append(state->readBuffer.data(), count);
  }
}

#elif defined(CONTAINER_ASSISTANT_HAS_CURL)

struct CurlGlobal {
  const CURLcode result = curl_global_init(CURL_GLOBAL_DEFAULT);
  ~CurlGlobal() { if (result == CURLE_OK) curl_global_cleanup(); }
};

struct CurlHeaders {
  curl_slist* first{};
  ~CurlHeaders() { curl_slist_free_all(first); }

  void add(const char* line) {
    auto* entry = curl_slist_append(first, line);
    if (!entry) throw HttpError(HttpFailure::Connection);
    first = entry;
  }
};

struct CurlDownload {
  explicit CurlDownload(std::size_t limit) : limit(limit) {}
  std::size_t limit, headerBytes{};
  std::string body;
  unsigned rejectedStatus{};
  bool overflow{};
};

std::size_t curlBody(char* source, std::size_t size, std::size_t count, void* context) noexcept {
  auto& state = *static_cast<CurlDownload*>(context);
  if (size != 1 || count > state.limit - state.body.size()) {
    state.overflow = true;
    return 0;
  }
  try {
    state.body.append(source, count);
    return count;
  } catch (...) {
    return 0;
  }
}

std::size_t curlHeader(char* source, std::size_t size, std::size_t count, void* context) noexcept {
  auto& state = *static_cast<CurlDownload*>(context);
  constexpr std::size_t maxHeaderBytes = 16 * 1024;
  if (size != 1 || count > maxHeaderBytes - state.headerBytes) {
    state.overflow = true;
    return 0;
  }
  state.headerBytes += count;
  const std::string_view header(source, count);
  if (header.starts_with("HTTP/")) {
    const auto space = header.find(' ');
    if (space != std::string_view::npos && header.size() - space > 3) {
      const auto* start = source + space + 1;
      unsigned status{};
      const auto [end, error] = std::from_chars(start, start + 3, status);
      if (error == std::errc{} && end == start + 3 && status >= 300 && status < 600) {
        state.rejectedStatus = status;
        return 0; // Discard provider error and redirect bodies without reading them.
      }
    }
  }
  return count;
}

struct CurlTransfer {
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy{curl_easy_init(), curl_easy_cleanup};
  std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> multi{curl_multi_init(), curl_multi_cleanup};
  bool attached{};

  ~CurlTransfer() {
    if (attached) curl_multi_remove_handle(multi.get(), easy.get());
  }

  template <typename Value>
  void set(CURLoption option, Value value) {
    if (curl_easy_setopt(easy.get(), option, value) != CURLE_OK)
      throw HttpError(HttpFailure::Connection);
  }

  CURLcode run(Clock::time_point deadline, std::stop_token stop) {
    if (curl_multi_add_handle(multi.get(), easy.get()) != CURLM_OK)
      throw HttpError(HttpFailure::Connection);
    attached = true;
    const std::stop_callback wake(stop, [this] { (void)curl_multi_wakeup(multi.get()); });
    for (;;) {
      checkDeadline(deadline, stop);
      int running{};
      if (curl_multi_perform(multi.get(), &running) != CURLM_OK)
        throw HttpError(HttpFailure::Connection);
      if (!running) break;
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
      const auto interval = static_cast<int>(std::clamp(remaining, decltype(remaining){0},
                                                        decltype(remaining){1000}));
      if (curl_multi_poll(multi.get(), nullptr, 0, interval, nullptr) != CURLM_OK)
        throw HttpError(HttpFailure::Connection);
    }
    checkDeadline(deadline, stop);
    int messages{};
    const auto* result = curl_multi_info_read(multi.get(), &messages);
    if (!result || result->msg != CURLMSG_DONE)
      throw HttpError(HttpFailure::Connection);
    return result->data.result;
  }
};

HttpResponse postImpl(const HttpRequest& options, const Destination& destination,
                      Clock::time_point deadline, std::stop_token stop) {
  static const CurlGlobal global;
  if (global.result != CURLE_OK) throw HttpError(HttpFailure::Unavailable);
  // With the blocking DNS resolver, CURLOPT_NOSIGNAL cannot bound lookups.
  // A local request uses a numeric address, so it does not need a resolver.
  const auto* version = curl_version_info(CURLVERSION_NOW);
  if (destination.secure && (!version || !(version->features & CURL_VERSION_SSL) ||
      !(version->features & CURL_VERSION_ASYNCHDNS)))
    throw HttpError(HttpFailure::Unavailable);

  CurlHeaders headers;
  headers.add("Content-Type: application/json");
  headers.add("Accept: application/json");
  if (destination.secure) {
    const auto keyHeader = "x-goog-api-key: " + options.apiKey;
    headers.add(keyHeader.c_str());
  }

  CurlDownload download(options.responseLimit);
  CurlTransfer transfer;
  if (!transfer.easy || !transfer.multi) throw HttpError(HttpFailure::Connection);
  transfer.set(CURLOPT_URL, options.endpoint.c_str());
  transfer.set(CURLOPT_PROXY, "");
  transfer.set(CURLOPT_NOPROXY, "*");
  transfer.set(CURLOPT_FOLLOWLOCATION, 0L);
  transfer.set(CURLOPT_NETRC, static_cast<long>(CURL_NETRC_IGNORED));
  transfer.set(CURLOPT_NOSIGNAL, 1L);
  transfer.set(CURLOPT_USERAGENT, "VulkanSceneRenderer Assistant");
  transfer.set(CURLOPT_HTTPHEADER, headers.first);
  transfer.set(CURLOPT_POST, 1L);
  transfer.set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(options.body.size()));
  transfer.set(CURLOPT_POSTFIELDS, options.body.c_str());
  transfer.set(CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(options.connectTimeout.count()));
  transfer.set(CURLOPT_TIMEOUT_MS, static_cast<long>(options.totalTimeout.count()));
#if LIBCURL_VERSION_NUM >= 0x075500
  transfer.set(CURLOPT_PROTOCOLS_STR, destination.secure ? "https" : "http");
#else
  transfer.set(CURLOPT_PROTOCOLS, destination.secure ? static_cast<long>(CURLPROTO_HTTPS) :
                                                     static_cast<long>(CURLPROTO_HTTP));
#endif
  if (destination.secure) {
    transfer.set(CURLOPT_SSL_VERIFYPEER, 1L);
    transfer.set(CURLOPT_SSL_VERIFYHOST, 2L);
    transfer.set(CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
  }
  transfer.set(CURLOPT_HEADERFUNCTION, curlHeader);
  transfer.set(CURLOPT_HEADERDATA, &download);
  transfer.set(CURLOPT_WRITEFUNCTION, curlBody);
  transfer.set(CURLOPT_WRITEDATA, &download);

  const auto result = transfer.run(deadline, stop);
  if (download.rejectedStatus) return {download.rejectedStatus, {}};
  if (download.overflow) throw HttpError(HttpFailure::ResponseTooLarge);
  if (result == CURLE_OPERATION_TIMEDOUT) throw HttpError(HttpFailure::Timeout);
  if (result != CURLE_OK) throw HttpError(HttpFailure::Connection);
  long status{};
  if (curl_easy_getinfo(transfer.easy.get(), CURLINFO_RESPONSE_CODE, &status) != CURLE_OK ||
      status < 200 || status >= 600)
    throw HttpError(HttpFailure::Connection);
  return {static_cast<unsigned>(status), status < 300 ? std::move(download.body) : std::string{}};
}

#endif

} // namespace

const char* HttpError::what() const noexcept {
  switch (failure_) {
    case HttpFailure::Unavailable: return "Assistant HTTP transport is unavailable on this build.";
    case HttpFailure::InvalidRequest: return "Assistant HTTP endpoint or request settings are invalid.";
    case HttpFailure::Timeout: return "Assistant request timed out.";
    case HttpFailure::Cancelled: return "Assistant request cancelled.";
    case HttpFailure::Connection: return "Assistant HTTP connection failed.";
    case HttpFailure::ResponseTooLarge: return "The assistant HTTP response exceeded its size limit.";
  }
  return "Assistant HTTP request failed.";
}

bool assistantHttpAvailable() noexcept {
#if defined(_WIN32) || defined(CONTAINER_ASSISTANT_HAS_CURL)
  return true;
#else
  return false;
#endif
}

HttpResponse postAssistantJson(const HttpRequest& request, std::stop_token stop) {
  const auto started = Clock::now();
  if (stop.stop_requested()) throw HttpError(HttpFailure::Cancelled);
  const auto destination = checkRequest(request);
  const auto deadline = started + request.totalTimeout;
  checkDeadline(deadline, stop);
#if defined(_WIN32) || defined(CONTAINER_ASSISTANT_HAS_CURL)
  return postImpl(request, destination, deadline, stop);
#else
  (void)destination;
  throw HttpError(HttpFailure::Unavailable);
#endif
}

} // namespace container::ui::assistant
