/* tbs.dll (TPM Base Services) for a machine without a TPM: every call reports
 * that honestly.
 * x86_64-w64-mingw32-gcc -O2 -s -shared -nostdlib -e DllMain -o tbs.dll tbs.c tbs.def */
#include <windows.h>

#define TBS_E_INVALID_CONTEXT ((UINT32)0x80284004)
#define TBS_E_TPM_NOT_FOUND   ((UINT32)0x8028400F)

UINT32 WINAPI Tbsi_Context_Create(const void *params, void **context)
{
    if (context) *context = 0;
    return TBS_E_TPM_NOT_FOUND;
}

UINT32 WINAPI Tbsip_Context_Close(void *context)
{
    return TBS_E_INVALID_CONTEXT;
}

UINT32 WINAPI Tbsi_GetDeviceInfo(UINT32 size, void *info)
{
    return TBS_E_TPM_NOT_FOUND;
}

/* No context can exist, so any context passed here is invalid. */
UINT32 WINAPI Tbsip_Submit_Command(void *context, UINT32 locality, UINT32 priority,
        const BYTE *command, UINT32 command_size, BYTE *result, UINT32 *result_size)
{
    if (result_size) *result_size = 0;
    return TBS_E_INVALID_CONTEXT;
}

UINT32 WINAPI Tbsi_Get_TCG_Log_Ex(UINT32 type, BYTE *output, UINT32 *output_size)
{
    if (output_size) *output_size = 0;
    return TBS_E_TPM_NOT_FOUND;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    return TRUE;
}
