#include <sched-flow/io.hpp>
#include <sched-flow/net.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>
#include <system_error>

#if defined(TEST_WITHOUT_EXCEPTIONS) &&                                        \
    (defined(__cpp_exceptions) || defined(_CPPUNWIND))
#error "This installed consumer must have exceptions disabled."
#endif

namespace {
namespace io = sched_flow::io;
namespace memory = sched_flow::memory;
namespace net = sched_flow::net;

auto check_identity_and_effects() -> bool {
  constexpr io::request_identity request{.context_generation = 2,
                                         .owner_index = 0,
                                         .logical_id = 14,
                                         .native_id = 0};

  constexpr io::resource_identity resource{.context_generation = 2,
                                           .owner_index = 0,
                                           .resource_id = 1,
                                           .resource_generation = 5};

  static_assert(request.valid() && !io::request_identity{}.valid());

  static_assert(resource.valid() && !io::resource_identity{}.valid());

  static_assert(resource != io::resource_identity{2, 0, 1, 6});

  static_assert(resource != io::resource_identity{2, 1, 1, 5});

  static_assert(request != io::request_identity{3, 0, 14, 0});

  static_assert(request != io::request_identity{2, 0, 14, 42});

  io::io_error const error{.code = std::make_error_code(std::errc::timed_out),
                           .operation = io::operation_kind::connect,
                           .identity = request,
                           .confirmed_bytes = 0,
                           .effects = io::effect_state::unknown,
                           .stop = io::stop_reason::deadline};

  io::transfer_result const eof{0, io::end_condition::end_of_stream};

  net::datagram_result const empty_message{};

  net::datagram_result const partial{
      .copied_bytes = 12, .original_bytes = 28, .peer = {}, .truncated = true};

  io::io_error const failed_write{.code =
                                      std::make_error_code(std::errc::io_error),
                                  .operation = io::operation_kind::write,
                                  .identity = {2, 0, 15, 42},
                                  .confirmed_bytes = 12,
                                  .effects = io::effect_state::confirmed_prefix,
                                  .stop = io::stop_reason::requested};

  return error.code == std::errc::timed_out && error.identity == request &&
         error.effects == io::effect_state::unknown &&
         error.stop == io::stop_reason::deadline &&
         error.confirmed_bytes == 0 && eof.bytes == 0 &&
         eof.end == io::end_condition::end_of_stream &&
         empty_message.copied_bytes == 0 && !empty_message.original_bytes &&
         !empty_message.truncated && partial.copied_bytes == 12 &&
         partial.original_bytes == 28 && partial.truncated &&
         failed_write.confirmed_bytes == 12 &&
         failed_write.effects == io::effect_state::confirmed_prefix &&
         failed_write.identity.native_id == 42 &&
         io::io_error{}.effects == io::effect_state::unknown;
}

auto check_lease() -> bool {
  memory::root_account root;
  memory::unit_slot slot(root);

  std::array<std::byte, 16> backing{};
  memory::reserve_request const request{&slot, backing, backing.size()};

  memory::reservation reservation;
  if (!root.configure(16, 1, 1) ||
      !root.try_reserve({&request, 1}, {&reservation, 1})) {
    return false;
  }

  auto lease = reservation.materialize();
  auto const identity = lease.identity();
  {
    auto slice = io::slice_buffer(lease, 4, 8, memory::access_mode::read_write);
    if (!slice || slice->identity() != identity) {
      return false;
    }

    backing[7] = std::byte{42};

    auto immutable = memory::const_buffer_lease::slice(*slice, 2, 4);
    auto read =
        io::owned_read_result::make(*slice, 3, 1, io::end_condition::none);
    auto const past_end = io::owned_read_result::make(*slice, 9, 0);
    auto const too_long = io::owned_read_result::make(*slice, 7, 2);
    auto const overflow = io::owned_read_result::make(
        *slice, 2, std::numeric_limits<std::uint64_t>::max());
    auto const end = io::owned_read_result::make(
        *slice, 8, 0, io::end_condition::end_of_stream);

    auto const empty = io::owned_read_result::make({}, 0, 0);

    auto const readonly =
        io::slice_buffer(*slice, 0, 8, memory::access_mode::read_only);
    if (!readonly ||
        io::slice_buffer(*readonly, 0, 1, memory::access_mode::read_write) !=
            std::unexpected(memory::memory_error::access_denied) ||
        !immutable || !*immutable || immutable->identity() != identity ||
        immutable->bytes().data() != &backing[6] || !read ||
        read->buffer.identity() != identity || read->offset != 3 ||
        read->bytes != 1 || past_end || too_long || overflow || !end || empty) {
      return false;
    }

    io::mutable_buffer borrowed = backing;
    io::const_buffer observed = borrowed;

    lease.reset();

    slice->reset();

    auto view = read->view();

    auto empty_view = end->view();
    if (slot.idle() || !view || view->data() != &observed[7] ||
        (*view)[0] != std::byte{42} || !empty_view || !empty_view->empty() ||
        end->end != io::end_condition::end_of_stream) {
      return false;
    }

    read->offset = std::numeric_limits<std::uint64_t>::max();

    auto nested = immutable->slice(1, 2);
    if (read->view() || !nested || nested->identity() != identity ||
        nested->bytes()[0] != std::byte{42} ||
        immutable->slice(4, 1) !=
            std::unexpected(memory::memory_error::invalid_range)) {
      return false;
    }
  }

  if (!slot.idle() || !root.try_reserve({&request, 1}, {&reservation, 1})) {
    return false;
  }

  auto next = reservation.materialize();
  auto const next_identity = next.identity();
  {
    auto immutable = memory::const_buffer_lease::slice(next, 0, 0);
    next.reset();

    if (!immutable || !*immutable || !immutable->bytes().empty() ||
        immutable->identity() != next_identity || slot.idle()) {
      return false;
    }

    auto const usage = root.try_usage();
    if (!usage || usage->retained != backing.size() || usage->reserved != 0) {
      return false;
    }
  }

  return slot.idle() && next_identity.owner == identity.owner &&
         next_identity != identity;
}

auto check_endpoint_text() -> bool {
  struct text_case {
    std::string_view input;
    std::string_view canonical;
  };

  constexpr text_case cases[]{
      {"127.0.0.1:0", "127.0.0.1:0"},
      {"255.255.255.255:65535", "255.255.255.255:65535"},
      {"[::]:0", "[::]:0"},
      {"[::1]:80", "[::1]:80"},
      {"[1::]:1", "[1::]:1"},
      {"[2001:0DB8:0:0:1:0:0:a%4294967295]:443",
       "[2001:db8::1:0:0:a%4294967295]:443"},
      {"[::FFFF:192.0.2.128]:00080", "[::ffff:192.0.2.128]:80"},
      {"[2001:db8:0:1:2:3:4:5%0]:9", "[2001:db8:0:1:2:3:4:5]:9"},
      {"[1:2:3:4:5:6:192.0.2.128]:4", "[1:2:3:4:5:6:c000:280]:4"},
      {"[ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff%4294967295]:65535",
       "[ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff%4294967295]:65535"},
  };
  for (auto const &test : cases) {
    auto parsed = net::parse_endpoint(test.input);
    if (!parsed) {
      return false;
    }

    std::array<char, net::max_endpoint_text_size> output{};

    auto text = net::format_endpoint(*parsed, output);
    if (!text || *text != test.canonical) {
      return false;
    }

    auto round_trip = net::parse_endpoint(*text);
    if (!round_trip || *round_trip != *parsed ||
        net::endpoint_hash{}(*parsed) != net::endpoint_hash{}(*round_trip)) {
      return false;
    }

    output.fill('?');

    auto short_output = std::span{output}.first(test.canonical.size() - 1);
    if (net::format_endpoint(*parsed, short_output) !=
            std::unexpected(net::endpoint_error::short_output) ||
        output.front() != '?') {
      return false;
    }
  }

  constexpr std::string_view malformed[]{"",
                                         ":0",
                                         "1.2.3.4",
                                         "1.2.3.4:65536",
                                         "1.2.3.4:+1",
                                         "1.2.3.4:-0",
                                         "1.2.3.4:1x",
                                         "1.2.3.:1",
                                         "1.02.3.4:1",
                                         "256.0.0.1:1",
                                         "1.2.3.4.:1",
                                         "1.2.3.4.5:1",
                                         "::1:80",
                                         "[::1]",
                                         "[::1]:",
                                         "[::1%]:1",
                                         "[::1%eth0]:1",
                                         "[::1%4294967296]:1",
                                         "[:::]:1",
                                         "[1::2::3]:1",
                                         "[::1:]:1",
                                         "[:1::]:1",
                                         "[1:2:3:4:5:6:7]:1",
                                         "[1:2:3:4:5:6:7:8::]:1",
                                         "[::1:2:3:4:5:6:7:8]:1",
                                         "[1:2:3:4:5:6:7:8:9]:1",
                                         "[1.2.3.4::]:1",
                                         "[::1.2.3.]:1",
                                         "[::1.2.3.4:5]:1",
                                         "[::ffff:1.02.3.4]:1",
                                         "[1:2:3:4:5:6:7:192.0.2.1]:1"};
  for (auto const test : malformed) {
    if (net::parse_endpoint(test) !=
        std::unexpected(net::endpoint_error::invalid_text)) {
      return false;
    }
  }

  auto const ipv4 = net::parse_endpoint("192.0.2.128:80");

  auto const mapped = net::parse_endpoint("[::ffff:192.0.2.128]:80");

  auto const scoped = net::parse_endpoint("[::ffff:192.0.2.128%2]:80");

  auto const other_port = net::parse_endpoint("[::ffff:192.0.2.128]:81");

  constexpr net::endpoint default_endpoint;

  static_assert(default_endpoint.ipv4() && !default_endpoint.ipv6() &&
                default_endpoint.port() == 0);

  return ipv4 && mapped && scoped && other_port &&
         *ipv4 == net::endpoint{net::ipv4_address{{192, 0, 2, 128}}, 80} &&
         !ipv4->ipv6() && !scoped->ipv4() && scoped->ipv6() &&
         scoped->ipv6()->scope_id == 2 && scoped->port() == 80 &&
         *ipv4 != *mapped && *mapped != *scoped && *mapped != *other_port;
}
} // namespace

int main() {
  if (!check_identity_and_effects()) {
    return 1;
  }

  if (!check_lease()) {
    return 2;
  }

  if (!check_endpoint_text()) {
    return 3;
  }

  return 0;
}
