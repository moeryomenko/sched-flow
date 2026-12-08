#include "actual_work.hpp"

#include <cstdint>
#include <sstream>
#include <string>

int main() {
  std::ostringstream failed;

  perf_batch::write_actual_work(failed, false, 1, 4, 33);
  if (failed.str() != "\"actual_segments\":null,\"actual_logical_bytes\":null,"
                      "\"actual_segments_basis\":\"verified_completions_"
                      "x_configured_geometry\"")
    return 1;

  std::ostringstream verified;

  perf_batch::write_actual_work(verified, true, 3, 5, 33);
  if (verified.str() != "\"actual_segments\":15,\"actual_logical_bytes\":792,"
                        "\"actual_segments_basis\":\"verified_completions_"
                        "x_configured_geometry\"")
    return 2;

  return 0;
}
