#include <sched-flow/version.hpp>

#include <expected>
#include <string_view>

#define STRINGIFY_IMPL(value) #value
#define STRINGIFY(value) STRINGIFY_IMPL(value)

constexpr std::string_view version_from_parts =
    STRINGIFY(SCHED_FLOW_VERSION_MAJOR) "." STRINGIFY(
        SCHED_FLOW_VERSION_MINOR) "." STRINGIFY(SCHED_FLOW_VERSION_PATCH);
static_assert(version_from_parts == SCHED_FLOW_VERSION);

#ifdef EXPECTED_VERSION
static_assert(std::string_view{SCHED_FLOW_VERSION} == EXPECTED_VERSION);
#endif

int main() { return *std::expected<int, int>{0}; }
