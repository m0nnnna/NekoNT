#include <windows.h>
static HANDLE o; static void P(const char *f, ...) { char b[400]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; WriteFile(o, b, n, &w, NULL); }
int main(void) { o = CreateFileA("C:\\reg1_out.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); HKEY k; LONG r = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", 0, GENERIC_READ | KEY_QUERY_VALUE, &k); P("open=%ld\r\n", r);
  if (!r) { DWORD nv = 0, maxn = 0, maxd = 0; r = RegQueryInfoKeyW(k, NULL, NULL, NULL, NULL, NULL, NULL, &nv, &maxn, &maxd, NULL, NULL); P("queryinfo=%ld values=%lu maxname=%lu maxdata=%lu\r\n", r, nv, maxn, maxd);
    for (DWORD i = 0; i < 3; i++) { WCHAR nm[300]; WCHAR val[300]; DWORD nl = 300, vl = sizeof val, ty; r = RegEnumValueW(k, i, nm, &nl, NULL, &ty, (BYTE *)val, &vl); char a[300], b[300]; WideCharToMultiByte(CP_ACP, 0, nm, -1, a, 300, 0, 0); WideCharToMultiByte(CP_ACP, 0, val, -1, b, 300, 0, 0); P("enum %lu = %ld name='%s' type=%lu data='%s' (%lu)\r\n", i, r, a, ty, b, vl); } }
  return 0; }
