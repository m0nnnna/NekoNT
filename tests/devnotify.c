/* Patch 0021 lets applications register and unregister a device listener without a PnP service. */
#include <windows.h>
#include <dbt.h>
#include <stdio.h>

int main(void)
{
    HWND window = CreateWindowW(L"STATIC", L"NekoNT device notification test", 0,
                                0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
    DEV_BROADCAST_DEVICEINTERFACE_W filter = {0};
    filter.dbcc_size = sizeof(filter);
    filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    if (!window) {
        printf("FAIL CreateWindow (%lu)\n", GetLastError());
        return 1;
    }
    HDEVNOTIFY listener = RegisterDeviceNotificationW(window, &filter,
        DEVICE_NOTIFY_WINDOW_HANDLE | DEVICE_NOTIFY_ALL_INTERFACE_CLASSES);
    if (!listener || !UnregisterDeviceNotification(listener)) {
        printf("FAIL %s (%lu)\n", listener ? "unregister" : "register", GetLastError());
        return 1;
    }
    DestroyWindow(window);
    puts("PASS device notification registration and cleanup");
    return 0;
}
