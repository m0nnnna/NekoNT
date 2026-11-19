#include <windows.h>
static HANDLE o; static void P(const char *f, ...) { char b[300]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; WriteFile(o, b, n, &w, NULL); }
int main(void) { o = CreateFileA("C:\\cd1_out.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
  const char *t[] = { "C:\\windows", "C:\\Users\\Default\\AppData\\Local\\Temp", "C:\\Users\\Default\\AppData\\Local\\Temp\\" };
  for (int i = 0; i < 3; i++) { SetLastError(0); BOOL r = SetCurrentDirectoryA(t[i]); DWORD le = GetLastError(); char cwd[300]; GetCurrentDirectoryA(300, cwd); P("%s -> %d err=%lu cwd=%s\r\n", t[i], r, le, cwd); }
  CreateDirectoryA("C:\\Users\\Default\\AppData\\Local\\Temp\\ntl_cd", NULL); SetLastError(0); BOOL r = SetCurrentDirectoryA("C:\\Users\\Default\\AppData\\Local\\Temp\\ntl_cd"); P("fresh dir -> %d err=%lu\r\n", r, GetLastError());
  return 0; }
