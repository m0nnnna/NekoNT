/* vkpresent.exe - GPU bridge WSI test (ours): then the window is resized, the swapchain recreated and 30 more frames presented. A window, a VK_KHR_win32_surface surface and a swapchain over nekovk; each frame clears the
   acquired image to a colour on the GPU and presents it. Checks the window's pixels with GetPixel (the GDI blit nekovk's present does).
   Build: x86_64-w64-mingw32-gcc -O2 -I gpu/out/inc -o tests/vkpresent.exe tests/vkpresent.c -lgdi32 (gpu/build.sh) */
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#define CK(x) do{VkResult r_=(x); if(r_<0){printf("FAIL %s = %d\n",#x,r_);return 1;}}while(0)
#define F(n) PFN_##n n
static PFN_vkGetInstanceProcAddr gipa;
static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
int main(void){
  WNDCLASSA wc={0}; wc.lpfnWndProc=wp; wc.hInstance=GetModuleHandleA(0); wc.lpszClassName="vkp"; wc.hCursor=LoadCursor(0,IDC_ARROW); RegisterClassA(&wc);
  RECT wr={0,0,320,240}; if(getenv("VKP_SIZE")) sscanf(getenv("VKP_SIZE"),"%ldx%ld",&wr.right,&wr.bottom);   /* VKP_SIZE=WxH client size (default 320x240) */
  AdjustWindowRect(&wr,WS_OVERLAPPEDWINDOW,FALSE);
  HWND hw=CreateWindowA("vkp","vkpresent",WS_OVERLAPPEDWINDOW,40,40,wr.right-wr.left,wr.bottom-wr.top,0,0,wc.hInstance,0);
  if(!hw){printf("FAIL CreateWindow\n");return 1;}
  ShowWindow(hw,SW_SHOW); UpdateWindow(hw);
  HMODULE vk=LoadLibraryA("vulkan-1.dll"); if(!vk){printf("FAIL no vulkan-1.dll\n");return 1;}
  gipa=(PFN_vkGetInstanceProcAddr)GetProcAddress(vk,"vkGetInstanceProcAddr");
  F(vkCreateInstance)=(void*)gipa(0,"vkCreateInstance");
  const char *iext[]={"VK_KHR_surface","VK_KHR_win32_surface"};
  VkApplicationInfo ai={VK_STRUCTURE_TYPE_APPLICATION_INFO,0,"vkpresent",1,"nekont",1,VK_API_VERSION_1_1};
  VkInstanceCreateInfo ic={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,0,0,&ai,0,0,2,iext};
  VkInstance inst; CK(vkCreateInstance(&ic,0,&inst));
#define L(n) F(n)=(void*)gipa(inst,#n); if(!n){printf("FAIL no %s\n",#n);return 1;}
  L(vkEnumeratePhysicalDevices) L(vkGetPhysicalDeviceProperties) L(vkGetPhysicalDeviceQueueFamilyProperties) L(vkCreateDevice) L(vkGetDeviceQueue)
  L(vkCreateWin32SurfaceKHR) L(vkGetPhysicalDeviceSurfaceSupportKHR) L(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) L(vkGetPhysicalDeviceSurfaceFormatsKHR)
  L(vkCreateSwapchainKHR) L(vkGetSwapchainImagesKHR) L(vkAcquireNextImageKHR) L(vkQueuePresentKHR) L(vkDestroySwapchainKHR) L(vkDestroySurfaceKHR)
  L(vkCreateCommandPool) L(vkAllocateCommandBuffers) L(vkBeginCommandBuffer) L(vkCmdPipelineBarrier) L(vkCmdClearColorImage) L(vkEndCommandBuffer)
  L(vkQueueSubmit) L(vkQueueWaitIdle) L(vkCreateSemaphore) L(vkDestroySemaphore) L(vkDestroyCommandPool) L(vkDestroyDevice) L(vkDestroyInstance)
  L(vkResetCommandBuffer)
  VkWin32SurfaceCreateInfoKHR sci={VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,0,0,wc.hInstance,hw};
  VkSurfaceKHR surf; CK(vkCreateWin32SurfaceKHR(inst,&sci,0,&surf));
  uint32_t n=0; CK(vkEnumeratePhysicalDevices(inst,&n,0));
  VkPhysicalDevice pd[8]; if(n>8)n=8; CK(vkEnumeratePhysicalDevices(inst,&n,pd));
  int pick=0; for(uint32_t i=0;i<n;i++){VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i],&p); if(p.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU){pick=i;break;}}
  VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd[pick],&pp); printf("device: %s\n",pp.deviceName);
  uint32_t qn=0; vkGetPhysicalDeviceQueueFamilyProperties(pd[pick],&qn,0);
  VkQueueFamilyProperties qf[16]; if(qn>16)qn=16; vkGetPhysicalDeviceQueueFamilyProperties(pd[pick],&qn,qf);
  int gq=-1; for(uint32_t i=0;i<qn;i++){VkBool32 ok=0; vkGetPhysicalDeviceSurfaceSupportKHR(pd[pick],i,surf,&ok); if((qf[i].queueFlags&VK_QUEUE_GRAPHICS_BIT)&&ok){gq=i;break;}}
  if(gq<0){printf("FAIL no present queue\n");return 1;}
  const char *dext[]={"VK_KHR_swapchain"}; float pr=1;
  VkDeviceQueueCreateInfo qc={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,0,0,gq,1,&pr};
  VkDeviceCreateInfo dc={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,0,0,1,&qc,0,0,1,dext};
  VkDevice dev; CK(vkCreateDevice(pd[pick],&dc,0,&dev));
  VkQueue q; vkGetDeviceQueue(dev,gq,0,&q);
  VkSurfaceCapabilitiesKHR caps; CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd[pick],surf,&caps));
  VkSwapchainKHR swc=0; VkCommandPool pool=0; VkCommandBuffer cb=0; VkSemaphore acq=0,done=0; int allok=1;
  for(int pass=0;pass<2;pass++){
  if(pass){   /* grow the window: the centre and the corner checked below lie outside the old size */
    RECT gr={0,0,(LONG)caps.currentExtent.width*3/2,(LONG)caps.currentExtent.height*3/2}; LONG ww=gr.right,wh=gr.bottom; AdjustWindowRect(&gr,WS_OVERLAPPEDWINDOW,FALSE);
    CK(vkQueueWaitIdle(q)); vkDestroySwapchainKHR(dev,swc,0); swc=0;
    SetWindowPos(hw,0,0,0,gr.right-gr.left,gr.bottom-gr.top,SWP_NOMOVE|SWP_NOZORDER);
    for(int t=0;t<20;t++){ MSG m2; while(PeekMessageA(&m2,0,0,0,PM_REMOVE)){TranslateMessage(&m2);DispatchMessageA(&m2);} Sleep(10); }
    CK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd[pick],surf,&caps));
    if((LONG)caps.currentExtent.width!=ww||(LONG)caps.currentExtent.height!=wh){printf("FAIL resize gave %ux%u\nPRESENT MISMATCH\n",caps.currentExtent.width,caps.currentExtent.height);return 1;}
  }
  uint32_t fn=0; CK(vkGetPhysicalDeviceSurfaceFormatsKHR(pd[pick],surf,&fn,0)); VkSurfaceFormatKHR fm[8]; if(fn>8)fn=8; CK(vkGetPhysicalDeviceSurfaceFormatsKHR(pd[pick],surf,&fn,fm));
  printf("surface %ux%u images %u..%u format %d\n",caps.currentExtent.width,caps.currentExtent.height,caps.minImageCount,caps.maxImageCount,fm[0].format);
  VkSwapchainCreateInfoKHR sc={VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,0,0,surf,caps.minImageCount+1,fm[0].format,fm[0].colorSpace,caps.currentExtent,1,
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT,VK_SHARING_MODE_EXCLUSIVE,0,0,caps.currentTransform,VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,VK_PRESENT_MODE_FIFO_KHR,1,0};
  CK(vkCreateSwapchainKHR(dev,&sc,0,&swc));
  uint32_t in=0; CK(vkGetSwapchainImagesKHR(dev,swc,&in,0)); VkImage im[8]; if(in>8)in=8; CK(vkGetSwapchainImagesKHR(dev,swc,&in,im));
  if(!pool){
  VkCommandPoolCreateInfo pc={VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,0,VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,gq}; CK(vkCreateCommandPool(dev,&pc,0,&pool));
  VkCommandBufferAllocateInfo ca={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,0,pool,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1}; CK(vkAllocateCommandBuffers(dev,&ca,&cb));
  VkSemaphoreCreateInfo sm={VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; CK(vkCreateSemaphore(dev,&sm,0,&acq)); CK(vkCreateSemaphore(dev,&sm,0,&done));
  }
  const int frames=pass?30:getenv("VKP_FRAMES")&&atoi(getenv("VKP_FRAMES"))>1?atoi(getenv("VKP_FRAMES")):8;   /* VKP_FRAMES=N: sustained present load (nekovk stats) */
  for(int f=0;f<frames;f++){
    MSG msg; while(PeekMessageA(&msg,0,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageA(&msg);}
    uint32_t idx; CK(vkAcquireNextImageKHR(dev,swc,UINT64_MAX,acq,0,&idx));
    /* the last frame is green 0x20C040 (B8G8R8A8: r=0x20 g=0xC0 b=0x40), earlier ones step through red */
    VkClearColorValue col={{f==frames-1?0x20/255.f:(f+1)/(float)frames,f==frames-1?0xC0/255.f:0,f==frames-1?0x40/255.f:0,1}};
    if(getenv("VKP_ALT")&&f<frames-1){ col.float32[0]=f&1?0:1; col.float32[2]=f&1?1:0; }   /* VKP_ALT=1: pure red / pure blue alternate (tearing test) */
    VkImageSubresourceRange rr={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    CK(vkResetCommandBuffer(cb,0)); VkCommandBufferBeginInfo bi={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,0,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT}; CK(vkBeginCommandBuffer(cb,&bi));
    VkImageMemoryBarrier b1={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,0,0,VK_ACCESS_TRANSFER_WRITE_BIT,VK_IMAGE_LAYOUT_UNDEFINED,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_QUEUE_FAMILY_IGNORED,VK_QUEUE_FAMILY_IGNORED,im[idx],rr};
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,0,0,0,1,&b1);
    vkCmdClearColorImage(cb,im[idx],VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&col,1,&rr);
    VkImageMemoryBarrier b2={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,0,VK_ACCESS_TRANSFER_WRITE_BIT,0,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,VK_QUEUE_FAMILY_IGNORED,VK_QUEUE_FAMILY_IGNORED,im[idx],rr};
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,0,0,0,1,&b2);
    CK(vkEndCommandBuffer(cb));
    VkPipelineStageFlags ws=VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si={VK_STRUCTURE_TYPE_SUBMIT_INFO,0,1,&acq,&ws,1,&cb,1,&done}; CK(vkQueueSubmit(q,1,&si,0));
    VkResult pres; VkPresentInfoKHR pi={VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,0,1,&done,1,&swc,&idx,&pres}; CK(vkQueuePresentKHR(q,&pi));
    CK(vkQueueWaitIdle(q));   /* the command buffer is reused next frame */
    if(getenv("VKP_FPS")){ static DWORD t0; if(!t0) t0=GetTickCount(); DWORD due=t0+(DWORD)((f+1)*1000.0/atoi(getenv("VKP_FPS"))), nw=GetTickCount(); if((int)(due-nw)>0) Sleep(due-nw); }   /* VKP_FPS=N: frame-rate cap */
    if(f<8||f==frames-1) printf("frame %d image %u present %d\n",f,idx,pres);
  }
  /* zero-copy present (ntgpu dmabuf swapchain): the win32k copy of the window trails the screen; the ICD mirrors the last image gdi_ms
     (default 250) after the last present, so poll for up to ~1 s */
  COLORREF px=0,px2=0; int ok=0;
  for(int t=0;t<50&&!ok;t++){ if(t) Sleep(20); HDC dcw=GetDC(hw); px=GetPixel(dcw,caps.currentExtent.width/2,caps.currentExtent.height/2);
    px2=GetPixel(dcw,caps.currentExtent.width-4,caps.currentExtent.height-4); ReleaseDC(hw,dcw); ok=px==RGB(0x20,0xC0,0x40)&&px2==px; }
  printf("%s %ux%u: window pixels 0x%06lX 0x%06lX -> %s\n",pass?"after resize":"first size",caps.currentExtent.width,caps.currentExtent.height,(unsigned long)px,(unsigned long)px2,ok?"ok":"WRONG");
  allok&=ok;
  }
  printf("%s\n",allok?"PRESENT OK":"PRESENT MISMATCH");
  vkDestroySemaphore(dev,acq,0); vkDestroySemaphore(dev,done,0); vkDestroyCommandPool(dev,pool,0); vkDestroySwapchainKHR(dev,swc,0);
  vkDestroyDevice(dev,0); vkDestroySurfaceKHR(inst,surf,0); vkDestroyInstance(inst,0);
  if(getenv("VKP_HOLD")) Sleep(atoi(getenv("VKP_HOLD")));
  return !allok;
}
