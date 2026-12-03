#!/usr/bin/env bash
set -euo pipefail

if (($# != 4)) || [[ $3 != 1 || ! $2 =~ ^[a-f0-9]{64}$ ]]; then
	echo "Usage: $0 SCHEDFLOW_IGB_KO EXPECTED_MODULE_SHA256 1 NEW_RUN_DIRECTORY" >&2
	exit 2
fi

here=$(cd -- "$(dirname -- "$0")" && pwd)
module=$(realpath -- "$1")
module_hash=$2
queue=$3
work=$(realpath -m -- "$4")
release=7.3.6-arch1-2
kernel=${KERNEL_IMAGE:-/lib/modules/$release/vmlinuz}
busybox=${BUSYBOX:-/usr/lib/initcpio/busybox}
kernel_hash=071e7c01602601f2b04af4a60fa180b103aedbba6e2c921089390b758f33e941
for file in "$kernel" "$module" "$busybox"; do
	if [[ ! -r $file ]]; then
		echo "Cannot read required guest input: $file" >&2
		exit 1
	fi
done
if [[ $(sha256sum <"$kernel") != "$kernel_hash  -" ||
$(sha256sum <"$module") != "$module_hash  -" ]]; then
	echo "Guest kernel or module digest differs from its pin" >&2
	exit 1
fi
[[ $(modinfo -F name "$module") == schedflow_igb ]]
[[ $(modinfo -F vermagic "$module") == "$release "* ]]
[[ $(pkg-config --modversion liburing) == 2.15 ]]
qemu_version=$(qemu-system-x86_64 --version)
[[ $qemu_version == "QEMU emulator version 11.1.4"$'\n'* ]]
printf '%s\n' "$qemu_version"
printf 'guest kernel SHA-256: %s\n' "$kernel_hash"
printf 'expected module SHA-256: %s\n' "$module_hash"

mkdir -- "$work"
root=$work/root
mkdir -p "$root"/{bin,dev,sys,proc,modules}
copy_program() {
	local src=$1 dest=$2 lib
	install -Dm755 "$src" "$root$dest"
	ldd "$src" >"$work/ldd"
	if grep -F 'not found' "$work/ldd" >&2; then
		return 1
	fi
	while IFS= read -r lib; do
		install -Dm755 "$lib" "$root$lib"
	done < <(awk '/=> \// {print $3} /^[[:space:]]*\// {print $1}' "$work/ldd")
}
read -r -a flags <<<"$(pkg-config --cflags --libs liburing libmnl)"
"${CC:-cc}" -std=gnu17 -O2 -Wall -Wextra -Wpedantic -Werror \
	"$here/register.c" "${flags[@]}" -o "$work/register"
copy_program "$work/register" /bin/register
copy_program "$busybox" /bin/busybox
ln -s busybox "$root/bin/sh"
copy_program "$(command -v mount)" /bin/mount
copy_program "$(command -v insmod)" /bin/insmod
copy_program "$(command -v rmmod)" /bin/rmmod
copy_program "$(command -v ip)" /bin/ip
copy_program "$(command -v timeout)" /bin/timeout

install -m755 "$here/guest-init" "$root/init"
install -m644 "$module" "$root/modules/schedflow_igb.ko"
[[ $(sha256sum <"$root/modules/schedflow_igb.ko") == "$module_hash  -" ]]
printf '%s  /modules/schedflow_igb.ko\n' "$module_hash" >"$root/module.sha256"
printf '%s\n' "$queue" >"$root/queue"
IFS=, read -r -a dependencies <<<"$(modinfo -F depends "$module")"
: >"$root/modules/order"
for driver in "${dependencies[@]}"; do
	modprobe --set-version "$release" --show-depends "$driver" >"$work/deps"
	while read -r action path _; do
		[[ $action == insmod ]] || continue
		name=${path##*/}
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
	cd -- "$root"
	find . -print0 | cpio --null --create --format=newc --owner=0:0 --quiet | gzip -n -1
) >"$work/initrd.gz"

# The only NIC is connected to an internal hub with no other port or backend.
timeout -k 5s 90s qemu-system-x86_64 -machine q35,accel=kvm -cpu host -smp 2 -m 512M \
	-nodefaults -no-reboot -display none -serial stdio -monitor none -nic none \
	-smbios 'type=1,manufacturer=SchedFlow,product=ZCRX queue fixture' \
	-netdev 'hubport,id=isolated,hubid=0' \
	-device 'igb,netdev=isolated,mac=52:54:00:5a:50:01' \
	-kernel "$kernel" -initrd "$work/initrd.gz" \
	-append 'console=ttyS0 rdinit=/init loglevel=6 panic=-1' |
	tr -d '\r' | tee "$work/console.log"
grep -Fxq 'ZCRX_QUEUE_EXIT=0' "$work/console.log"
