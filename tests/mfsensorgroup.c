/* mfsensorgroup: the DLL exists and its factories answer "not supported" with no object (Teams' RtmCodecs.dll imports
   MFCreateSensorGroup; with the DLL missing Teams' calling engine could not start). See tests/mfsensorgroup_run.sh. */
#include <windows.h>
#include <stdio.h>
typedef HRESULT (WINAPI *create_t)(LPCWSTR, void **);
typedef HRESULT (WINAPI *vcam_t)(DWORD, BOOL *);
int main(void)
{
    HMODULE m = LoadLibraryA("mfsensorgroup.dll"); void *obj = (void *)1; BOOL sup = TRUE; int fail = 0;
    if (!m) { printf("FAIL LoadLibrary %lu\n", GetLastError()); return 1; }
    create_t cg = (create_t)GetProcAddress(m, "MFCreateSensorGroup"); vcam_t vc = (vcam_t)GetProcAddress(m, "MFIsVirtualCameraTypeSupported");
    if (!cg || !vc) { printf("FAIL exports missing\n"); return 1; }
    HRESULT hr = cg(L"\\\\?\\nothing", &obj);
    if (FAILED(hr) && !obj) printf("PASS MFCreateSensorGroup hr=0x%08lx, no object\n", hr); else { printf("FAIL MFCreateSensorGroup hr=0x%08lx obj=%p\n", hr, obj); fail = 1; }
    hr = vc(0, &sup);
    if (hr == S_OK && !sup) printf("PASS MFIsVirtualCameraTypeSupported: no\n"); else { printf("FAIL MFIsVirtualCameraTypeSupported hr=0x%08lx %d\n", hr, sup); fail = 1; }
    printf("SUMMARY %s\n", fail ? "FAIL" : "OK"); return fail;
}
