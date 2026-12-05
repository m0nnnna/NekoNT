/* Hooks and DDE across two processes of one session (NT_SESSION=1). Built twice: with -DHOOKDLL as xhook.dll, plain as the exe. See xhook_run.sh. */
#include <windows.h>
#include <ddeml.h>
#include <stdio.h>
static void logmsg(const char*f,const char*s){FILE*o=fopen(f,"a");if(o){fputs(s,o);fclose(o);}}
#ifdef HOOKDLL
static LONG once;
__declspec(dllexport) LRESULT CALLBACK getmsg(int code,WPARAM w,LPARAM l){
  MSG*m=(MSG*)l;
  if(code>=0&&m->message==WM_USER+9&&!InterlockedExchange(&once,1)){char b[80];snprintf(b,sizeof b,"hook ran in pid=%lu\n",GetCurrentProcessId());logmsg("C:\\xh_hook.txt",b);}
  return CallNextHookEx(NULL,code,w,l);}
#else
static void pump(DWORD ms){DWORD e=GetTickCount()+ms;while(GetTickCount()<e){MSG m;while(PeekMessageA(&m,NULL,0,0,PM_REMOVE))DispatchMessageA(&m);Sleep(10);}}
static int events,keys;
static void CALLBACK ev(HWINEVENTHOOK h,DWORD e,HWND w,LONG obj,LONG child,DWORD tid,DWORD t){if(obj==OBJID_WINDOW)events++;}
static LRESULT CALLBACK llk(int code,WPARAM w,LPARAM l){if(code>=0&&((KBDLLHOOKSTRUCT*)l)->vkCode==VK_F13)keys++;return CallNextHookEx(NULL,code,w,l);}
static HDDEDATA CALLBACK dde(UINT type,UINT fmt,HCONV c,HSZ a,HSZ b,HDDEDATA d,ULONG_PTR x,ULONG_PTR y);
static DWORD inst;
static HDDEDATA CALLBACK dde(UINT type,UINT fmt,HCONV c,HSZ a,HSZ b,HDDEDATA d,ULONG_PTR x,ULONG_PTR y){
  if(type==XTYP_CONNECT)return (HDDEDATA)TRUE;
  if(type==XTYP_REQUEST)return DdeCreateDataHandle(inst,(LPBYTE)"dde-reply",10,0,b,CF_TEXT,0);
  if(type==XTYP_EXECUTE){char s[64]="";DdeGetData(d,(LPBYTE)s,sizeof s-1,0);char m[96];snprintf(m,sizeof m,"A got execute %s\n",s);logmsg("C:\\xh_a.txt",m);return (HDDEDATA)DDE_FACK;}
  return NULL;}
int main(int argc,char**argv){
  if(argc>1){
    FILE*o=fopen("C:\\xh_b.txt","w"); fprintf(o,"B pid=%lu\n",GetCurrentProcessId());
    HWND w=CreateWindowA("STATIC","b",WS_OVERLAPPEDWINDOW|WS_VISIBLE,0,0,50,50,NULL,NULL,NULL,NULL);
    PostMessageA(w,WM_USER+9,0,0); pump(500);
    keybd_event(VK_F13,0,0,0); keybd_event(VK_F13,0,KEYEVENTF_KEYUP,0); pump(500);
    DdeInitializeA(&inst,dde,APPCMD_CLIENTONLY,0);
    HSZ svc=DdeCreateStringHandleA(inst,"xhsvc",CP_WINANSI),top=DdeCreateStringHandleA(inst,"topic",CP_WINANSI),item=DdeCreateStringHandleA(inst,"item",CP_WINANSI);
    HCONV c=DdeConnect(inst,svc,top,NULL); fprintf(o,"DdeConnect=%d err=%x\n",c!=NULL,DdeGetLastError(inst));
    if(c){ HDDEDATA d=DdeClientTransaction(NULL,0,c,item,CF_TEXT,XTYP_REQUEST,3000,NULL); char s[64]=""; if(d)DdeGetData(d,(LPBYTE)s,sizeof s-1,0); fprintf(o,"DdeRequest=%s\n",s);
      fprintf(o,"DdeExecute=%d\n",DdeClientTransaction((LPBYTE)"[run]",6,c,0,0,XTYP_EXECUTE,3000,NULL)!=NULL); DdeDisconnect(c); }
    DestroyWindow(w); fclose(o); return 0; }
  HMODULE dll=LoadLibraryA("C:\\xhook.dll"); HOOKPROC p=(HOOKPROC)GetProcAddress(dll,"getmsg");
  HHOOK g=SetWindowsHookExA(WH_GETMESSAGE,p,dll,0), k=SetWindowsHookExA(WH_KEYBOARD_LL,llk,GetModuleHandle(NULL),0);
  HWINEVENTHOOK e=SetWinEventHook(EVENT_OBJECT_CREATE,EVENT_OBJECT_CREATE,NULL,ev,0,0,WINEVENT_OUTOFCONTEXT|WINEVENT_SKIPOWNPROCESS);
  DdeInitializeA(&inst,dde,APPCLASS_STANDARD,0); DdeNameService(inst,DdeCreateStringHandleA(inst,"xhsvc",CP_WINANSI),0,DNS_REGISTER);
  STARTUPINFOA si={sizeof si}; PROCESS_INFORMATION pi; char cmd[]="C:\\xhook.exe B";
  CreateProcessA(NULL,cmd,NULL,NULL,FALSE,0,NULL,NULL,&si,&pi);
  DWORD end=GetTickCount()+25000;
  while(GetTickCount()<end){ pump(20); if(WaitForSingleObject(pi.hProcess,0)==WAIT_OBJECT_0)break; }
  pump(300);
  char b[160]; snprintf(b,sizeof b,"set getmsg=%d ll=%d winevent=%d\nevents=%d\nkeys=%d\n",g!=NULL,k!=NULL,e!=NULL,events,keys); logmsg("C:\\xh_a.txt",b);
  UnhookWindowsHookEx(g); UnhookWindowsHookEx(k); UnhookWinEvent(e);
  return 0; }
#endif
