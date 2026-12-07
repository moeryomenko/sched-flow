#include <cstdlib>
#include <sched-flow/memory/worker.hpp>
#include <thread>
void check(bool value) {
  if (!value)
    std::abort();
}
int main() {
  check(sched_flow::memory::current_worker_resource() == nullptr);
  sched_flow::memory::worker_resource resource;
#if defined(__linux__)
  check(resource.bind());
  check(sched_flow::memory::current_worker_resource() == &resource);
  check(!resource.bind());
  std::thread outsider([&] {
    check(!resource.try_allocate(32, 16));
    check(resource.collect(1, 1) == 0);
    resource.retire();
    check(!resource.bind());
  });
  outsider.join();
  auto *p = resource.try_allocate(32, 16);
  check(p);
  std::thread producer([&] { resource.deallocate(p, 32, 16); });
  producer.join();
  check(resource.collect(0, 1) == 0);
  check(resource.collect(1, 256) == 1);
  check(resource.try_allocate(32, 16) == p);
  resource.retire();
  check(sched_flow::memory::current_worker_resource() == nullptr);
  std::thread successor([&] {
    resource.deallocate(p, 32, 16);
    check(resource.bind());
    check(resource.collect(1, 256) == 1);
    auto *q = resource.try_allocate(32, 16);
    check(q == p);
    resource.deallocate(q, 32, 16);
    resource.retire();
  });
  successor.join();
#else
  check(!resource.bind());
  check(!resource.try_allocate(32, 16));
#endif
}
