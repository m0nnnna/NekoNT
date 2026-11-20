/* wasapi: WASAPI path a game takes (Wow.exe 3.3.5 via FMOD): CoCreateInstance(MMDeviceEnumerator) -> GetDefaultAudioEndpoint ->
   Activate(IAudioClient) -> GetMixFormat -> Initialize(shared) -> IAudioRenderClient, then ~0.5 s of a 440 Hz tone. Built 64-bit and 32-bit. */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>
#include <math.h>
static const CLSID CLSID_MMDevEnum = { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
static const IID IID_MMDevEnum = { 0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 } };
static const IID IID_AClient = { 0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 } };
static const IID IID_ARender = { 0xf294acfc, 0x3146, 0x4483, { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 } };
static int npass, nfail;
#define CHK(name, hr) do { HRESULT _h = (hr); printf("%s %s hr=0x%08lx\n", SUCCEEDED(_h) ? "PASS" : "FAIL", name, (unsigned long)_h); \
                           if (SUCCEEDED(_h)) npass++; else { nfail++; goto out; } } while (0)
int main(void) {
    IMMDeviceEnumerator *en = NULL; IMMDevice *dev = NULL; IAudioClient *ac = NULL; IAudioRenderClient *rc = NULL; WAVEFORMATEX *wf = NULL;
    UINT32 frames = 0, pad, i, done = 0; BYTE *buf; double ph = 0;
    printf("wasapi: %d-bit\n", (int)sizeof(void *) * 8);
    CHK("CoInitializeEx", CoInitializeEx(NULL, COINIT_MULTITHREADED));
    CHK("CoCreateInstance(MMDeviceEnumerator)", CoCreateInstance(&CLSID_MMDevEnum, NULL, CLSCTX_ALL, &IID_MMDevEnum, (void **)&en));
    CHK("GetDefaultAudioEndpoint(eRender,eConsole)", IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev));
    { LPWSTR id = NULL; if (SUCCEEDED(IMMDevice_GetId(dev, &id))) { printf("  device id: %ls\n", id); CoTaskMemFree(id); } }
    CHK("Activate(IAudioClient)", IMMDevice_Activate(dev, &IID_AClient, CLSCTX_ALL, NULL, (void **)&ac));
    CHK("GetMixFormat", IAudioClient_GetMixFormat(ac, &wf));
    printf("  mix: tag=0x%x ch=%u rate=%lu bits=%u\n", wf->wFormatTag, wf->nChannels, (unsigned long)wf->nSamplesPerSec, wf->wBitsPerSample);
    CHK("Initialize(shared, 100ms)", IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, wf, NULL));
    CHK("GetBufferSize", IAudioClient_GetBufferSize(ac, &frames));
    printf("  buffer frames: %u\n", frames);
    CHK("GetService(IAudioRenderClient)", IAudioClient_GetService(ac, &IID_ARender, (void **)&rc));
    CHK("Start", IAudioClient_Start(ac));
    while (done < wf->nSamplesPerSec / 2) {           /* ~0.5 s, float or 16-bit */
        UINT32 n; Sleep(10);
        if (FAILED(IAudioClient_GetCurrentPadding(ac, &pad))) { nfail++; printf("FAIL GetCurrentPadding\n"); goto out; }
        n = frames - pad; if (!n) continue;
        if (FAILED(IAudioRenderClient_GetBuffer(rc, n, &buf))) { nfail++; printf("FAIL GetBuffer\n"); goto out; }
        for (i = 0; i < n; i++, ph += 2 * 3.14159265 * 440 / wf->nSamplesPerSec) {
            float s = 0.2f * (float)sin(ph); int c;
            for (c = 0; c < wf->nChannels; c++) {
                if (wf->wBitsPerSample == 32) ((float *)buf)[i * wf->nChannels + c] = s;
                else ((short *)buf)[i * wf->nChannels + c] = (short)(s * 32767);
            }
        }
        if (FAILED(IAudioRenderClient_ReleaseBuffer(rc, n, 0))) { nfail++; printf("FAIL ReleaseBuffer\n"); goto out; }
        done += n;
    }
    printf("PASS wrote %u frames\n", done); npass++;
    CHK("Stop", IAudioClient_Stop(ac));
out:
    if (rc) IAudioRenderClient_Release(rc);
    if (ac) IAudioClient_Release(ac);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    printf("SUMMARY %d pass %d fail\n", npass, nfail);
    return nfail ? 1 : 0;
}
