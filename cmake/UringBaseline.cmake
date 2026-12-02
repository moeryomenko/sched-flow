# Approved A3 qualification target. This identifies the named profile only;
# the separately pinned development provider can be built on other hosts.
set(uring_baseline_name "LINUX-URING-7.3")
set(uring_baseline_machine "x86_64")
set(uring_baseline_release "7.3.6-arch1-2")
set(uring_baseline_build "#1 SMP PREEMPT_DYNAMIC Sat, 28 Nov 2026 21:15:57 +0000")
set(uring_baseline_liburing "2.15")
string(REPLACE "." ";" uring_baseline_version "${uring_baseline_liburing}")
list(GET uring_baseline_version 0 uring_baseline_major)
list(GET uring_baseline_version 1 uring_baseline_minor)
