/* Minimal qwave.dll stand-in: the QoS flow calls succeed and do nothing (discord_partner_sdk.dll imports these by ordinal). */
#include <windows.h>
BOOL WINAPI QOSCreateHandle(void *ver, HANDLE *h) { if (h) *h = (HANDLE)(ULONG_PTR)4; return TRUE; }
BOOL WINAPI QOSCloseHandle(HANDLE h) { return TRUE; }
BOOL WINAPI QOSAddSocketToFlow(HANDLE h, ULONG_PTR s, void *addr, int type, ULONG flags, ULONG *flow) { if (flow) *flow = 1; return TRUE; }
BOOL WINAPI QOSRemoveSocketFromFlow(HANDLE h, ULONG_PTR s, ULONG flow, ULONG flags) { return TRUE; }
BOOL WINAPI DllMain(HINSTANCE i, DWORD r, void *x) { return TRUE; }
