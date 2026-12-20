/* Two processes, one window station (NT_SESSION=1): the child sees, parents to, posts to and sends to the first process's window. See xwin_run.sh. */
#include <windows.h>
#include <stdio.h>
static void logmsg(const char*f,const char*s){FILE*o=fopen(f,"a");if(o){fputs(s,o);fclose(o);}}
static LRESULT CALLBACK wp(HWND h,UINT m,WPARAM w,LPARAM l){
  char b[128];
  if(m==WM_COPYDATA){COPYDATASTRUCT*c=(void*)l;snprintf(b,sizeof b,"A got copydata id=%llu len=%lu text=%.40s\n",(unsigned long long)c->dwData,c->cbData,(char*)c->lpData);logmsg("C:\\xw_a.txt",b);return 55;}
  if(m==RegisterWindowMessageA("xwin-registered")){logmsg("C:\\xw_a.txt","A got registered message\n");return 0;}
  if(m==WM_USER+7){snprintf(b,sizeof b,"A got posted WM_USER+7 wparam=%llu\n",(unsigned long long)w);logmsg("C:\\xw_a.txt",b);return 0;}
  if(m==WM_WINDOWPOSCHANGING){WINDOWPOS*p=(void*)l; if(p->cx==321){snprintf(b,sizeof b,"A got windowposchanging x=%d y=%d cx=%d cy=%d\n",p->x,p->y,p->cx,p->cy);logmsg("C:\\xw_a.txt",b);p->cx=333;}}
  if(m==WM_USER+8){snprintf(b,sizeof b,"A got sent WM_USER+8 wparam=%llu\n",(unsigned long long)w);logmsg("C:\\xw_a.txt",b);return 99;}
  return DefWindowProcA(h,m,w,l);}
int main(int argc,char**argv){
  if(argc>1&&argv[1][0]=='B'){
    FILE*f=fopen("C:\\xw.txt","r"); unsigned long long v=0; fscanf(f,"%llx",&v); fclose(f);
    HWND h=(HWND)(ULONG_PTR)v; DWORD pid=0; DWORD tid=GetWindowThreadProcessId(h,&pid);
    FILE*o=fopen("C:\\xw_b.txt","w");
    fprintf(o,"IsWindow=%d tid=%lu pid=%lu me=%lu\n",IsWindow(h),tid,pid,GetCurrentProcessId());
    HWND mine=CreateWindowA("STATIC","b",WS_CHILD,0,0,10,10,GetDesktopWindow(),NULL,NULL,NULL);
    HWND old=SetParent(mine,h); fprintf(o,"SetParent old=%p err=%lu ancestor=%p want=%p\n",old,GetLastError(),GetAncestor(mine,GA_PARENT),h);
    fprintf(o,"PostMessage=%d\n",PostMessageA(h,WM_USER+7,42,0));
    DWORD_PTR res=0; LRESULT r=SendMessageTimeoutA(h,WM_USER+8,43,0,SMTO_ABORTIFHUNG,5000,&res);
    fprintf(o,"SendMessageTimeout=%lld result=%llu\n",(long long)r,(unsigned long long)res);
    RECT rc; fprintf(o,"GetWindowRect(a)=%d\n",GetWindowRect(h,&rc));
    COPYDATASTRUCT cd={7,11,"hello-copy"}; fprintf(o,"CopyData result=%lld\n",(long long)SendMessageA(h,WM_COPYDATA,(WPARAM)mine,(LPARAM)&cd));
    char t[64]="";  GetWindowTextA(h,t,sizeof t); fprintf(o,"GetWindowText=%s\n",t);
    t[0]=0; SendMessageA(h,WM_GETTEXT,sizeof t,(LPARAM)t); fprintf(o,"WM_GETTEXT=%s\n",t);
    SendMessageA(h,WM_SETTEXT,0,(LPARAM)"renamed"); t[0]=0; SendMessageA(h,WM_GETTEXT,sizeof t,(LPARAM)t); fprintf(o,"after WM_SETTEXT=%s\n",t);
    SetWindowPos(h,NULL,5,6,321,234,SWP_NOZORDER|SWP_NOACTIVATE); GetWindowRect(h,&rc); fprintf(o,"after SetWindowPos width=%ld height=%ld\n",rc.right-rc.left,rc.bottom-rc.top);
    fprintf(o,"prop=%llu\n",(unsigned long long)(ULONG_PTR)GetPropA(h,"xwprop"));
    PostMessageA(h,RegisterWindowMessageA("xwin-registered"),0,0);
    if(OpenClipboard(mine)){EmptyClipboard(); HGLOBAL g=GlobalAlloc(GMEM_MOVEABLE,16); strcpy(GlobalLock(g),"clip-from-b"); GlobalUnlock(g); fprintf(o,"SetClipboard=%d\n",SetClipboardData(CF_TEXT,g)!=NULL); CloseClipboard();} else fprintf(o,"OpenClipboard err=%lu\n",GetLastError());
    fclose(o);
    { DWORD e = GetTickCount() + 3000; while (GetTickCount() < e) { MSG m; while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(10); } }
    return 0; }
  WNDCLASSA c={0}; c.lpfnWndProc=wp; c.lpszClassName="XW"; c.hInstance=GetModuleHandle(NULL); RegisterClassA(&c);
  HWND h=CreateWindowA("XW","a",WS_OVERLAPPEDWINDOW|WS_VISIBLE,0,0,200,200,NULL,NULL,c.hInstance,NULL);
  FILE*f=fopen("C:\\xw.txt","w"); fprintf(f,"%llx",(unsigned long long)(ULONG_PTR)h); fclose(f);
  SetPropA(h,"xwprop",(HANDLE)(ULONG_PTR)1234);
  STARTUPINFOA si={sizeof si}; PROCESS_INFORMATION pi; char cmd[]="C:\\xw.exe B";
  CreateProcessA(NULL,cmd,NULL,NULL,FALSE,0,NULL,NULL,&si,&pi);
  DWORD end=GetTickCount()+15000;
  while(GetTickCount()<end){ MSG m; while(PeekMessageA(&m,NULL,0,0,PM_REMOVE)){TranslateMessage(&m);DispatchMessageA(&m);} if(WaitForSingleObject(pi.hProcess,20)==WAIT_OBJECT_0)break; }
  while(1){ MSG m; if(!PeekMessageA(&m,NULL,0,0,PM_REMOVE))break; DispatchMessageA(&m);} 
  if(OpenClipboard(h)){HANDLE g=GetClipboardData(CF_TEXT); char b[80]; snprintf(b,sizeof b,"A clipboard=%s\n",g?(char*)GlobalLock(g):"(none)"); logmsg("C:\\xw_a.txt",b); CloseClipboard();}
  return 0; }
