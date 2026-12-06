#include <sched-flow/stop_token.hpp>

namespace {

namespace sf = sched_flow;

struct ordinary_query {};
struct forwarding_by_base : sf::forwarding_query_t {};

struct opt_out : sf::forwarding_query_t {
  constexpr bool query(const sf::forwarding_query_t &) const noexcept {
    return false;
  }
};

struct opt_in {
  constexpr bool query(const sf::forwarding_query_t &tag) const noexcept {
    return &tag == &sf::forwarding_query;
  }
};

static_assert(sf::stoppable_token<sf::inplace_stop_token>);
static_assert(sf::unstoppable_token<sf::never_stop_token>);
static_assert(sf::forwarding_query(sf::get_stop_token));
static_assert(!sf::forwarding_query(ordinary_query{}));
static_assert(sf::forwarding_query(forwarding_by_base{}));
static_assert(!sf::forwarding_query(opt_out{}));
static_assert(sf::forwarding_query(opt_in{}));
constexpr auto copied_forwarding_query = sf::forwarding_query;
static_assert(copied_forwarding_query(opt_in{}));

struct environment {
  sf::inplace_stop_token token;

  sf::inplace_stop_token
  query(const sf::get_stop_token_t &tag) const & noexcept {
    if (&tag == &sf::get_stop_token) {
      return token;
    }

    return {};
  }
};

} // namespace

int main() {
  sf::inplace_stop_source source;
  const auto token = source.get_token();

  const auto copied_get_stop_token = sf::get_stop_token;
  if (copied_get_stop_token(environment{token}) != token) {
    return 1;
  }

  int calls = 0;
  auto notify = [&calls]() noexcept { ++calls; };
  sf::stop_callback_for_t<decltype(source.get_token()), decltype(notify)>
      callback(sf::get_stop_token(environment{token}), notify);

  return source.request_stop() && token.stop_requested() && calls == 1 ? 0 : 1;
}
