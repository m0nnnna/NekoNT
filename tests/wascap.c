/* wascap: WASAPI capture, the path a call app takes for its microphone (Teams, browsers via WebView2): the capture endpoints are
   listed, GetDefaultAudioEndpoint(eCapture, eConsole/eCommunications), Activate(IAudioClient) -> GetMixFormat -> Initialize(shared) ->
   IAudioCaptureClient, then ~1 s of capture. Prints the frames and the peak level; run with NT_AUDIO_IN=tone (a 440 Hz test tone in place
   of the host microphone) the peak must be well above silence. Built 64-bit and 32-bit. See tests/wascap_run.sh. */
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>
#include <math.h>
static const CLSID CLSID_MMDevEnum = { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
static const IID IID_MMDevEnum = { 0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 } };
static const IID IID_AClient = { 0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 } };
static const IID IID_ACapture = { 0xc8adbd64, 0xe71e, 0x48a0, { 0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17 } };
static int npass, nfail;
#define CHK(name, hr) do { HRESULT _h = (hr); printf("%s %s hr=0x%08lx\n", SUCCEEDED(_h) ? "PASS" : "FAIL", name, (unsigned long)_h); \
                           if (SUCCEEDED(_h)) npass++; else { nfail++; goto out; } } while (0)
int main(void) {
    IMMDeviceEnumerator *en = NULL; IMMDeviceCollection *col = NULL; IMMDevice *dev = NULL, *dev2 = NULL; IAudioClient *ac = NULL; IAudioCaptureClient *cc = NULL;
    WAVEFORMATEX *wf = NULL; UINT32 n = 0, got = 0; double peak = 0; DWORD t0;
    printf("wascap: %d-bit\n", (int)sizeof(void *) * 8);
    CHK("CoInitializeEx", CoInitializeEx(NULL, COINIT_MULTITHREADED));
    CHK("CoCreateInstance(MMDeviceEnumerator)", CoCreateInstance(&CLSID_MMDevEnum, NULL, CLSCTX_ALL, &IID_MMDevEnum, (void **)&en));
    CHK("EnumAudioEndpoints(eCapture)", IMMDeviceEnumerator_EnumAudioEndpoints(en, eCapture, DEVICE_STATE_ACTIVE, &col));
    IMMDeviceCollection_GetCount(col, &n); printf("  capture endpoints: %u\n", n);
    if (n) { printf("PASS a capture endpoint is listed\n"); npass++; } else { printf("FAIL no capture endpoint\n"); nfail++; goto out; }
    CHK("GetDefaultAudioEndpoint(eCapture,eCommunications)", IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eCapture, eCommunications, &dev2));
    CHK("GetDefaultAudioEndpoint(eCapture,eConsole)", IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eCapture, eConsole, &dev));
    { LPWSTR id = NULL; if (SUCCEEDED(IMMDevice_GetId(dev, &id))) { printf("  device id: %ls\n", id); CoTaskMemFree(id); } }
    CHK("Activate(IAudioClient)", IMMDevice_Activate(dev, &IID_AClient, CLSCTX_ALL, NULL, (void **)&ac));
    CHK("GetMixFormat", IAudioClient_GetMixFormat(ac, &wf));
    printf("  mix: tag=0x%x ch=%u rate=%lu bits=%u\n", wf->wFormatTag, wf->nChannels, (unsigned long)wf->nSamplesPerSec, wf->wBitsPerSample);
    CHK("Initialize(shared, 100ms)", IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, wf, NULL));
    CHK("GetService(IAudioCaptureClient)", IAudioClient_GetService(ac, &IID_ACapture, (void **)&cc));
    CHK("Start", IAudioClient_Start(ac));
    for (t0 = GetTickCount(); GetTickCount() - t0 < 1500 && got < wf->nSamplesPerSec; ) {
        UINT32 pk = 0, fr, i; BYTE *d; DWORD fl;
        Sleep(10);
        if (FAILED(IAudioCaptureClient_GetNextPacketSize(cc, &pk))) { nfail++; printf("FAIL GetNextPacketSize\n"); goto out; }
        while (pk) {
            if (FAILED(IAudioCaptureClient_GetBuffer(cc, &d, &fr, &fl, NULL, NULL))) { nfail++; printf("FAIL GetBuffer\n"); goto out; }
            if (!(fl & AUDCLNT_BUFFERFLAGS_SILENT)) for (i = 0; i < fr * wf->nChannels; i++) {
                double v = wf->wBitsPerSample == 32 ? fabs(((float *)d)[i]) : fabs(((short *)d)[i] / 32768.0); if (v > peak) peak = v; }
            got += fr; IAudioCaptureClient_ReleaseBuffer(cc, fr);
            if (FAILED(IAudioCaptureClient_GetNextPacketSize(cc, &pk))) break;
        }
    }
    printf("  captured %u frames in %lu ms, peak %.3f\n", got, (unsigned long)(GetTickCount() - t0), peak);
    if (got >= wf->nSamplesPerSec / 2) { printf("PASS captured frames\n"); npass++; } else { printf("FAIL captured only %u frames\n", got); nfail++; }
    if (peak > 0.05) { printf("PASS signal\n"); npass++; } else { printf("FAIL no signal (peak %.3f)\n", peak); nfail++; }
    CHK("Stop", IAudioClient_Stop(ac));
out:
    if (cc) IAudioCaptureClient_Release(cc);
    if (ac) IAudioClient_Release(ac);
    if (dev) IMMDevice_Release(dev);
    if (dev2) IMMDevice_Release(dev2);
    if (col) IMMDeviceCollection_Release(col);
    if (en) IMMDeviceEnumerator_Release(en);
    printf("SUMMARY %d pass %d fail\n", npass, nfail);
    return nfail ? 1 : 0;
}
