/* dxgkrnl.inc - a minimal "dxgkrnl" for win32k's WDDM bridge (\Device\DxgKrnl).
   win32k (drivers/wddm/wddm_bridge.c) attaches to \Device\DxgKrnl, exchanges a callback table with IOCTL_DXGKRNL_EXCHANGE_INTERFACE (version 8) and then sends
   every D3DKMT request through the table's IRP-free RxgkIntPfnDispatchKmtIoctl. LiberNT's real dxgkrnl.sys (115k lines, PnP, VidPN, scheduler, miniports) is not
   hosted; this file answers the adapter-level requests that DXGI / D3D11 / wined3d / D2D make with one virtual software adapter:
     enumerate / open (LUID, GDI display name, HDC) / close, QueryAdapterInfo (adapter type, driver description, segment sizes, ...), CreateDevice / DestroyDevice,
     SetVidPnSourceOwner, CheckVidPnExclusiveOwnership, WaitForVerticalBlankEvent, QueryVideoMemoryInfo.
   Everything else is STATUS_NOT_SUPPORTED. The adapter renders through user-mode OpenGL (Mesa llvmpipe) via wined3d; it has no D3D11 user-mode driver. */
#define DXG_LUID_LOW 0x4e544c59   /* "NTLY" */
static u8 ntk_dxg_dev[0x200], ntk_dxg_file[0x100];
static u32 dxg_next_handle = 0x40000001;
static struct { int open; } dxg_handles[256];            /* adapter handles: index = handle & 0xff while open */
static int dxg_trace(void) { static int t = -1; if (t < 0) t = getenv("NT_DXGLOG") != NULL; return t; }
#define DXGST_NOT_SUPPORTED ((NTSTATUS)0xC00000BB)
#define DXGST_INVALID_PARAM ((NTSTATUS)0xC000000D)
static u32 dxg_alloc_handle(void) { u32 h = dxg_next_handle++; return h; }
static void dxg_wcpy(u16 *dst, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) dst[i] = (u8)s[i]; dst[i] = 0; }
static NTSTATUS dxg_query_adapter_info(u8 *q, u32 *outinfo)
{
    u32 type = *(u32 *)(q + 4); u8 *buf = *(u8 **)(q + 8); u32 sz = *(u32 *)(q + 16);
    if (dxg_trace()) fprintf(stderr, "[dxg] QueryAdapterInfo type=%u size=%u\n", type, sz);
    switch (type) {
    case 15: /* KMTQAITYPE_ADAPTERTYPE: D3DKMT_ADAPTERTYPE bitfield; RenderSupported | DisplaySupported | SoftwareDevice */
        if (sz < 4) return DXGST_INVALID_PARAM; *(u32 *)buf = 1 | 2 | 4; return 0;
    case 65: /* KMTQAITYPE_DRIVER_DESCRIPTION: WCHAR DriverDescription[4096] */
        if (sz < 64 * 2) return DXGST_INVALID_PARAM; memset(buf, 0, sz < 8192 ? sz : 8192); dxg_wcpy((u16 *)buf, "ntlayer software adapter (LLVMpipe)", sz / 2 < 4096 ? sz / 2 : 4096); return 0;
    case 3: /* KMTQAITYPE_GETSEGMENTSIZE: dedicated video 0, dedicated system 0, shared = half of RAM */
        if (sz < 24) return DXGST_INVALID_PARAM; { u64 ram = (u64)sysconf(_SC_PHYS_PAGES) * 4096; ((u64 *)buf)[0] = 0; ((u64 *)buf)[1] = 0; ((u64 *)buf)[2] = ram / 2; } return 0;
    case 13: /* KMTQAITYPE_DRIVERVERSION: D3DKMT_DRIVERVERSION = KMT_DRIVERVERSION_WDDM_1_3 (4000) hmm: use WDDM 1.2 = 3000 */
        if (sz < 4) return DXGST_INVALID_PARAM; *(u32 *)buf = 3000; return 0;
    case 1:  /* KMTQAITYPE_UMDRIVERNAME: no user-mode D3D driver DLL -> wined3d (OpenGL) is used */
    case 2:  /* KMTQAITYPE_UMOPENGLINFO */
        return (NTSTATUS)0xC0000034;
    case 8: case 54: return (NTSTATUS)0xC0000034;   /* ADAPTERREGISTRYINFO */
    default: return DXGST_NOT_SUPPORTED;
    }
}
/* D3DKMT IOCTL dispatcher (ioctl codes: CTL_CODE(0x23, fn, METHOD_BUFFERED, FILE_ANY_ACCESS) = 0x230000 | fn << 2) */
static int dxg_kmt_ioctl(u32 code, u8 *in, u32 insz, u8 *out, u32 outsz, NTSTATUS *st, u64 *info)
{
    u32 fn = (code >> 2) & 0xfff; *info = 0; *st = 0;
    if ((code >> 16) != 0x23) return 0;
    if (in && out && in != out && insz <= outsz) memcpy(out, in, insz);   /* METHOD_BUFFERED: output starts as the input image */
    u8 *b = out ? out : in;
    switch (fn) {
    case 0x101: { /* ENUMADAPTERS2: {u32 NumAdapters; ADAPTERINFO *pAdapters} */
        u32 cap = *(u32 *)b; u8 *ad = *(u8 **)(b + 8);
        if (ad) { if (cap < 1) { *st = (NTSTATUS)0xC0000023; *(u32 *)b = 1; *info = 16; return 1; } memset(ad, 0, 20); *(u32 *)ad = dxg_alloc_handle(); *(u32 *)(ad + 4) = DXG_LUID_LOW; *(u32 *)(ad + 12) = 1; }
        *(u32 *)b = 1; *info = 16; return 1; }
    case 0x102: /* OPENADAPTERFROMLUID: {LUID; u32 hAdapter} */
        if (*(u32 *)b != DXG_LUID_LOW || *(i32 *)(b + 4) != 0) { *st = (NTSTATUS)0xC0000034; return 1; }
        *(u32 *)(b + 8) = dxg_alloc_handle(); *info = 12; return 1;
    case 0x103: *info = 0; return 1;      /* CLOSEADAPTER */
    case 0x104: { /* QUERYADAPTERINFO */ u32 r; *st = dxg_query_adapter_info(b, &r); *info = 24; return 1; }
    case 0x110: /* OPENADAPTERFROMHDC: {HDC; u32 hAdapter; LUID; u32 VidPnSourceId} */
        *(u32 *)(b + 8) = dxg_alloc_handle(); *(u32 *)(b + 12) = DXG_LUID_LOW; *(u32 *)(b + 16) = 0; *(u32 *)(b + 20) = 0; *info = 24; return 1;
    case 0x111: /* OPENADAPTERFROMGDIDISPLAYNAME: {WCHAR[32]; u32 hAdapter; LUID; u32 VidPnSourceId} */
        *(u32 *)(b + 64) = dxg_alloc_handle(); *(u32 *)(b + 68) = DXG_LUID_LOW; *(u32 *)(b + 72) = 0; *(u32 *)(b + 76) = 0; *info = 80; return 1;
    case 0x112: /* OPENADAPTERFROMDEVICENAME: {WCHAR *pDeviceName; u32 hAdapter; LUID AdapterLuid} */
        *(u32 *)(b + 8) = dxg_alloc_handle(); *(u32 *)(b + 12) = DXG_LUID_LOW; *(u32 *)(b + 16) = 0; *info = 24; return 1;
    case 0x120: /* CREATEDEVICE: out hDevice @12, the D3D10 compatibility buffers stay NULL */
        *(u32 *)(b + 12) = dxg_alloc_handle(); *info = 64; return 1;
    case 0x121: *info = 0; return 1;      /* DESTROYDEVICE */
    case 0x161: *info = 0; return 1;      /* SETVIDPNSOURCEOWNER */
    default:
        if (dxg_trace()) fprintf(stderr, "[dxg] KMT ioctl %#x (fn %#x, in %u out %u) not supported\n", code, fn, insz, outsz);
        *st = DXGST_NOT_SUPPORTED; return 1;
    }
}
static u64 MS dxg_dispatch_kmt(u32 code, void *in, u32 insz, void *out, u32 outsz, NTSTATUS *st, u64 *info) { return dxg_kmt_ioctl(code, in, insz, out, outsz, st, info); }
static u64 MS dxg_unsupported(void) { return DXGST_NOT_SUPPORTED; }
/* IOCTL_DXGKRNL_EXCHANGE_INTERFACE (0x23 / 0x200) and IOCTL_DXGKRNL_REGISTER_WIN32K_CDD_INTERFACE (0x23 / 0x201) */
static NTSTATUS dxg_device_ioctl(u32 code, u8 *in, u32 insz, u8 *out, u32 outsz, u64 *info)
{
    u32 fn = (code >> 2) & 0xfff;
    if (fn == 0x200) {
        u32 ver = *(u32 *)in, size = *(u32 *)(in + 4);
        if (dxg_trace()) fprintf(stderr, "[dxg] EXCHANGE_INTERFACE version=%u size=%u\n", ver, size);
        if (ver != 8 || outsz < size) return DXGST_NOT_SUPPORTED;    /* win32k retries with its older prefixes; only the current table is provided */
        u64 *t = (u64 *)out; for (u32 i = 0; i < size / 8; i++) t[i] = (u64)dxg_unsupported;
        /* slot order from REACTOS_WIN32K_DXGKRNL_INTERFACE: DispatchKmtIoctl is the last (version 8) slot */
        t[size / 8 - 1] = (u64)dxg_dispatch_kmt; *info = size; return 0; }
    if (fn == 0x201) { *info = 0; return 0; }
    return dxg_kmt_ioctl(code, in, insz, out, outsz, &(NTSTATUS){0}, info) ? 0 : DXGST_NOT_SUPPORTED;
}
