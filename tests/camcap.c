/* camcap: a camera through Media Foundation, the way Teams' calling engine and WebView2 find and open one: MFEnumDeviceSources lists
   it, the source reader opens it, and frames arrive in the chosen format. Run with NT_CAMERA=pattern, nekoNT's 640x480 YUY2 test
   camera (moving color bars), so no real camera is needed. Prints PASS/FAIL lines and SUMMARY. See tests/camcap_run.sh. */
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <stdio.h>
static int fail;
#define CHECK(c, ...) do { if (c) { printf("PASS "); printf(__VA_ARGS__); printf("\n"); } else { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); fail = 1; } } while (0)
int main(void)
{
    IMFAttributes *attr; IMFActivate **devs = NULL; UINT32 n = 0; HRESULT hr;
    CoInitializeEx(NULL, COINIT_MULTITHREADED); MFStartup(MF_VERSION, 0);
    MFCreateAttributes(&attr, 1); IMFAttributes_SetGUID(attr, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    hr = MFEnumDeviceSources(attr, &devs, &n);
    CHECK(SUCCEEDED(hr) && n >= 1, "MFEnumDeviceSources lists a camera (hr %#lx, %u)", hr, n);
    if (!n) { printf("SUMMARY FAIL\n"); return 1; }
    WCHAR *name = NULL; UINT32 len; IMFActivate_GetAllocatedString(devs[0], &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
    printf("camera: %ls\n", name ? name : L"?");
    IMFMediaSource *src = NULL; hr = IMFActivate_ActivateObject(devs[0], &IID_IMFMediaSource, (void **)&src);
    CHECK(SUCCEEDED(hr), "camera source activates (hr %#lx)", hr);
    if (!src) { printf("SUMMARY FAIL\n"); return 1; }
    IMFSourceReader *rd = NULL; hr = MFCreateSourceReaderFromMediaSource(src, NULL, &rd);
    CHECK(SUCCEEDED(hr), "source reader (hr %#lx)", hr);
    if (!rd) { printf("SUMMARY FAIL\n"); return 1; }
    IMFMediaType *mt; int found = -1;
    for (DWORD i = 0; SUCCEEDED(IMFSourceReader_GetNativeMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &mt)); i++) {
        GUID sub; UINT64 fs = 0, fr = 0; IMFMediaType_GetGUID(mt, &MF_MT_SUBTYPE, &sub); IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_SIZE, &fs); IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_RATE, &fr);
        printf("type %lu: %.4s %ux%u %u/%u fps\n", i, (char *)&sub.Data1, (UINT32)(fs >> 32), (UINT32)fs, (UINT32)(fr >> 32), (UINT32)fr);
        if (found < 0 && IsEqualGUID(&sub, &MFVideoFormat_YUY2) && (UINT32)(fs >> 32) == 640) { found = (int)i; IMFSourceReader_SetCurrentMediaType(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, mt); }
        IMFMediaType_Release(mt); }
    CHECK(found >= 0, "640x480 YUY2 offered");
    int frames = 0, good = 0, moved = 0, neg = 0; DWORD sum0 = 0; LONGLONG t0 = 0, t9 = 0;
    for (int k = 0; k < 40 && frames < 10; k++) {
        DWORD idx, flags = 0; LONGLONG ts; IMFSample *s = NULL;
        hr = IMFSourceReader_ReadSample(rd, MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, &s);
        if (FAILED(hr)) { printf("ReadSample hr %#lx\n", hr); break; }
        if (!s) continue;
        IMFMediaBuffer *b; BYTE *p; DWORD max, cur;
        if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(s, &b)) && SUCCEEDED(IMFMediaBuffer_Lock(b, &p, &max, &cur))) {
            if (cur == 640 * 480 * 2) good++;
            DWORD sum = 0; for (DWORD q = 0; q < cur; q += 64) sum = sum * 31 + p[q]; if (!frames) sum0 = sum; else if (sum != sum0) moved = 1;
            IMFMediaBuffer_Unlock(b); IMFMediaBuffer_Release(b); }
        if (ts < 0) neg = 1; if (!frames) t0 = ts; t9 = ts; frames++; IMFSample_Release(s); }
    CHECK(frames == 10, "10 frames read (%d)", frames);
    CHECK(good == frames && frames, "every frame is 640x480 YUY2 (%d of %d)", good, frames);
    CHECK(moved, "the picture changes between frames");
    CHECK(!neg, "sample times are not negative (MFGetSystemTime)");
    CHECK(frames < 2 || (t9 - t0 > 2000000 && t9 - t0 < 6000000), "timestamps advance at ~30 fps (%lld ms for %d frames)", (t9 - t0) / 10000, frames);
    IMFSourceReader_Release(rd); IMFMediaSource_Shutdown(src); IMFMediaSource_Release(src);
    printf(fail ? "SUMMARY FAIL\n" : "SUMMARY OK\n"); return fail;
}
