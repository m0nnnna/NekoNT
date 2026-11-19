#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <math.h>
int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0); WAVEOUTCAPSW caps; UINT n = waveOutGetNumDevs(); printf("numdevs>=1: %d\n", n >= 1);
    if (!n) return 1;
    { MMRESULT cr = waveOutGetDevCapsW(0, &caps, sizeof caps); printf("caps: %d ch=%d\n", cr == MMSYSERR_NOERROR, caps.wChannels); }
    WAVEFORMATEX f = {WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0}; HWAVEOUT h;
    MMRESULT r = waveOutOpen(&h, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL); printf("open: %u\n", r);
    if (r) return 1;
    enum { N = 4, FR = 11025 }; static short buf[N][FR * 2]; WAVEHDR hd[N];
    for (int b = 0; b < N; b++) { for (int i = 0; i < FR; i++) { short v = (short)(8000 * sin(2 * 3.14159265 * 440 * (b * FR + i) / 44100.0)); buf[b][2*i] = buf[b][2*i+1] = v; }
        memset(&hd[b], 0, sizeof hd[b]); hd[b].lpData = (LPSTR)buf[b]; hd[b].dwBufferLength = sizeof buf[b];
        printf("prep %d: %u\n", b, waveOutPrepareHeader(h, &hd[b], sizeof hd[b])); }
    DWORD t0 = GetTickCount();
    for (int b = 0; b < N; b++) printf("write %d: %u\n", b, waveOutWrite(h, &hd[b], sizeof hd[b]));
    for (int b = 0; b < N; b++) while (!(hd[b].dwFlags & WHDR_DONE)) Sleep(5);
    DWORD el = GetTickCount() - t0; printf("elapsed 900..1500ms: %d\n", el >= 900 && el <= 1500);
    MMTIME mt = {TIME_BYTES}; { UINT r = waveOutGetPosition(h, &mt, sizeof mt); printf("getpos: %u type=%u bytes=%lu ok=%d\n", r, mt.wType, (unsigned long)mt.u.cb, mt.u.cb == 176400); }
    for (int b = 0; b < N; b++) printf("unprep %d: %u\n", b, waveOutUnprepareHeader(h, &hd[b], sizeof hd[b]));
    printf("close: %u\n", waveOutClose(h));
    return 0;
}
