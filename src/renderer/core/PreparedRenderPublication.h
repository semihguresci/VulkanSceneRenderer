#pragma once

#include <exception>
#include <stdexcept>
#include <stop_token>
#include <type_traits>
#include <utility>

namespace container::renderer::detail {

// A synchronous, single-use gate on the render thread. The caller owns typed
// candidates on the stack between prepare() and publish(). Abandoning that
// scope releases only detached resources. After exchange the same owners hold
// the retired state until completion and destruction in dependency order.
template<class Retire>
class PreparedRenderPublication final {
 public:
  PreparedRenderPublication(std::stop_token stop, Retire retire)
      : stop_(std::move(stop)), retire_(std::move(retire)) {}
  PreparedRenderPublication(const PreparedRenderPublication&) = delete;
  PreparedRenderPublication& operator=(const PreparedRenderPublication&) = delete;

  template<class Admit>
  [[nodiscard]] bool prepare(Admit&& admit) {
    static_assert(std::is_void_v<std::invoke_result_t<Admit&>>);
    consume(Phase::Initial);
    if (stop_.stop_requested()) return false;
    admit();
    if (stop_.stop_requested()) return false;
    retire_();
    if (stop_.stop_requested()) return false;
    phase_ = Phase::Preparing;
    return true;
  }

  template<class Validate, class Exchange, class Complete>
  [[nodiscard]] bool publish(Validate&& validate, Exchange&& exchange, Complete&& complete) {
    static_assert(std::is_void_v<std::invoke_result_t<Validate&>>);
    static_assert(std::is_void_v<std::invoke_result_t<Exchange&>> && std::is_nothrow_invocable_v<Exchange&>);
    static_assert(std::is_void_v<std::invoke_result_t<Complete&>> && std::is_nothrow_invocable_v<Complete&>);
    consume(Phase::Preparing);
    if (stop_.stop_requested()) return false;
    retire_();
    if (stop_.stop_requested()) return false;
    validate();
    if (stop_.stop_requested()) return false;

    // Commit boundary. Only allocation-free exchanges and completion are
    // permitted from here. A late stop cannot split publication and receipt.
    exchange();
    complete();
    return true;
  }

 private:
  enum class Phase { Initial, Preparing, Consumed };
  void consume(Phase expected) {
    if (std::exchange(phase_, Phase::Consumed) != expected)
      throw std::logic_error("Render publication already used or out of order");
  }

  static_assert(std::is_void_v<std::invoke_result_t<Retire&>>);
  std::stop_token stop_;
  Retire retire_;
  Phase phase_{Phase::Initial};
};

// Every participant was checked before the first exchange. Losing one beyond
// that point is an invariant violation even in builds without assertions.
inline void requirePublicationExchange(bool exchanged) noexcept {
  if (!exchanged) std::terminate();
}

} // namespace container::renderer::detail
