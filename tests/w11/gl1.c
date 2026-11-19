/* Windows 11 comparison test: OpenGL through WGL. CHECK <id> <PASS|FAIL> expect=.. actual=..; strings are printed as INFO (they differ by implementation). */
#include <windows.h>
#include <GL/gl.h>
static int nfail, ntotal; static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[500]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
static void check_true(const char *id, int cond, long long actual) { check(id, 1, cond ? 1 : 0); if (!cond) P("  note %s actual=%I64d\n", id, actual); }
static HMODULE hgl;
static void (WINAPI *p_glViewport)(GLint,GLint,GLsizei,GLsizei);
#define glViewport p_glViewport
static void (WINAPI *p_glClearColor)(GLfloat,GLfloat,GLfloat,GLfloat);
#define glClearColor p_glClearColor
static void (WINAPI *p_glClear)(GLbitfield);
#define glClear p_glClear
static GLenum (WINAPI *p_glGetError)(void);
#define glGetError p_glGetError
static void (WINAPI *p_glReadPixels)(GLint,GLint,GLsizei,GLsizei,GLenum,GLenum,GLvoid*);
#define glReadPixels p_glReadPixels
static void (WINAPI *p_glMatrixMode)(GLenum);
#define glMatrixMode p_glMatrixMode
static void (WINAPI *p_glLoadIdentity)(void);
#define glLoadIdentity p_glLoadIdentity
static void (WINAPI *p_glColor3f)(GLfloat,GLfloat,GLfloat);
#define glColor3f p_glColor3f
static void (WINAPI *p_glBegin)(GLenum);
#define glBegin p_glBegin
static void (WINAPI *p_glVertex2f)(GLfloat,GLfloat);
#define glVertex2f p_glVertex2f
static void (WINAPI *p_glEnd)(void);
#define glEnd p_glEnd
static const GLubyte* (WINAPI *p_glGetString)(GLenum);
#define glGetString p_glGetString
static HGLRC (WINAPI *p_wglCreateContext)(HDC); static BOOL (WINAPI *p_wglMakeCurrent)(HDC, HGLRC); static BOOL (WINAPI *p_wglDeleteContext)(HGLRC);
#define wglCreateContext p_wglCreateContext
#define wglMakeCurrent p_wglMakeCurrent
#define wglDeleteContext p_wglDeleteContext
static LRESULT CALLBACK WP(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    { char rp[MAX_PATH] = "gl1_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) rp[i++] = *cmd++; rp[i] = 0; }
      outf = CreateFileA(rp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (outf == INVALID_HANDLE_VALUE) outf = CreateFileA(rp, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL); P("# gl1 start\n"); }
    hgl = LoadLibraryA("opengl32.dll"); check_true("gl.load", hgl != NULL, 0); if (!hgl) return 1;
    p_glViewport = (void *)GetProcAddress(hgl, "glViewport");
    p_glClearColor = (void *)GetProcAddress(hgl, "glClearColor");
    p_glClear = (void *)GetProcAddress(hgl, "glClear");
    p_glGetError = (void *)GetProcAddress(hgl, "glGetError");
    p_glReadPixels = (void *)GetProcAddress(hgl, "glReadPixels");
    p_glMatrixMode = (void *)GetProcAddress(hgl, "glMatrixMode");
    p_glLoadIdentity = (void *)GetProcAddress(hgl, "glLoadIdentity");
    p_glColor3f = (void *)GetProcAddress(hgl, "glColor3f");
    p_glBegin = (void *)GetProcAddress(hgl, "glBegin");
    p_glVertex2f = (void *)GetProcAddress(hgl, "glVertex2f");
    p_glEnd = (void *)GetProcAddress(hgl, "glEnd");
    p_glGetString = (void *)GetProcAddress(hgl, "glGetString");
    p_wglCreateContext = (void *)GetProcAddress(hgl, "wglCreateContext"); p_wglMakeCurrent = (void *)GetProcAddress(hgl, "wglMakeCurrent"); p_wglDeleteContext = (void *)GetProcAddress(hgl, "wglDeleteContext");
    WNDCLASSA wc = { 0 }; wc.lpfnWndProc = WP; wc.hInstance = hi; wc.lpszClassName = "glcls"; RegisterClassA(&wc);
    HWND w = CreateWindowExA(0, "glcls", "gl", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 200, 200, NULL, NULL, hi, NULL); check_true("gl.window", w != NULL, 0);
    HDC dc = GetDC(w); PIXELFORMATDESCRIPTOR pfd = { sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 24, 8, 0, PFD_MAIN_PLANE, 0, 0, 0, 0 };
    int pf = ChoosePixelFormat(dc, &pfd); check_true("gl.ChoosePixelFormat", pf > 0, pf); check("gl.SetPixelFormat", 1, SetPixelFormat(dc, pf, &pfd));
    HGLRC rc = wglCreateContext(dc); check_true("gl.wglCreateContext", rc != NULL, GetLastError()); if (!rc) { P("SUMMARY total=%d fail=%d\n", ntotal, nfail); return 1; }
    check("gl.wglMakeCurrent", 1, wglMakeCurrent(dc, rc));
    const char *s; s = (const char *)glGetString(GL_VENDOR); P("INFO vendor=%s\n", s ? s : "(null)"); check_true("gl.GetString.vendor", s && *s, 0);
    s = (const char *)glGetString(GL_RENDERER); P("INFO renderer=%s\n", s ? s : "(null)"); s = (const char *)glGetString(GL_VERSION); P("INFO version=%s\n", s ? s : "(null)"); check_true("gl.GetString.version", s && s[0] >= '1', 0);
    glViewport(0, 0, 200, 200); glClearColor(1.0f, 0.0f, 0.0f, 1.0f); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT); check("gl.GetError.after_clear", 0, glGetError());
    unsigned char px[4] = { 0 }; glReadPixels(100, 100, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px); check("gl.clear.red", 0xFF0000FF, (long long)(px[0] | (px[1] << 8) | (px[2] << 16) | ((unsigned)px[3] << 24)) & 0xFFFFFFFFLL);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glMatrixMode(GL_MODELVIEW); glLoadIdentity(); glColor3f(0.0f, 1.0f, 0.0f);
    glBegin(GL_TRIANGLES); glVertex2f(-1, -1); glVertex2f(3, -1); glVertex2f(-1, 3); glEnd(); glReadPixels(100, 100, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px); check("gl.triangle.green", 0xFF00FF00, (long long)(px[0] | (px[1] << 8) | (px[2] << 16) | ((unsigned)px[3] << 24)) & 0xFFFFFFFFLL);
    check("gl.SwapBuffers", 1, SwapBuffers(dc)); check("gl.wglMakeCurrent.null", 1, wglMakeCurrent(NULL, NULL)); check("gl.wglDeleteContext", 1, wglDeleteContext(rc));
    P("SUMMARY total=%d fail=%d\n", ntotal, nfail); if (outf != INVALID_HANDLE_VALUE) CloseHandle(outf); return nfail != 0;
}
