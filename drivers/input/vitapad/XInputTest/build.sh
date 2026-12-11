#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Build VitaXInputTest for ARM64 and x64 on Linux with clang and lld-link.
# No Windows SDK libraries are needed: the import libraries for kernel32
# and advapi32 are generated from the functions the program uses.
#   build.sh [output directory]   (default: out/xinput-test)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
out=${1:-$repo/out/xinput-test}
work=$out/build
mkdir -p "$work"

cat > "$work/kernel32.def" <<'EOF'
LIBRARY KERNEL32.dll
EXPORTS
  CloseHandle
  CreateFileW
  ExitProcess
  GetCommandLineW
  GetModuleFileNameW
  GetProcAddress
  GetStdHandle
  GetTickCount64
  LoadLibraryW
  Sleep
  WriteFile
EOF
cat > "$work/advapi32.def" <<'EOF'
LIBRARY ADVAPI32.dll
EXPORTS
  RegCloseKey
  RegEnumKeyExW
  RegOpenKeyExW
  RegQueryValueExW
EOF

for arch in arm64 x64; do
    case $arch in
        arm64) target=aarch64-pc-windows-msvc; dlltool=arm64; machine=arm64 ;;
        x64) target=x86_64-pc-windows-msvc; dlltool=i386:x86-64; machine=x64 ;;
    esac
    for dll in kernel32 advapi32; do
        llvm-dlltool-22 -m "$dlltool" -d "$work/$dll.def" -l "$work/$dll-$arch.lib"
    done
    clang-22 --target=$target -O2 -ffreestanding -fno-builtin -fno-stack-protector \
        -Wall -Wextra -Werror -c "$here/VitaXInputTest.c" -o "$work/VitaXInputTest-$arch.obj"
    lld-link-22 /machine:$machine /subsystem:console,6.02 /entry:Start /nodefaultlib \
        /dynamicbase /nxcompat /opt:ref /opt:icf /release \
        "/out:$out/VitaXInputTest-$arch.exe" "$work/VitaXInputTest-$arch.obj" \
        "$work/kernel32-$arch.lib" "$work/advapi32-$arch.lib"
done
ls -l "$out"/VitaXInputTest-*.exe
