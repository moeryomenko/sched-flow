# Arch Linux `igb` inputs

The fixture module retains the stock driver's GPL-2.0-only terms and Intel
notices; the prepared module source directory includes the pinned GPL text.
`guest-driver.patch` applies to the [`igb` source][driver] of commit
`bba1a17262fbcd7bbc9c40220391c0765ff09c08`, named by the signed [Arch
tag][tag] `v7.3.6-arch1`. `source.blobs` pins all 22 stock driver files by
Git blob ID. The Arch [package recipe][recipe] adds the `-2` package release
suffix. The build takes the following previously acquired files:

```text
AUTHENTICATED_INPUT_DIRECTORY/
  arch-linux-tag.payload             # signed tag text, excluding signature
  arch-linux-tag.sig                 # detached OpenPGP signature of that text
  linux-headers-7.3.6.arch1-2-x86_64.pkg.tar.zst
  linux-headers-7.3.6.arch1-2-x86_64.pkg.tar.zst.sig
  source/
    LICENSES/preferred/GPL-2.0
    drivers/net/ethernet/intel/igb/<files in source.blobs>
```

`build.sh` checks SHA-256, verifies the tag and [prepared headers package][headers]
signatures against the supplied Arch keyring and checks for signer
`83BC8889351B5DEBBB68416EB8AC08600F108CDF`. It verifies each stock file and
extracts the signed build tree into the output directory. It does not install
system headers or modules. Local output includes the patched module source,
build tree and, on success, the `.ko` and its SHA-256 in the build output.
Module output depends on the specified toolchain and prepared tree. The
build sets fixed Kbuild metadata and maps absolute source paths out of debug
information.

[driver]: https://github.com/archlinux/linux/tree/bba1a17262fbcd7bbc9c40220391c0765ff09c08/drivers/net/ethernet/intel/igb
[tag]: https://api.github.com/repos/archlinux/linux/git/tags/9769fbb6e6713c712b2ad36584eeef52598c2b95
[recipe]: https://gitlab.archlinux.org/archlinux/packaging/packages/linux/-/blob/7.3.6.arch1-2/PKGBUILD
[headers]: https://archive.archlinux.org/packages/l/linux-headers/linux-headers-7.3.6.arch1-2-x86_64.pkg.tar.zst
