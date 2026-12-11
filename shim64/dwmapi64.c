/*
 * 64-bit dwmapi.dll forwarder stub.
 *
 * The 32-bit shim in i386-windows is activated by WINEDLLOVERRIDES=version=n,
 * which is global: 64-bit processes (umu.exe -> msi.dll) then also look for
 * a *native* dwmapi.dll and fail to start without one. This stub exports
 * nothing itself -- dwmapi.def forwards every export to dwmapi_orig --
 * and its DllMain is a no-op. All real shim logic stays in the 32-bit DLL,
 * which only ever activates inside Audition.exe.
 */
#include <windows.h>

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst;
    (void)reason;
    (void)reserved;
    return TRUE;
}
