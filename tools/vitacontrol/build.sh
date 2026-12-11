#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Build VitaControl.exe for ARM64 (the Vita) and x64 (previews under Wine),
# and storetest.exe and sharetest.exe (x64), the checks of the graphics
# option store and of file sharing,
# on Linux with clang-cl and lld-link 22, the MSVC 14.44 static CRT and the
# Windows SDK 10.0.26100 in $VITA_WIN_TOOLCHAIN.
#   build.sh [output directory]   (default: out/vitacontrol)
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
out=${1:-$repo/out/vitacontrol}
tc=${VITA_WIN_TOOLCHAIN:?set VITA_WIN_TOOLCHAIN to the MSVC CRT + Windows SDK folder}
msvc=$tc/crt/Contents/VC/Tools/MSVC/14.44.35207
sdk=$tc/sdkinc/10.0.26100.0
mkdir -p "$out/build"
# The option list of the Graphics page must match its sources.
python3 "$here/gen_options.py" --check

# The program icon: drawn by make_icon.py (Python with Pillow) unless vitacontrol.ico is already here.
[ -f "$here/vitacontrol.ico" ] || python3 "$here/make_icon.py"
printf '1 ICON "vitacontrol.ico"\n' > "$out/build/vitacontrol.rc"
cp "$here/vitacontrol.ico" "$out/build/"
llvm-rc-22 /nologo "/fo$out/build/vitacontrol.res" "$out/build/vitacontrol.rc"

for arch in arm64 x64; do
    case $arch in
        arm64) target=aarch64-pc-windows-msvc ;;
        x64) target=x86_64-pc-windows-msvc ;;
    esac
    objs=""
    for src in main pad system keyboard keyboard-focus graphics_store share; do
        clang-cl-22 --target=$target /nologo /c /O2 /W4 /WX /MT /GS /guard:cf /std:c11 \
            /D_WIN32_WINNT=0x0A00 /DNTDDI_VERSION=0x0A00000C \
            -Wno-unused-parameter -Wno-missing-field-initializers -Wno-nonportable-include-path \
            -Xclang -ivfsoverlay -Xclang "$tc/sdk-overlay.yaml" \
            /imsvc "$msvc/include" /imsvc "$sdk/ucrt" /imsvc "$sdk/um" /imsvc "$sdk/shared" \
            "/Fo$out/build/$src-$arch.obj" "$here/$src.c"
        objs="$objs $out/build/$src-$arch.obj"
    done
    lld-link-22 /nologo /machine:$arch /subsystem:windows,10.0 /dynamicbase /nxcompat /guard:cf \
        /opt:ref /opt:icf /release "/out:$out/VitaControl-$arch.exe" \
        "/libpath:$msvc/lib/$arch" "/libpath:$tc/sdklib/c/um/$arch" "/libpath:$tc/sdklib/c/ucrt/$arch" \
        $objs "$out/build/vitacontrol.res" libcmt.lib libucrt.lib libvcruntime.lib kernel32.lib user32.lib gdi32.lib shell32.lib \
        ole32.lib oleaut32.lib uuid.lib uiautomationcore.lib advapi32.lib cfgmgr32.lib setupapi.lib powrprof.lib shcore.lib pdh.lib \
        netapi32.lib crypt32.lib iphlpapi.lib bcrypt.lib
done
cp "$out/VitaControl-arm64.exe" "$out/VitaControl.exe"

# storetest: a console check of graphics_store.c on a scratch registry key
# (x64, for Wine):  wine.sh "$out/storetest.exe"
objs=""
for src in storetest graphics_store; do
    clang-cl-22 --target=x86_64-pc-windows-msvc /nologo /c /O2 /W4 /WX /MT /GS /guard:cf /std:c11 \
        /D_WIN32_WINNT=0x0A00 /DNTDDI_VERSION=0x0A00000C \
        -Wno-unused-parameter -Wno-missing-field-initializers -Wno-nonportable-include-path \
        -Xclang -ivfsoverlay -Xclang "$tc/sdk-overlay.yaml" \
        /imsvc "$msvc/include" /imsvc "$sdk/ucrt" /imsvc "$sdk/um" /imsvc "$sdk/shared" \
        "/Fo$out/build/$src-test-x64.obj" "$here/$src.c"
    objs="$objs $out/build/$src-test-x64.obj"
done
lld-link-22 /nologo /machine:x64 /subsystem:console,10.0 /dynamicbase /nxcompat /guard:cf \
    /opt:ref /opt:icf /release "/out:$out/storetest.exe" \
    "/libpath:$msvc/lib/x64" "/libpath:$tc/sdklib/c/um/x64" "/libpath:$tc/sdklib/c/ucrt/x64" \
    $objs libcmt.lib libucrt.lib libvcruntime.lib kernel32.lib user32.lib advapi32.lib

# sharetest: a console check of share.c (the password, its DPAPI round trip,
# the folder choices and the state rules) on a scratch key, with no account,
# share or firewall change (x64, for Wine):  wine.sh "$out/sharetest.exe"
objs=""
for src in sharetest share; do
    clang-cl-22 --target=x86_64-pc-windows-msvc /nologo /c /O2 /W4 /WX /MT /GS /guard:cf /std:c11 \
        /D_WIN32_WINNT=0x0A00 /DNTDDI_VERSION=0x0A00000C \
        -Wno-unused-parameter -Wno-missing-field-initializers -Wno-nonportable-include-path \
        -Xclang -ivfsoverlay -Xclang "$tc/sdk-overlay.yaml" \
        /imsvc "$msvc/include" /imsvc "$sdk/ucrt" /imsvc "$sdk/um" /imsvc "$sdk/shared" \
        "/Fo$out/build/$src-test-x64.obj" "$here/$src.c"
    objs="$objs $out/build/$src-test-x64.obj"
done
lld-link-22 /nologo /machine:x64 /subsystem:console,10.0 /dynamicbase /nxcompat /guard:cf \
    /opt:ref /opt:icf /release "/out:$out/sharetest.exe" \
    "/libpath:$msvc/lib/x64" "/libpath:$tc/sdklib/c/um/x64" "/libpath:$tc/sdklib/c/ucrt/x64" \
    $objs libcmt.lib libucrt.lib libvcruntime.lib kernel32.lib user32.lib advapi32.lib ole32.lib oleaut32.lib \
    netapi32.lib crypt32.lib iphlpapi.lib bcrypt.lib
ls -l "$out"/VitaControl*.exe "$out/storetest.exe" "$out/sharetest.exe"
