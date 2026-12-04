/* UnmapViewOfFile with an address inside a view (not its base) must fail and leave the view alone; the base unmaps it.
   A stray inner unmap used to drop a whole view (WebView2's sortdefault.nls) and crash its next string compare. */
#include <windows.h>
#include <stdio.h>
int main(int argc, char **argv)
{
    FILE *o = fopen(argc > 1 ? argv[1] : "C:\\unmap_inner.txt", "w");
    HANDLE f = CreateFileA("C:\\windows\\system32\\kernel32.dll", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    HANDLE m = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
    unsigned char *v = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    int ok = 1;
    if (!v) { fprintf(o, "map failed\n"); ok = 0; }
    else {
        volatile unsigned char c = v[0x2000];
        if (UnmapViewOfFile(v + 0x1000)) { fprintf(o, "inner unmap succeeded\n"); ok = 0; }
        c = v[0x2000]; c = v[0x10];
        if (v[0] != 'M' || v[1] != 'Z') { fprintf(o, "view changed\n"); ok = 0; }
        if (!UnmapViewOfFile(v)) { fprintf(o, "base unmap failed\n"); ok = 0; }
        (void)c;
    }
    fprintf(o, ok ? "UNMAP_INNER OK\n" : "UNMAP_INNER FAIL\n");
    fclose(o);
    return !ok;
}
