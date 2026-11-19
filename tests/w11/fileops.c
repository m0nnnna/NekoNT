/* Windows 11 comparison test: file system API behaviour real programs rely on (found by Notepad++: "file doesn't exist anymore" after a save).
   Same harness as w11_api.c: CHECK <id> <PASS|FAIL> expect=.. actual=..; run the SAME exe on Windows 11 and ntlayer and compare per check. Uses a scratch directory under the temp path. */
#include <windows.h>
static int nfail, ntotal; static HANDLE outf = INVALID_HANDLE_VALUE;
static void P(const char *f, ...) { char b[500]; va_list a; va_start(a, f); int n = wvsprintfA(b, f, a); va_end(a); DWORD w; HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    if (e && e != INVALID_HANDLE_VALUE) WriteFile(e, b, n, &w, NULL); if (outf != INVALID_HANDLE_VALUE) { WriteFile(outf, b, n, &w, NULL); FlushFileBuffers(outf); } }
static void check(const char *id, long long expect, long long actual) { ntotal++; int ok = expect == actual; nfail += !ok; P("CHECK %s %s expect=%I64d actual=%I64d\n", id, ok ? "PASS" : "FAIL", expect, actual); }
static void check_true(const char *id, int cond, long long actual) { check(id, 1, cond ? 1 : 0); if (!cond) P("  note %s actual=%I64d\n", id, actual); }
static char dir[MAX_PATH], f1[MAX_PATH], f2[MAX_PATH], sub[MAX_PATH];
static void path(char *out, const char *name) { lstrcpyA(out, dir); lstrcatA(out, "\\"); lstrcatA(out, name); }
static BOOL put(const char *p, const char *data) { HANDLE h = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (h == INVALID_HANDLE_VALUE) return FALSE; DWORD w; BOOL ok = WriteFile(h, data, lstrlenA(data), &w, NULL); CloseHandle(h); return ok; }
int WINAPI WinMain(HINSTANCE hi, HINSTANCE hp, LPSTR cmd, int show)
{
    { char rp[MAX_PATH] = "fileops_results.txt"; if (cmd && *cmd) { int i = 0; while (*cmd == ' ' || *cmd == '"') cmd++; while (*cmd && *cmd != '"' && i < MAX_PATH - 1) rp[i++] = *cmd++; rp[i] = 0; }
      outf = CreateFileA(rp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL); if (outf == INVALID_HANDLE_VALUE) outf = CreateFileA(rp, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL); P("# fileops start\n"); }
    char tmp[MAX_PATH]; GetTempPathA(MAX_PATH, tmp); lstrcpyA(dir, tmp); lstrcatA(dir, "ntl_fileops"); RemoveDirectoryA(dir);
    SetLastError(0); BOOL r = CreateDirectoryA(dir, NULL); DWORD le = GetLastError(); check("file.CreateDirectory", 1, r); if (!r) P("  note CreateDirectory err=%lu dir=%s\n", le, dir);
    SetLastError(0); r = CreateDirectoryA(dir, NULL); le = GetLastError(); check("file.CreateDirectory.exists.result", 0, r); check("file.CreateDirectory.exists.error", 183, le);
    DWORD at = GetFileAttributesA(dir); check_true("file.GetFileAttributes.dir", at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY), at);
    path(f1, "a.txt"); path(f2, "b.txt"); path(sub, "sub");
    check("file.write.a", 1, put(f1, "hello"));
    at = GetFileAttributesA(f1); check_true("file.GetFileAttributes.file", at != INVALID_FILE_ATTRIBUTES && !(at & FILE_ATTRIBUTE_DIRECTORY), at);
    SetLastError(0); at = GetFileAttributesA("C:\\ntl_no_such_file.xyz"); le = GetLastError(); check("file.GetFileAttributes.missing.result", (long long)INVALID_FILE_ATTRIBUTES, (long long)at); check("file.GetFileAttributes.missing.error", 2, le);
    SetLastError(0); at = GetFileAttributesA("C:\\ntl_no_such_dir\\x.txt"); le = GetLastError(); check("file.GetFileAttributes.missingdir.error", 3, le);
    WIN32_FILE_ATTRIBUTE_DATA fad; ZeroMemory(&fad, sizeof fad); r = GetFileAttributesExA(f1, GetFileExInfoStandard, &fad); check("file.GetFileAttributesEx", 1, r); check("file.GetFileAttributesEx.size", 5, fad.nFileSizeLow); check_true("file.GetFileAttributesEx.mtime_set", fad.ftLastWriteTime.dwHighDateTime != 0, fad.ftLastWriteTime.dwHighDateTime);
    WIN32_FIND_DATAA fd; HANDLE fh = FindFirstFileA(f1, &fd); check_true("file.FindFirstFile.exact", fh != INVALID_HANDLE_VALUE, 0); if (fh != INVALID_HANDLE_VALUE) { check("file.FindFirstFile.name", 0, lstrcmpA(fd.cFileName, "a.txt")); check("file.FindFirstFile.size", 5, fd.nFileSizeLow); FindClose(fh); }
    check("file.FileExists.GetFileAttributes", 1, GetFileAttributesA(f1) != INVALID_FILE_ATTRIBUTES);
    /* read back + position */
    HANDLE h = CreateFileA(f1, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL); check_true("file.open.read", h != INVALID_HANDLE_VALUE, 0);
    LARGE_INTEGER sz; r = GetFileSizeEx(h, &sz); check("file.GetFileSizeEx", 5, sz.QuadPart); LARGE_INTEGER mv, np; mv.QuadPart = 0; r = SetFilePointerEx(h, mv, &np, FILE_END); check("file.SetFilePointerEx.end", 5, np.QuadPart);
    mv.QuadPart = 1; SetFilePointerEx(h, mv, &np, FILE_BEGIN); char buf[16] = ""; DWORD got = 0; ReadFile(h, buf, 4, &got, NULL); check("file.read.after_seek.bytes", 4, got); check("file.read.after_seek.data", 0, lstrcmpA(buf, "ello")); mv.QuadPart = 0; SetFilePointerEx(h, mv, &np, FILE_CURRENT); check("file.position.after_read", 5, np.QuadPart);
    SetLastError(0); got = 99; r = ReadFile(h, buf, 4, &got, NULL); check("file.read.at_eof.result", 1, r); check("file.read.at_eof.bytes", 0, got); CloseHandle(h);
    check("file.GetFileType.disk", FILE_TYPE_DISK, ({ HANDLE t = CreateFileA(f1, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL); DWORD ty = GetFileType(t); CloseHandle(t); ty; }));
    /* create-always truncates; OPEN_ALWAYS keeps; CREATE_NEW fails on existing */
    check("file.rewrite.shorter", 1, put(f1, "hi")); at = 0; r = GetFileAttributesExA(f1, GetFileExInfoStandard, &fad); check("file.CREATE_ALWAYS.truncates", 2, fad.nFileSizeLow);
    SetLastError(0); h = CreateFileA(f1, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL); le = GetLastError(); check("file.CREATE_NEW.exists.result", 1, h == INVALID_HANDLE_VALUE); check("file.CREATE_NEW.exists.error", 80, le); if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    SetLastError(0); h = CreateFileA(f1, GENERIC_READ, 0, NULL, OPEN_ALWAYS, 0, NULL); le = GetLastError(); check_true("file.OPEN_ALWAYS.existing", h != INVALID_HANDLE_VALUE, 0); check("file.OPEN_ALWAYS.existing.lasterror", 183, le); if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    SetLastError(0); h = CreateFileA("C:\\ntl_no_such_file.xyz", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL); le = GetLastError(); check("file.OPEN_EXISTING.missing.result", 1, h == INVALID_HANDLE_VALUE); check("file.OPEN_EXISTING.missing.error", 2, le);
    /* copy, move, delete */
    r = CopyFileA(f1, f2, FALSE); check("file.CopyFile", 1, r); r = GetFileAttributesExA(f2, GetFileExInfoStandard, &fad); check("file.CopyFile.size", 2, fad.nFileSizeLow);
    SetLastError(0); r = CopyFileA(f1, f2, TRUE); le = GetLastError(); check("file.CopyFile.failIfExists.result", 0, r); check("file.CopyFile.failIfExists.error", 80, le);
    char f3[MAX_PATH]; path(f3, "c.txt"); r = MoveFileA(f2, f3); check("file.MoveFile", 1, r); check("file.MoveFile.old_gone", 1, GetFileAttributesA(f2) == INVALID_FILE_ATTRIBUTES); check("file.MoveFile.new_there", 1, GetFileAttributesA(f3) != INVALID_FILE_ATTRIBUTES);
    r = MoveFileExA(f1, f3, MOVEFILE_REPLACE_EXISTING); check("file.MoveFileEx.replace", 1, r);
    r = DeleteFileA(f3); check("file.DeleteFile", 1, r); SetLastError(0); r = DeleteFileA(f3); le = GetLastError(); check("file.DeleteFile.missing.result", 0, r); check("file.DeleteFile.missing.error", 2, le);
    /* directories and enumeration */
    check("file.CreateDirectory.sub", 1, CreateDirectoryA(sub, NULL)); char f4[MAX_PATH]; path(f4, "sub\\d.txt"); check("file.write.in_sub", 1, put(f4, "x")); check("file.write.top", 1, put(f1, "top"));
    char pat[MAX_PATH]; path(pat, "*"); int nfiles = 0, ndirs = 0, ndot = 0; fh = FindFirstFileA(pat, &fd); if (fh != INVALID_HANDLE_VALUE) { do { if (!lstrcmpA(fd.cFileName, ".") || !lstrcmpA(fd.cFileName, "..")) ndot++; else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ndirs++; else nfiles++; } while (FindNextFileA(fh, &fd)); FindClose(fh); }
    check("file.FindFirstFile.wildcard.dot_entries", 2, ndot); check("file.FindFirstFile.wildcard.files", 1, nfiles); check("file.FindFirstFile.wildcard.dirs", 1, ndirs);
    SetLastError(0); r = RemoveDirectoryA(sub); le = GetLastError(); check("file.RemoveDirectory.nonempty.result", 0, r); check("file.RemoveDirectory.nonempty.error", 145, le);
    DeleteFileA(f4); r = RemoveDirectoryA(sub); check("file.RemoveDirectory.empty", 1, r);
    /* write through a handle then rename / delete-on-close */
    h = CreateFileA(f1, GENERIC_WRITE | DELETE, 0, NULL, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, NULL); if (h != INVALID_HANDLE_VALUE) CloseHandle(h); check("file.DELETE_ON_CLOSE", 1, GetFileAttributesA(f1) == INVALID_FILE_ATTRIBUTES);
    /* SetEndOfFile / SetFilePointer growth */
    check("file.write.grow", 1, put(f1, "0123456789")); h = CreateFileA(f1, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL); mv.QuadPart = 4; SetFilePointerEx(h, mv, NULL, FILE_BEGIN); r = SetEndOfFile(h); check("file.SetEndOfFile", 1, r); CloseHandle(h); GetFileAttributesExA(f1, GetFileExInfoStandard, &fad); check("file.SetEndOfFile.size", 4, fad.nFileSizeLow);
    /* GetFullPathName / GetCurrentDirectory / SetCurrentDirectory / GetLongPathName */
    char fp[MAX_PATH], *fpart; DWORD n = GetFullPathNameA("a.txt", MAX_PATH, fp, &fpart); check_true("file.GetFullPathName.relative", n > 7 && fp[1] == ':' && fp[2] == '\\' && fpart && !lstrcmpA(fpart, "a.txt"), n);
    check("file.SetCurrentDirectory", 1, SetCurrentDirectoryA(dir)); GetCurrentDirectoryA(MAX_PATH, fp); check("file.GetCurrentDirectory.after_set", 0, lstrcmpiA(fp, dir)); check("file.relative_path_open", 1, GetFileAttributesA("a.txt") != INVALID_FILE_ATTRIBUTES);
    /* cleanup */
    SetCurrentDirectoryA(tmp); DeleteFileA(f1); RemoveDirectoryA(dir); check("file.cleanup", 1, GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES);
    P("SUMMARY total=%d fail=%d\n", ntotal, nfail); if (outf != INVALID_HANDLE_VALUE) CloseHandle(outf); return nfail != 0;
}
