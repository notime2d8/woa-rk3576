#!/bin/sh
# Download the RTL8852BS Bluetooth patch and config from Armbian's firmware
# repository at the commits PROVENANCE.md names, and check their hashes.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
base=https://raw.githubusercontent.com/armbian/firmware
get() { # commit, file, sha256
    curl -fsSL "$base/$1/rtl_bt/$2" -o "$here/$2.part"
    echo "$3  $here/$2.part" | sha256sum -c --quiet
    mv "$here/$2.part" "$here/$2"
}
get 46c7dd05853051a0ad6b6703fbbf788791acc8c2 rtl8852bs_fw.bin \
    295488bd7d494e656d4c7941ddd45abde60363f31f90015f411e6cfa409dec74
get 7f2e18ecac75d50acb843395ad07a0f2b9a12a50 rtl8852bs_config.bin \
    efa8915db59c5bc30aaa23e1f264656bbf425fcaf091db0954c27752a1d8f7a0
echo "rtl8852bs_fw.bin and rtl8852bs_config.bin are in $here"
