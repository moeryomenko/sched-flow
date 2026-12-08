#include "placement.hpp"

int main() {
  const perf_placement::snapshot before{true, 3, 10, {{10, {3}}, {11, {3}}}};

  auto after = before;
  if (!perf_placement::matched(before, after, 3))
    return 1;

  after.threads[1].cpus.push_back(4);

  if (perf_placement::matched(before, after, 3))
    return 2;

  after = before;

  after.threads.pop_back();

  if (perf_placement::matched(before, after, 3))
    return 3;

  after = before;
  after.caller_cpu = 4;

  if (perf_placement::matched(before, after, 3))
    return 4;

  after = before;
  after.available = false;

  if (perf_placement::matched(before, after, 3))
    return 5;

  after = before;
  after.caller_tid = 99;

  if (perf_placement::matched(before, after, 3))
    return 6;

  return 0;
}
