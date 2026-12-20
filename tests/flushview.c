/* A file mapped read-write and changed through the view: FlushViewOfFile succeeds and the change is on disk; WriteFile through the
   handle shows in the view. SQLite with memory-mapped I/O (Chromium, Edge, WebView2) calls FlushViewOfFile at every commit and treats
   a failure as a disk I/O error. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
int wmain(int argc, wchar_t **argv)
{
    FILE *o = _wfopen(argc > 1 ? argv[1] : L"C:\\flushview.txt", L"w");
    WCHAR path[] = L"C:\\flushview.dat";
    int bad = 0; char page[8192]; DWORD n;
    memset(page, 'a', sizeof page);
    HANDLE f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) { fprintf(o, "create failed %lu\n", GetLastError()); return 1; }
    WriteFile(f, page, sizeof page, &n, NULL);
    HANDLE m = CreateFileMappingW(f, NULL, PAGE_READWRITE, 0, 0, NULL);
    char *v = m ? MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0) : NULL;
    if (!v) { fprintf(o, "map failed %lu\n", GetLastError()); return 1; }
    memcpy(v + 100, "VIEW", 4);
    if (!FlushViewOfFile(v, 0)) { fprintf(o, "FlushViewOfFile(whole view) failed %lu\n", GetLastError()); bad = 1; }
    if (!FlushViewOfFile(v + 4096, 16)) { fprintf(o, "FlushViewOfFile(range) failed %lu\n", GetLastError()); bad = 1; }
    /* what the view wrote is in the file */
    char rb[4] = {0}; HANDLE r = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    SetFilePointer(r, 100, NULL, FILE_BEGIN); ReadFile(r, rb, 4, &n, NULL); CloseHandle(r);
    if (memcmp(rb, "VIEW", 4)) { fprintf(o, "view write not in the file: %.4s\n", rb); bad = 1; }
    /* what the handle wrote is in the view */
    SetFilePointer(f, 5000, NULL, FILE_BEGIN); WriteFile(f, "FILE", 4, &n, NULL);
    if (memcmp(v + 5000, "FILE", 4)) { fprintf(o, "file write not in the view: %.4s\n", v + 5000); bad = 1; }
    UnmapViewOfFile(v); CloseHandle(m); CloseHandle(f); DeleteFileW(path);
    fprintf(o, bad ? "FLUSHVIEW BAD\n" : "FLUSHVIEW OK\n"); fclose(o);
    return bad;
}
