#include "producer_clock.hpp"
#include "producer_diag.hpp"

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
void require(bool condition) {
  if (!condition)
    throw std::runtime_error("producer clock test assertion failed");
}
} // namespace

int main() {
  try {
    using producer_clock::bracket;

    using producer_clock::deadline;

    using producer_diag::sleep_absolute;

    require((deadline({100, 110, 200}, 250) == bracket{150, 160}));

    require((deadline({100, 110, 200}, 190) == bracket{90, 100}));

    require((deadline({0, 0, 0}, 0) == bracket{0, 0}));

    require(!deadline({-1, -1, 200}, 250));

    require(!deadline({110, 100, 200}, 250));

    require(
        !deadline({200, 210, 100}, std::numeric_limits<std::int64_t>::max()));

    require(!deadline({100, 110, std::numeric_limits<std::int64_t>::max()},
                      std::numeric_limits<std::int64_t>::min()));

    int calls{};
    sleep_absolute(timespec{7, 11}, [&calls](timespec target) {
      require(target.tv_sec == 7);
      require(target.tv_nsec == 11);
      return ++calls == 1 ? EINTR : 0;
    });
    require(calls == 2);

    bool timer_error{};
    try {
      sleep_absolute(timespec{9, 13}, [](timespec) { return EINVAL; });
    } catch (const std::system_error &) {
      timer_error = true;
    }
    require(timer_error);

    require(::setenv("SCHED_FLOW_PRODUCER_DIAG", "1", 1) == 0);

    producer_diag::capture capture(1);

    capture.tid = 1;
    capture.start = {10, 11, 20};
    capture.finish = {50, 51, 60};
    capture.count = 1;

    auto &item = capture.rows[0];

    item.planned = 5;
    item.begin = 12;
    item.prepared = 13;
    item.conversion = {14, 15, 24};
    item.target_steady = 25;
    item.wait_return = 30;
    item.submit_before = 31;
    item.submit_after = 32;
    item.entry = 33;
    item.returned = 34;
    item.end = 35;
    item.attempted = true;

    require(producer_diag::valid(capture));

    item.returned = 31;

    require(!producer_diag::valid(capture));

    item.returned = 34;
    item.conversion.mono_before = -1;

    require(!producer_diag::valid(capture));
  } catch (std::exception const &error) {
    std::cerr << "producer clock test failed: " << error.what() << '\n';
    return 1;
  }
  return 0;
}
