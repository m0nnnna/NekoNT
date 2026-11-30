// pickdir: what Battle.net's "Select Folder" sees. Lists This PC through the shell namespace, then opens an IFileOpenDialog
// with FOS_PICKFOLDERS on This PC (or on argv[1], e.g. Z:\) and prints the folder picked.
// x86_64-w64-mingw32-g++ -O1 -o pickdir.exe pickdir.cpp -lole32 -luuid -lshell32 -static-libgcc -static-libstdc++
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <knownfolders.h>
#include <stdio.h>

int main(int argc, char **argv)
{
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IShellItem *pc = NULL;
    HRESULT hr = SHGetKnownFolderItem(FOLDERID_ComputerFolder, KF_FLAG_DEFAULT, NULL, IID_PPV_ARGS(&pc));
    printf("This PC item hr=%#lx\n", hr);
    if (pc) {
        IEnumShellItems *en = NULL; hr = pc->BindToHandler(NULL, BHID_EnumItems, IID_PPV_ARGS(&en));
        printf("enum hr=%#lx\n", hr);
        if (en) { IShellItem *it; ULONG got;
            while (en->Next(1, &it, &got) == S_OK) { LPWSTR dn = NULL, pn = NULL; it->GetDisplayName(SIGDN_NORMALDISPLAY, &dn); it->GetDisplayName(SIGDN_FILESYSPATH, &pn);
                printf("  '%ls'  [%ls]\n", dn ? dn : L"?", pn ? pn : L"-"); CoTaskMemFree(dn); CoTaskMemFree(pn); it->Release(); }
            en->Release(); }
    }
    fflush(stdout);
    IFileOpenDialog *dlg = NULL;
    hr = CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg));
    printf("FileOpenDialog hr=%#lx\n", hr); fflush(stdout);
    if (!dlg) return 1;
    DWORD o = 0; dlg->GetOptions(&o); dlg->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Select Folder");
    IShellItem *start = pc;
    if (argc > 1) { WCHAR w[MAX_PATH]; MultiByteToWideChar(CP_ACP, 0, argv[1], -1, w, MAX_PATH); IShellItem *si = NULL; if (SUCCEEDED(SHCreateItemFromParsingName(w, NULL, IID_PPV_ARGS(&si)))) start = si; }
    if (start) dlg->SetFolder(start);
    hr = dlg->Show(NULL);
    printf("Show hr=%#lx\n", hr);
    IShellItem *res = NULL;
    if (SUCCEEDED(hr) && SUCCEEDED(dlg->GetResult(&res))) { LPWSTR p = NULL; res->GetDisplayName(SIGDN_FILESYSPATH, &p); printf("picked '%ls'\n", p ? p : L"?"); }
    return 0;
}
