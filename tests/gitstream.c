/* A memory stream made in a single-threaded apartment, put in the Global Interface Table and read back from a multithreaded-apartment
 * thread through the cross-apartment proxy, the way WebView2's host side reads a response stream the app gave it (Teams' index.html).
 * Also the stream marshaled with CoMarshalInterThreadInterfaceInStream.
 * usage: gitstream.exe <result file> */
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <stdio.h>

static FILE *out;
static int failed;
static DWORD cookie;
static IStream *marshaled;
static char data[300000];

static void fail(const char *what, HRESULT hr) { failed++; fprintf(out, "FAIL %s (%#lx)\n", what, (unsigned long)hr); fflush(out); }

static void read_all(IStream *s, const char *how)
{
    static char buf[sizeof data]; ULONG total = 0, got; HRESULT hr;
    LARGE_INTEGER zero = { 0 }; IStream_Seek(s, zero, STREAM_SEEK_SET, NULL);
    STATSTG st; hr = IStream_Stat(s, &st, STATFLAG_NONAME);
    if (FAILED(hr)) fail(how, hr); else if (st.cbSize.QuadPart != sizeof data) { fprintf(out, "FAIL %s: Stat size %llu\n", how, (unsigned long long)st.cbSize.QuadPart); failed++; }
    do { got = 0; hr = IStream_Read(s, buf + total, 65536 < sizeof buf - total ? 65536 : sizeof buf - total, &got); total += got; } while (SUCCEEDED(hr) && got && total < sizeof buf);
    if (FAILED(hr)) fail(how, hr);
    if (total != sizeof data || memcmp(buf, data, sizeof data)) { fprintf(out, "FAIL %s: read %lu bytes\n", how, total); failed++; }
}

static DWORD WINAPI mta(void *arg)
{
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IGlobalInterfaceTable *git; IStream *s;
    HRESULT hr = CoCreateInstance(&CLSID_StdGlobalInterfaceTable, NULL, CLSCTX_INPROC_SERVER, &IID_IGlobalInterfaceTable, (void **)&git);
    if (FAILED(hr)) { fail("GIT in MTA", hr); return 0; }
    hr = IGlobalInterfaceTable_GetInterfaceFromGlobal(git, cookie, &IID_IStream, (void **)&s);
    if (FAILED(hr)) fail("GetInterfaceFromGlobal", hr); else { read_all(s, "read through GIT"); IStream_Release(s); }
    hr = CoGetInterfaceAndReleaseStream(marshaled, &IID_IStream, (void **)&s);
    if (FAILED(hr)) fail("CoGetInterfaceAndReleaseStream", hr); else { read_all(s, "read through marshaled stream"); IStream_Release(s); }
    IGlobalInterfaceTable_Release(git);
    CoUninitialize(); return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || !(out = fopen(argv[1], "w"))) return 2;
    for (int i = 0; i < (int)sizeof data; i++) data[i] = (char)(i * 7 + (i >> 9));
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IStream *s = SHCreateMemStream((const BYTE *)data, sizeof data);
    if (!s) { fail("SHCreateMemStream", 0); goto done; }
    read_all(s, "read in place");
    IGlobalInterfaceTable *git;
    HRESULT hr = CoCreateInstance(&CLSID_StdGlobalInterfaceTable, NULL, CLSCTX_INPROC_SERVER, &IID_IGlobalInterfaceTable, (void **)&git);
    if (FAILED(hr)) { fail("GIT", hr); goto done; }
    hr = IGlobalInterfaceTable_RegisterInterfaceInGlobal(git, (IUnknown *)s, &IID_IStream, &cookie);
    if (FAILED(hr)) { fail("RegisterInterfaceInGlobal", hr); goto done; }
    hr = CoMarshalInterThreadInterfaceInStream(&IID_IStream, (IUnknown *)s, &marshaled);
    if (FAILED(hr)) { fail("CoMarshalInterThreadInterfaceInStream", hr); goto done; }
    HANDLE t = CreateThread(NULL, 0, mta, NULL, 0, NULL);
    /* the STA has to pump messages for calls into it */
    while (MsgWaitForMultipleObjects(1, &t, FALSE, 20000, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) { MSG m; while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&m); }
    if (WaitForSingleObject(t, 0)) fail("MTA thread still running after 20 s", 0);
done:
    if (!failed) fprintf(out, "GITSTREAM OK\n");
    fclose(out); _exit(failed != 0);
}
