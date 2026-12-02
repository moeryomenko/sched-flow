#!/usr/bin/env bash
set -euo pipefail

usage() { echo "Usage: $0 [path/to/sched-flow-files-test]"; }
if [[ ${1:-} == --help ]]; then
	usage
	exit 0
fi
if (($# > 1)); then
	usage >&2
	exit 2
fi
if (($# == 1)) && [[ ! -f $1 || ! -x $1 ]]; then
	echo "Expected an executable regular file: $1" >&2
	exit 2
fi
here=$(cd -- "$(dirname -- "$0")" && pwd)
kernel=${KERNEL_IMAGE:-/lib/modules/$(uname -r)/vmlinuz}
busybox=${BUSYBOX:-/usr/lib/initcpio/busybox}
for file in "$kernel" "$busybox"; do
	[[ -r $file ]] || {
		echo "Cannot read $file (see README.md)" >&2
		exit 1
	}
done
kernel=$(realpath -- "$kernel")
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
root=$work/root
mkdir -p "$root"/{bin,dev,sys,proc,scratch,modules,tmp}
install -m755 "$here/guest-init" "$root/init"

# Preserve loader and library paths used by the host ELF binaries.
copy_program() {
	local src=$1 dest=$2 lib
	install -Dm755 "$src" "$root$dest"
	ldd "$src" >"$work/ldd"
	if grep -F 'not found' "$work/ldd" >&2; then return 1; fi
	while IFS= read -r lib; do
		install -Dm755 "$lib" "$root$lib"
	done < <(awk '/=> \// {print $3} /^[[:space:]]*\// {print $1}' "$work/ldd")
}
"${CXX:-c++}" -std=c++23 -O2 "$here/probe.cpp" -luring -o "$work/probe"
copy_program "$work/probe" /bin/probe
copy_program "$busybox" /bin/busybox
ln -s busybox "$root/bin/sh"
copy_program "$(command -v mount)" /bin/mount
copy_program "$(command -v insmod)" /bin/insmod
if (($# == 1)); then copy_program "$1" /bin/files-test; fi

: >"$root/modules/order"
for driver in nvme ext4; do
	modprobe --show-depends "$driver" >"$work/deps"
	while read -r action path _; do
		[[ $action == insmod ]] || continue
		name=$(basename "$path")
		name=${name%.zst}
		[[ ! -e $root/modules/$name ]] || continue
		case "$path" in
		*.ko.zst) zstd -dqfc "$path" >"$root/modules/$name" ;;
		*.ko) cp -- "$path" "$root/modules/$name" ;;
		*)
			echo "Unsupported module format: $path" >&2
			exit 1
			;;
		esac
		echo "$name" >>"$root/modules/order"
	done <"$work/deps"
done
(
	cd "$root"
	find . -print0 | cpio --null --create --format=newc --owner=0:0 --quiet | gzip -1
) >"$work/initrd.gz"

# Work only on our newly created regular file. QEMU receives no host disks.
truncate -s 128M "$work/nvme.raw"
mkfs.ext4 -q -F "$work/nvme.raw"
(
	cd "$work"
	timeout -k 5s 90s qemu-system-x86_64 -machine q35,accel=kvm -cpu host -smp 2 -m 512M \
		-nodefaults -no-reboot -display none -serial stdio -monitor none -nic none \
		-kernel "$kernel" -initrd initrd.gz \
		-append 'console=ttyS0 rdinit=/init loglevel=4 nvme.poll_queues=1 panic=-1' \
		-drive file=nvme.raw,if=none,id=scratch,format=raw \
		-device nvme,drive=scratch,serial=SCHEDFLOWVM,max_ioqpairs=8
) | tr -d '\r' | tee "$work/console.log"
grep -Fxq 'IOPOLL_VM_EXIT=0' "$work/console.log"
