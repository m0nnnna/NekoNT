/* audprobe: does Windows' device enumeration find the audio device, and what do waveOut / mmdevapi say? */
#include <windows.h>
#include <setupapi.h>
#include <initguid.h>
#include <mmsystem.h>
#include <stdio.h>
DEFINE_GUID(KSCAT_WDMAUD, 0x3e227e76, 0x690d, 0x11d2, 0x81, 0x61, 0x00, 0x00, 0xf8, 0x77, 0x5b, 0xf1);
int main(void) {
    HDEVINFO d = SetupDiGetClassDevsW(&KSCAT_WDMAUD, NULL, NULL, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    printf("SetupDiGetClassDevs: %p err=%lu\n", d, GetLastError());
    if (d != INVALID_HANDLE_VALUE) {
        SP_DEVICE_INTERFACE_DATA i = { sizeof i };
        BOOL ok = SetupDiEnumDeviceInterfaces(d, NULL, &KSCAT_WDMAUD, 0, &i);
        printf("EnumDeviceInterfaces: %d err=%lu\n", ok, GetLastError());
        if (ok) { char buf[1024]; SP_DEVICE_INTERFACE_DETAIL_DATA_W *dt = (void *)buf; dt->cbSize = sizeof *dt; SP_DEVINFO_DATA dd = { sizeof dd };
            ok = SetupDiGetDeviceInterfaceDetailW(d, &i, dt, sizeof buf, NULL, &dd); printf("Detail: %d err=%lu path=%ls\n", ok, GetLastError(), ok ? dt->DevicePath : L"");
            if (ok) { HANDLE h = CreateFileW(dt->DevicePath, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL); printf("CreateFile: %p err=%lu\n", h, GetLastError()); } }
    }
    printf("waveOutGetNumDevs=%u\n", waveOutGetNumDevs());
    return 0;
}
