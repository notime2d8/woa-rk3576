# VitaWiFiRetry (RG Vita Pro Wi-Fi startup recovery)

A small Windows service for the RG Vita Pro's RTL8852BE (PCIe) Wi-Fi.
When the Wi-Fi adapter failed to start at boot with the matching
registry-timeout Code 10 failure, it restarts the device once. It waits
until 180 s of uptime, acts only inside the boot window (before 300 s),
and logs to `C:\Windows\VitaWiFiAutoRetry.log`. On a normal boot it sees
the adapter started, logs "The Wi-Fi device already started." and stops.

Build (no C runtime), for example with clang-cl and lld-link:

```
clang-cl --target=aarch64-pc-windows-msvc /O2 /GS- /Zl /W4 /WX ^
   /DVITA_SERVICE_NO_CRT /D_WIN32_WINNT=0x0A00 /c RetryService.c
lld-link /machine:arm64 /subsystem:console /osversion:10.0 /entry:ServiceEntry ^
   /nodefaultlib /dynamicbase /nxcompat /opt:ref /release ^
   /out:VitaWiFiRetry.exe RetryService.obj kernel32.lib advapi32.lib cfgmgr32.lib
```

Install as administrator:

```
copy VitaWiFiRetry.exe %SystemRoot%\System32\
sc create VitaWiFiRetry binPath= "%SystemRoot%\System32\VitaWiFiRetry.exe" ^
   start= delayed-auto obj= LocalSystem DisplayName= "Vita Pro Wi-Fi startup recovery"
```
