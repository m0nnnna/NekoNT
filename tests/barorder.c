/* barorder.exe - guest write -> queued submit ordering on ReBAR (and sysmem) memory, the way DXVK streams constants/vertices: per frame,
   write a fresh pattern into a ring slot of a mapped buffer, record a copy of that slot into a sysmem buffer, submit without waiting,
   go on with the next slot at once. After the last frame wait and check every slot. A stale or torn copy = the GPU read before the
   guest's writes landed (write-combining / async ring ordering). usage: barorder.exe [frames] [slotKB] [0=sysmem src]
   Build: x86_64-w64-mingw32-gcc -O2 -I gpu/out/inc -o tests/barorder.exe tests/barorder.c */
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_);return 1;}}while(0)
#define F(n) PFN_##n n
static PFN_vkGetInstanceProcAddr gipa;
#define NCB 64
int main(int argc,char **argv){
  int frames=argc>1?atoi(argv[1]):4000; unsigned slot=(argc>2?atoi(argv[2]):64)<<10; int usebar=argc>3?atoi(argv[3]):1;
  HMODULE vk=LoadLibraryA("vulkan-1.dll"); if(!vk){printf("FAIL no vulkan-1.dll\n");return 1;}
  gipa=(PFN_vkGetInstanceProcAddr)GetProcAddress(vk,"vkGetInstanceProcAddr");
  F(vkCreateInstance)=(void*)gipa(0,"vkCreateInstance");
  VkApplicationInfo ai={VK_STRUCTURE_TYPE_APPLICATION_INFO,0,"barorder",1,"nekont",1,VK_API_VERSION_1_3};
  VkInstanceCreateInfo ic={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,0,0,&ai};
  VkInstance inst; CK(vkCreateInstance(&ic,0,&inst));
#define L(n) F(n)=(void*)gipa(inst,#n); if(!n){printf("FAIL no %s\n",#n);return 1;}
  L(vkEnumeratePhysicalDevices) L(vkGetPhysicalDeviceProperties) L(vkCreateDevice) L(vkGetPhysicalDeviceMemoryProperties)
  L(vkAllocateMemory) L(vkMapMemory) L(vkFreeMemory) L(vkCreateBuffer) L(vkGetBufferMemoryRequirements)
  L(vkBindBufferMemory) L(vkGetDeviceQueue) L(vkCreateCommandPool) L(vkAllocateCommandBuffers) L(vkCreateFence) L(vkWaitForFences) L(vkResetFences)
  L(vkBeginCommandBuffer) L(vkEndCommandBuffer) L(vkCmdCopyBuffer) L(vkQueueSubmit) L(vkQueueWaitIdle) L(vkResetCommandBuffer) L(vkDestroyDevice)
  uint32_t n=8; VkPhysicalDevice pd[8]; CK(vkEnumeratePhysicalDevices(inst,&n,pd));
  int pick=0; for(uint32_t i=0;i<n;i++){VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i],&p); if(p.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU){pick=i;break;}}
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd[pick],&mp);
  const uint32_t HVC=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, DL=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  int bt=-1, st=-1;
  for(uint32_t t=0;t<mp.memoryTypeCount;t++){ uint32_t f=mp.memoryTypes[t].propertyFlags;
    if(bt<0 && (f&(HVC|DL))==(HVC|DL)) bt=t; if(st<0 && (f&(HVC|DL))==HVC) st=t; }
  if(usebar && bt<0){printf("SUMMARY FAIL no ReBAR type\n");return 1;}
  int srct=usebar?bt:st; printf("src type %d (%s), dst type %d, %d frames x %u KB\n",srct,usebar?"rebar":"sysmem",st,frames,slot>>10);
  float pr=1; VkDeviceQueueCreateInfo qc={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,0,0,0,1,&pr};
  VkDeviceCreateInfo dc={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,0,0,1,&qc}; VkDevice dev; CK(vkCreateDevice(pd[pick],&dc,0,&dev));
  VkQueue q; vkGetDeviceQueue(dev,0,0,&q);
  VkDeviceSize SZ=(VkDeviceSize)slot*NCB;
  VkBufferCreateInfo bc={VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,0,0,SZ,VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,VK_SHARING_MODE_EXCLUSIVE};
  VkBuffer A,B; CK(vkCreateBuffer(dev,&bc,0,&A)); VkBufferCreateInfo bc2=bc; bc2.size=(VkDeviceSize)slot*frames; CK(vkCreateBuffer(dev,&bc2,0,&B));
  VkMemoryRequirements ra,rb; vkGetBufferMemoryRequirements(dev,A,&ra); vkGetBufferMemoryRequirements(dev,B,&rb);
  VkMemoryAllocateInfo ma={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,ra.size,srct}, mb={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,rb.size,st};
  VkDeviceMemory MA,MB; CK(vkAllocateMemory(dev,&ma,0,&MA)); CK(vkAllocateMemory(dev,&mb,0,&MB));
  CK(vkBindBufferMemory(dev,A,MA,0)); CK(vkBindBufferMemory(dev,B,MB,0));
  unsigned *pa,*pb; CK(vkMapMemory(dev,MA,0,VK_WHOLE_SIZE,0,(void**)&pa)); CK(vkMapMemory(dev,MB,0,VK_WHOLE_SIZE,0,(void**)&pb));
  VkCommandPoolCreateInfo pc={VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,0,VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,0}; VkCommandPool cp; CK(vkCreateCommandPool(dev,&pc,0,&cp));
  VkCommandBufferAllocateInfo ca={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,0,cp,VK_COMMAND_BUFFER_LEVEL_PRIMARY,NCB}; VkCommandBuffer cb[NCB]; CK(vkAllocateCommandBuffers(dev,&ca,cb));
  VkFence fe[NCB]; VkFenceCreateInfo fc={VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,0,VK_FENCE_CREATE_SIGNALED_BIT}; for(int i=0;i<NCB;i++) CK(vkCreateFence(dev,&fc,0,&fe[i]));
  VkCommandBufferBeginInfo bi={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,0,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  LARGE_INTEGER f,t0,t1; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
  unsigned w=slot/4;
  for(int fr=0;fr<frames;fr++){ int s=fr%NCB;
    CK(vkWaitForFences(dev,1,&fe[s],VK_TRUE,~0ull)); CK(vkResetFences(dev,1,&fe[s]));   /* the slot's previous copy is done: DXVK's rule */
    unsigned *p=pa+(size_t)s*w; for(unsigned i=0;i<w;i++) p[i]=(unsigned)fr*0x9E3779B1u^i;
    CK(vkResetCommandBuffer(cb[s],0)); CK(vkBeginCommandBuffer(cb[s],&bi));
    VkBufferCopy rg={(VkDeviceSize)s*slot,(VkDeviceSize)fr*slot,slot}; vkCmdCopyBuffer(cb[s],A,B,1,&rg); CK(vkEndCommandBuffer(cb[s]));
    VkSubmitInfo si={VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount=1; si.pCommandBuffers=&cb[s]; CK(vkQueueSubmit(q,1,&si,fe[s]));
  }
  CK(vkQueueWaitIdle(q)); QueryPerformanceCounter(&t1);
  long bad=0; int badfr=0, first=-1;
  for(int fr=0;fr<frames;fr++){ unsigned *p=pb+(size_t)fr*w; int b=0; for(unsigned i=0;i<w;i++) if(p[i]!=((unsigned)fr*0x9E3779B1u^i)) b++;
    if(b){ bad+=b; badfr++; if(first<0) first=fr; } }
  printf("%.1f ms, %d/%d frames bad (%ld words), first bad frame %d\n",1000.0*(t1.QuadPart-t0.QuadPart)/f.QuadPart,badfr,frames,bad,first);
  if(first>=0){ unsigned *p=pb+(size_t)first*w; int i=0; while(i<(int)w && p[i]==((unsigned)first*0x9E3779B1u^i)) i++;
    unsigned v=p[i]^i; printf("first bad word %d: got frame-key %#x (expect %#x)\n",i,v,(unsigned)first*0x9E3779B1u); }
  vkDestroyDevice(dev,0);
  printf("SUMMARY %s\n", bad ? "FAIL" : "PASS"); return 0;
}
