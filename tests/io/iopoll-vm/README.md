# Local IOPOLL check

From the repository root, run:

```sh
tests/io/iopoll-vm/run.sh
```

The standalone probe creates an `IORING_SETUP_IOPOLL` ring, preallocates an
`O_DIRECT` regular file on guest ext4, checks the write and read completion byte
counts, and compares the 4 KiB payload. It uses no ordinary-I/O fallback.
Success prints `IOPOLL direct write and readback: 4096 bytes verified` and
`IOPOLL_VM_EXIT=0`. A guest error, a QEMU failure, or a 90-second timeout fails
the host command. Redirect stdout and stderr to keep a log.

The runner boots the running host's kernel image in an x86-64 KVM guest
with two vCPUs, 512 MiB of RAM, and an emulated NVMe controller with a poll
queue. It creates a 128 MiB sparse disk image and a minimal initramfs under
`TMPDIR`, and removes them on exit. It needs no guest image, network, `sudo`,
host block device, or host mount. This checks guest IOPOLL functionality even
if polled reads on the host filesystem return `EOPNOTSUPP`. VM timings do
not qualify physical storage or minimum-wait latency.

## Host requirements

Tested on Arch Linux x86-64 with QEMU 11.1.4, the A3 kernel
`7.3.6-arch1-2`, and liburing 2.15. Run as a user with access to `/dev/kvm`.
The runner uses Bash, QEMU (`qemu-system-x86_64`), a C++23 compiler and
liburing development files, kmod, util-linux `mount`, e2fsprogs `mkfs.ext4`,
BusyBox with `sh` and `poweroff`, GNU coreutils, `ldd`, awk, grep, find, cpio,
gzip and zstd. Host executables copied into the guest must be dynamically
linked. The kernel must support initramfs, ext4 and NVMe; loadable modules
must be available for the running kernel, uncompressed or zstd-compressed.

`KERNEL_IMAGE` defaults to `/lib/modules/$(uname -r)/vmlinuz`; `BUSYBOX`
defaults to `/usr/lib/initcpio/busybox`. Override either path for a different
host layout. Use a kernel image matching the installed modules. `CXX` selects
the compiler executable.

## Sched-Flow POLL matrix

For A4 POLL qualification, also pass a trusted `sched-flow-files-test` built
from a revision implementing the four `poll-iopoll*` modes. In that checkout:

```sh
cmake --preset gcc -DSCHED_FLOW_BUILD_URING=ON -DSCHED_FLOW_LIBURING_VERSION=2.15
cmake --build --preset gcc --target sched-flow-files-test --parallel 2
```

From the checkout containing the VM runner:

```sh
tests/io/iopoll-vm/run.sh /path/to/poll-checkout/build/gcc/tests/io/sched-flow-files-test
```

After the standalone smoke check, the guest runs IOPOLL with minimum-wait
batching off/on and io-wq ceilings unset/set. The harness verifies the
guest's named kernel identity and exercises the capability-only FILE API.
Each row checks its exit status and requires its storage-ring report.
An older binary without polling modes is
not a substitute. The guest fixture covers FILE functionality on the
named kernel and liburing tuple. Its timing samples are functional
diagnostics.

## DEVICE A4

Build the private DEVICE guest binary and pass it to the same VM runner:

```sh
cmake --preset gcc -DSCHED_FLOW_BUILD_URING=ON -DSCHED_FLOW_LIBURING_VERSION=2.15
cmake --build --preset gcc --target sched-flow-uring-device-guest --parallel 2
tests/io/iopoll-vm/run.sh --device build/gcc/tests/io/sched-flow-uring-device-guest
```

DEVICE mode boots the guest from the initramfs and attaches only a newly
created, unmounted 128 MiB regular-file-backed QEMU NVMe namespace with
`discard=unmap` and serial `SCHEDFLOW-DEVICE-A4`. The guest verifies the
serial, capacity, and `nvme` driver before invoking the test. The test
verifies the actual exclusively opened descriptor's model, serial, driver,
capacity and disk sequence before granting the command and range. The
provider retains that open description for this ring.

`--device-alt` runs the same test with a 96 MiB image, serial
`SCHEDFLOW-DEVICE-ALT`, a different resource identity, and a grant at
6 MiB. It uses capability-only DEVICE startup.

The test checks ordinary and development startup are disabled, then checks
rejection of a wrong generation, unknown command, out-of-window range and
unaligned range before any device SQE. The SQE is `IORING_OP_URING_CMD`
with `BLOCK_URING_CMD_DISCARD`, offset 4,194,304 and count 4,096, both in
bytes. The guest compares direct reads before and after the command. The
middle block must change from `0xa5` to zero, and the 4 KiB sentinels at
4,190,208 (`0x5a`) and 4,198,400 (`0x3c`) must remain intact. This is the
expected effect of this virtual fixture; discard does not generally
promise zero reads on other devices.

Success requires one terminal CQE, retention of the byte charge and
close barrier through the terminal result, and a quiescent owner after the
access-release event. The runner requires `DEVICE_VM_EXIT=0` and removes
the private disk and initramfs on exit.

The named A4 fixture was exercised on QEMU 11.1.4 with KVM, `q35`, two
x86-64 vCPUs and 512 MiB of RAM, using the A3 kernel build and liburing
2.15. The live discard produced one CQE with `res=0` and `flags=0`.
