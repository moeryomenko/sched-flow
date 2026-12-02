#!/usr/bin/env bash
set -euo pipefail

if (($# != 3)); then
	echo "Usage: $0 AUTHENTICATED_INPUT_DIRECTORY TRUSTED_ARCH_KEYRING NEW_OUTPUT_DIRECTORY" >&2
	exit 2
fi

here=$(cd -- "$(dirname -- "$0")" && pwd)
input=$(realpath -- "$1")
keyring=$(realpath -- "$2")
output=$(realpath -m -- "$3")
release=7.3.6-arch1-2
archive=linux-headers-7.3.6.arch1-2-x86_64.pkg.tar.zst
signer=83BC8889351B5DEBBB68416EB8AC08600F108CDF
source_dir="$input/source/drivers/net/ethernet/intel/igb"
license="$input/source/LICENSES/preferred/GPL-2.0"

(
	cd -- "$input"
	sha256sum --strict --check <<'EOF'
bf3d246164df0c3ca092929c4c219f43dcedc2f7e4ee95d51970836d7c17c7a8  linux-headers-7.3.6.arch1-2-x86_64.pkg.tar.zst
2fedb4a7023875191b99fe4fe50385f4a262543a7431620c1abf8be1859b27ee  linux-headers-7.3.6.arch1-2-x86_64.pkg.tar.zst.sig
4efb69b513edfb85adbaa1c7900a147d28c4925fa9401197217379d43e237ee6  arch-linux-tag.payload
b2e17bb883de478e7b9c9ece522a64bb81058c2eef6f32bba87e875e63a7403a  arch-linux-tag.sig
8780e78a1a737e127f25a65f6d95269bffd36158dc261114de7859b490bfc5aa  source/LICENSES/preferred/GPL-2.0
EOF
)
verify_signature() {
	gpgv --keyring "$keyring" --status-fd 1 "$1" "$2" |
		awk -v signer="$signer" '$2 == "VALIDSIG" && $3 == signer { print; valid = 1 }
                                END { exit !valid }'
}
verify_signature "$input/$archive.sig" "$input/$archive"
verify_signature "$input/arch-linux-tag.sig" "$input/arch-linux-tag.payload"
grep -Fx 'object bba1a17262fbcd7bbc9c40220391c0765ff09c08' "$input/arch-linux-tag.payload"
while read -r sha name; do
	if [[ $(git hash-object --no-filters -- "$source_dir/$name") != "$sha" ]]; then
		echo "Unexpected Git blob: $source_dir/$name" >&2
		exit 1
	fi
	printf '%s  %s\n' "$sha" "$name"
done <"$here/source.blobs"

mkdir -- "$output"
module="$output/module"
mkdir -- "$module"
headers_path="usr/lib/modules/$release/build"
headers="$output/$headers_path"
tar --extract --file "$input/$archive" --directory "$output" \
	--no-same-owner --no-same-permissions "$headers_path"
[[ $(<"$headers/include/config/kernel.release") == "$release" ]]
(
	cd -- "$headers"
	sha256sum --strict --check <<'EOF'
56bf02156663bc4c13c2edb8e0de8c5f8b9d0374d88308186fc7dec967ba49db  Module.symvers
EOF
)
while read -r sha name; do
	cp -- "$source_dir/$name" "$module/$name"
	[[ $(git hash-object --no-filters -- "$module/$name") == "$sha" ]]
done <"$here/source.blobs"
cp -- "$license" "$module/COPYING"
(
	cd -- "$module"
	patch --batch --forward --fuzz=0 -p1 <"$here/guest-driver.patch"
)

# Pin build metadata and remove output-directory names from debug information.
make --jobs=2 -C "$headers" M="$module" \
	KBUILD_BUILD_TIMESTAMP='2026-11-28 21:15:57 UTC' \
	KBUILD_BUILD_USER=linux KBUILD_BUILD_HOST=archlinux \
	"KCFLAGS=-ffile-prefix-map=$module=/schedflow-igb -ffile-prefix-map=$headers=/linux" \
	modules
modinfo "$module/schedflow_igb.ko"
sha256sum "$module/schedflow_igb.ko"
