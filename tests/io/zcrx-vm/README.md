# QEMU 82576 RX queue registration fixture

This manual test checks whether the A3 kernel registers an io_uring ZCRX
memory provider on RX queue **1** of QEMU's Intel 82576. It uses a separately
named `schedflow_igb` module, built from pinned Arch Linux `igb` source.
Queue 0 is an ordinary `igb` RX queue. The QEMU process uses a private
initramfs and one NIC on an internal hub with no external backend. It
configures no host networking and runs for at most 90 seconds, followed by
a five-second termination grace period.

## Build and run

The test needs QEMU 11.1.4 with KVM, the A3 `7.3.6-arch1-2` Arch kernel and
its matching stock dependency modules, liburing 2.15, libmnl, a GNU C
compiler, kmod, BusyBox, GNU `timeout`, util-linux `mount`, iproute2 `ip`,
cpio, gzip and zstd. Kbuild uses the signed prepared headers, GCC 16.2.1,
GNU binutils 2.47, and `pahole` 1.32 for module BTF. The build leaves kernel and module checks
enabled. Build with the authenticated private inputs documented in
[igb/inputs.md](igb/inputs.md); the keyring must be independently trusted.
Neither build nor launch requires host root.

Use fresh, private output directories:

```sh
bash tests/io/zcrx-vm/igb/build.sh \
  "$authenticated_inputs" "$trusted_arch_keyring" "$module_build"

bash tests/io/zcrx-vm/run.sh \
  "$module_build/module/schedflow_igb.ko" "$expected_module_sha256" \
  1 "$guest_run"
```

Set `expected_module_sha256` to the reviewed SHA-256 printed by a successful
build. The launcher checks the kernel image digest, module name, vermagic and
module digest. The guest checks the exact kernel release/build, DMI fixture
identity, module bytes, PCI identity, MAC, bound driver and queue number.
`KERNEL_IMAGE` and `BUSYBOX` can override the default paths; the expected
kernel digest does not change. The guest uses no kernel command-line override
for module signatures, io_uring policy or DMA protections.

## Interpreting the serial log

`$guest_run/console.log` records the in-guest module SHA-256, the real
`io_uring_register_ifq` return, and, for success, the returned ID, chunk size
and refill geometry. The driver reports a start with 16 posted descriptors
and a subsequent start with zero provider descriptors after ring close.
`ZCRX_QUEUE_EXIT=0` requires those observations, a valid kernel reply and
guest interface/module shutdown.

The driver uses the kernel [RX queue management callbacks][queues] and
[page-pool netmem APIs][netmem]. The guest enables `tcp-data-split` using
[ethtool generic netlink][rings]. For registration the replacement pool uses
the 82576 PCI DMA device and the selected RX queue. The driver holds a finite
batch of 16 pool buffers and posts them with separate coherent header storage
using the emulator's [header split descriptor mode][qemu]. The stock
device-wide RX/TX disable and controller reset quiesce hardware and NAPI before
old backing is returned. The other queue briefly restarts with the selected
queue. The fixture posts no more provider buffers during the run, delivers no
SKBs from that queue, and submits no receive request or packet traffic.

A registration result alone provides no `.50` qualification. That gate
still requires steering and exact TCP payload/DMA correlation, copy-path
exclusion, lease and refill under pressure, and independent proof of queue
stop, old pool retirement and DMA unmap before reuse. This test never reuses
the mapped area.

[queues]: https://github.com/gregkh/linux/blob/v7.3.6/include/net/netdev_queues.h
[netmem]: https://github.com/gregkh/linux/blob/v7.3.6/Documentation/networking/netmem.rst
[rings]: https://github.com/gregkh/linux/blob/v7.3.6/net/ethtool/rings.c
[qemu]: https://github.com/qemu/qemu/blob/v11.1.4/hw/net/igb_core.c#L1654-L1815
