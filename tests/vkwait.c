/* vkwait.exe - GPU bridge test (ours): vkWaitForFences / vkWaitSemaphores results, and that a blocked wait on one thread does not stall
   another thread's Vulkan calls (gpu/vkb_wire.h VKB_WAIT_OFF). A thread waits (2 s timeout) for timeline value 2 while the main thread
   records, submits, waits idle and then signals 2 from the host side: with the wait off the replay loop that takes milliseconds, through
   the replay loop it would take the full 2 s (the signal queues behind the wait) and the wait would time out.
   Build: x86_64-w64-mingw32-gcc -O2 -I gpu/out/inc -o tests/vkwait.exe tests/vkwait.c */
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_);return 1;}}while(0)
#define F(n) static PFN_##n n
static PFN_vkGetInstanceProcAddr gipa; static int fails;
static void check(const char *what, int got, int want) { printf("CHECK %s %s expect=%d actual=%d\n", what, got == want ? "PASS" : "FAIL", want, got); if (got != want) fails++; }
F(vkWaitSemaphores); F(vkSignalSemaphore);
static VkDevice dev; static VkSemaphore tl; static volatile LONG th_res = 99; static volatile DWORD th_ms;
static DWORD WINAPI waiter(void *a)
{
    (void)a; uint64_t v = 2; VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, 0, 0, 1, &tl, &v };
    DWORD t = GetTickCount(); th_res = vkWaitSemaphores(dev, &wi, 2000000000ull); th_ms = GetTickCount() - t; return 0;
}
int main(void){
  HMODULE vk=LoadLibraryA("vulkan-1.dll"); if(!vk){printf("FAIL no vulkan-1.dll\n");return 1;}
  gipa=(PFN_vkGetInstanceProcAddr)GetProcAddress(vk,"vkGetInstanceProcAddr");
  PFN_vkCreateInstance vkCreateInstance=(void*)gipa(0,"vkCreateInstance");
  VkApplicationInfo ai={VK_STRUCTURE_TYPE_APPLICATION_INFO,0,"vkwait",1,"nekont",1,VK_API_VERSION_1_2};
  VkInstanceCreateInfo ic={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,0,0,&ai};
  VkInstance inst; CK(vkCreateInstance(&ic,0,&inst));
#define L(n) n=(void*)gipa(inst,#n); if(!n){printf("FAIL no %s\n",#n);return 1;}
  F(vkEnumeratePhysicalDevices); F(vkGetPhysicalDeviceProperties); F(vkGetPhysicalDeviceQueueFamilyProperties); F(vkCreateDevice); F(vkGetDeviceQueue);
  F(vkCreateCommandPool); F(vkAllocateCommandBuffers); F(vkBeginCommandBuffer); F(vkEndCommandBuffer); F(vkQueueSubmit); F(vkQueueWaitIdle);
  F(vkCreateFence); F(vkWaitForFences); F(vkResetFences); F(vkCreateSemaphore); F(vkGetSemaphoreCounterValue); F(vkDestroyDevice); F(vkDestroyInstance);
  L(vkEnumeratePhysicalDevices) L(vkGetPhysicalDeviceProperties) L(vkGetPhysicalDeviceQueueFamilyProperties) L(vkCreateDevice) L(vkGetDeviceQueue)
  L(vkCreateCommandPool) L(vkAllocateCommandBuffers) L(vkBeginCommandBuffer) L(vkEndCommandBuffer) L(vkQueueSubmit) L(vkQueueWaitIdle)
  L(vkCreateFence) L(vkWaitForFences) L(vkResetFences) L(vkCreateSemaphore) L(vkGetSemaphoreCounterValue) L(vkWaitSemaphores) L(vkSignalSemaphore)
  L(vkDestroyDevice) L(vkDestroyInstance)
  uint32_t n=8; VkPhysicalDevice pd[8]; CK(vkEnumeratePhysicalDevices(inst,&n,pd));
  int pick=0; for(uint32_t i=0;i<n;i++){VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i],&p); if(p.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU){pick=i;break;}}
  uint32_t qn=16; VkQueueFamilyProperties qf[16]; vkGetPhysicalDeviceQueueFamilyProperties(pd[pick],&qn,qf);
  int gq=0; for(uint32_t i=0;i<qn;i++) if(qf[i].queueFlags&VK_QUEUE_GRAPHICS_BIT){gq=i;break;}
  float pr=1; VkDeviceQueueCreateInfo qc={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,0,0,gq,1,&pr};
  VkPhysicalDeviceVulkan12Features f12={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES}; f12.timelineSemaphore=VK_TRUE;
  VkDeviceCreateInfo dc={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,&f12,0,1,&qc};
  CK(vkCreateDevice(pd[pick],&dc,0,&dev));
  VkQueue q; vkGetDeviceQueue(dev,gq,0,&q);
  VkCommandPoolCreateInfo pc={VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,0,0,gq}; VkCommandPool pool; CK(vkCreateCommandPool(dev,&pc,0,&pool));
  VkCommandBufferAllocateInfo ca={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,0,pool,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1}; VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev,&ca,&cb));
  /* fences */
  VkFenceCreateInfo fs={VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,0,VK_FENCE_CREATE_SIGNALED_BIT}, fu={VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fe[2]; CK(vkCreateFence(dev,&fs,0,&fe[0])); CK(vkCreateFence(dev,&fu,0,&fe[1]));
  check("fences_all_timeout", vkWaitForFences(dev,2,fe,VK_TRUE,20000000ull), VK_TIMEOUT);
  check("fences_any", vkWaitForFences(dev,2,fe,VK_FALSE,20000000ull), VK_SUCCESS);
  CK(vkResetFences(dev,1,&fe[0]));   /* queued: must reach the host before the wait */
  check("fence_reset_timeout", vkWaitForFences(dev,1,&fe[0],VK_TRUE,20000000ull), VK_TIMEOUT);
  VkCommandBufferBeginInfo bi={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CK(vkBeginCommandBuffer(cb,&bi)); CK(vkEndCommandBuffer(cb));
  VkSubmitInfo si={VK_STRUCTURE_TYPE_SUBMIT_INFO,0,0,0,0,1,&cb}; CK(vkQueueSubmit(q,1,&si,fe[1]));
  check("fence_submit", vkWaitForFences(dev,1,fe+1,VK_TRUE,1000000000ull), VK_SUCCESS);
  CK(vkResetFences(dev,1,&fe[0])); CK(vkQueueSubmit(q,1,&si,fe[0]));   /* fe[0] had no submit yet: re-submit cb with it */
  check("fences_all_submitted", vkWaitForFences(dev,2,fe,VK_TRUE,1000000000ull), VK_SUCCESS);
  /* timeline semaphore */
  VkSemaphoreTypeCreateInfo tc={VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,0,VK_SEMAPHORE_TYPE_TIMELINE,0};
  VkSemaphoreCreateInfo sc={VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,&tc}; CK(vkCreateSemaphore(dev,&sc,0,&tl));
  uint64_t v1=1; VkSemaphoreWaitInfo wi={VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,0,0,1,&tl,&v1};
  check("sem_timeout", vkWaitSemaphores(dev,&wi,20000000ull), VK_TIMEOUT);
  VkSemaphoreSignalInfo s1={VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,0,tl,1}; CK(vkSignalSemaphore(dev,&s1));
  check("sem_signaled", vkWaitSemaphores(dev,&wi,20000000ull), VK_SUCCESS);
  /* concurrency: a thread blocks on value 2; the main thread's calls must not queue behind it */
  HANDLE th=CreateThread(0,0,waiter,0,0,0); Sleep(100);
  DWORD t=GetTickCount();
  CK(vkBeginCommandBuffer(cb,&bi)); CK(vkEndCommandBuffer(cb)); CK(vkQueueSubmit(q,1,&si,0)); CK(vkQueueWaitIdle(q));
  uint64_t cv=0; CK(vkGetSemaphoreCounterValue(dev,tl,&cv));
  VkSemaphoreSignalInfo s2={VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,0,tl,2}; CK(vkSignalSemaphore(dev,&s2));
  DWORD main_ms=GetTickCount()-t;
  WaitForSingleObject(th,5000);
  printf("main thread calls during the wait: %lu ms; waiter %ld after %lu ms (counter was %llu)\n", main_ms, (long)th_res, th_ms, (unsigned long long)cv);
  check("concurrent_main_fast", main_ms < 500, 1);
  check("concurrent_waiter", (int)th_res, VK_SUCCESS);
  vkDestroyDevice(dev,0); vkDestroyInstance(inst,0);
  printf("SUMMARY %s\n", fails ? "FAIL" : "PASS");
  return fails != 0;
}
