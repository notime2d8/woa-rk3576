# vitapwrhold (VitaPowerKeyHold service)

User-mode service installed by `rk806pwrkey.inf`. It keeps
`IOCTL_PK_WAIT_HOLD` (`../pwrkeyhold.h`) pending on the power key's device
interface and shuts Windows down (`InitiateShutdownW`) when the driver
reports a confirmed 2 s hold. See `../README.md`.

There is no MSBuild project yet. The RG Vita Pro build used the ARM64
MSVC compiler and lld-link, with no C runtime:

```
cl /c /O1 /Oi /GS- /Zl /W4 /DVITA_SERVICE_NO_CRT /DUNICODE /D_UNICODE ^
   /D_WIN32_WINNT=0x0A00 /DNTDDI_VERSION=0x0a00000c /std:c11 vitapwrhold.c
clang --target=aarch64-pc-windows-msvc -O2 -c -ffreestanding -fno-builtin ^
   -fno-stack-protector shim.c -o shim.obj
lld-link /machine:arm64 /subsystem:console,6.00 /entry:ServiceEntry ^
   /nodefaultlib /dynamicbase /nxcompat /opt:ref /opt:icf /release ^
   /out:vitapwrhold.exe vitapwrhold.obj shim.obj kernel32.lib advapi32.lib cfgmgr32.lib
```

Copy `vitapwrhold.exe` next to `rk806pwrkey.sys` and `rk806pwrkey.inf`
before running Inf2Cat.
