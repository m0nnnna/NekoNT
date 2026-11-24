/* vkbar.exe - ReBAR in the guest (ours, Session 8s): the guest must see a DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT type (NVIDIA's ReBAR heap),
   a buffer must accept it, guest writes through vkMapMemory must reach the GPU (copy to a sysmem buffer, checked) and GPU writes must be read
   back through the map (vkCmdFillBuffer). Then 200 allocate/map/write/free cycles of 1-8 MB (ntlayer's unmaps), and write bandwidth.
   Build: x86_64-w64-mingw32-gcc -O2 -I gpu/out/inc -o tests/vkbar.exe tests/vkbar.c   usage: vkbar.exe */
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_);return 1;}}while(0)
#define F(n) PFN_##n n
static PFN_vkGetInstanceProcAddr gipa;
#define SZ (16u<<20)
int main(int argc,char **argv){
  HMODULE vk=LoadLibraryA("vulkan-1.dll"); if(!vk){printf("FAIL no vulkan-1.dll\n");return 1;}
  gipa=(PFN_vkGetInstanceProcAddr)GetProcAddress(vk,"vkGetInstanceProcAddr");
  F(vkCreateInstance)=(void*)gipa(0,"vkCreateInstance");
  VkApplicationInfo ai={VK_STRUCTURE_TYPE_APPLICATION_INFO,0,"vkbar",1,"nekont",1,VK_API_VERSION_1_3};
  VkInstanceCreateInfo ic={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,0,0,&ai};
  VkInstance inst; CK(vkCreateInstance(&ic,0,&inst));
#define L(n) F(n)=(void*)gipa(inst,#n); if(!n){printf("FAIL no %s\n",#n);return 1;}
  L(vkEnumeratePhysicalDevices) L(vkGetPhysicalDeviceProperties) L(vkCreateDevice) L(vkGetPhysicalDeviceMemoryProperties)
  L(vkAllocateMemory) L(vkMapMemory) L(vkUnmapMemory) L(vkFreeMemory) L(vkCreateBuffer) L(vkDestroyBuffer) L(vkGetBufferMemoryRequirements)
  L(vkGetDeviceBufferMemoryRequirements) L(vkBindBufferMemory) L(vkGetDeviceQueue) L(vkCreateCommandPool) L(vkAllocateCommandBuffers)
  L(vkBeginCommandBuffer) L(vkEndCommandBuffer) L(vkCmdCopyBuffer) L(vkCmdFillBuffer) L(vkQueueSubmit) L(vkQueueWaitIdle) L(vkResetCommandBuffer)
  L(vkDestroyCommandPool) L(vkDestroyDevice) L(vkDestroyInstance)
  uint32_t n=8; VkPhysicalDevice pd[8]; CK(vkEnumeratePhysicalDevices(inst,&n,pd));
  int pick=0; for(uint32_t i=0;i<n;i++){VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i],&p); if(p.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU){pick=i;break;}}
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd[pick],&mp);
  const uint32_t HVC=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, DL=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  int bt=-1, st=-1;
  for(uint32_t t=0;t<mp.memoryTypeCount;t++){ uint32_t f=mp.memoryTypes[t].propertyFlags; printf(" type %u: heap %u flags %x\n",t,mp.memoryTypes[t].heapIndex,f);
    if(bt<0 && (f&(HVC|DL))==(HVC|DL)) bt=t; if(st<0 && (f&(HVC|DL))==HVC) st=t; }
  if(bt<0){printf("SUMMARY FAIL no DEVICE_LOCAL|HOST_VISIBLE type\n");return 1;}
  printf("ReBAR type %d, sysmem type %d\n",bt,st);
  float pr=1; VkDeviceQueueCreateInfo qc={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,0,0,0,1,&pr};
  VkDeviceCreateInfo dc={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,0,0,1,&qc}; VkDevice dev; CK(vkCreateDevice(pd[pick],&dc,0,&dev));
  VkQueue q; vkGetDeviceQueue(dev,0,0,&q);
  VkBufferCreateInfo bc={VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,0,0,SZ,VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,VK_SHARING_MODE_EXCLUSIVE};
  VkDeviceBufferMemoryRequirements dq={VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS,0,&bc}; VkMemoryRequirements2 dr={VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
  vkGetDeviceBufferMemoryRequirements(dev,&dq,&dr); printf("device buffer requirements: types %#x\n",dr.memoryRequirements.memoryTypeBits);
  VkBuffer A,B; CK(vkCreateBuffer(dev,&bc,0,&A)); CK(vkCreateBuffer(dev,&bc,0,&B));
  VkMemoryRequirements ra,rb; vkGetBufferMemoryRequirements(dev,A,&ra); vkGetBufferMemoryRequirements(dev,B,&rb);
  printf("buffer requirements: types %#x size %llu\n",ra.memoryTypeBits,(unsigned long long)ra.size);
  if(!(ra.memoryTypeBits&(1u<<bt))||!(dr.memoryRequirements.memoryTypeBits&(1u<<bt))){printf("SUMMARY FAIL buffer cannot use the ReBAR type\n");return 1;}
  VkMemoryAllocateInfo ma={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,ra.size,bt}, mb={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,rb.size,st};
  VkDeviceMemory MA,MB; CK(vkAllocateMemory(dev,&ma,0,&MA)); CK(vkAllocateMemory(dev,&mb,0,&MB));
  CK(vkBindBufferMemory(dev,A,MA,0)); CK(vkBindBufferMemory(dev,B,MB,0));
  unsigned *pa,*pb; CK(vkMapMemory(dev,MA,0,VK_WHOLE_SIZE,0,(void**)&pa)); CK(vkMapMemory(dev,MB,0,VK_WHOLE_SIZE,0,(void**)&pb));
  printf("maps: rebar %p sysmem %p\n",(void*)pa,(void*)pb);
  for(unsigned i=0;i<SZ/4;i++) pa[i]=i*2654435761u;
  VkCommandPoolCreateInfo pc={VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,0,VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,0}; VkCommandPool cp; CK(vkCreateCommandPool(dev,&pc,0,&cp));
  VkCommandBufferAllocateInfo ca={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,0,cp,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1}; VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev,&ca,&cb));
  VkCommandBufferBeginInfo bi={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,0,VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  VkSubmitInfo si={VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount=1; si.pCommandBuffers=&cb;
  CK(vkBeginCommandBuffer(cb,&bi)); VkBufferCopy rg={0,0,SZ}; vkCmdCopyBuffer(cb,A,B,1,&rg); CK(vkEndCommandBuffer(cb));
  CK(vkQueueSubmit(q,1,&si,0)); CK(vkQueueWaitIdle(q));
  int bad1=0; for(unsigned i=0;i<SZ/4;i++) if(pb[i]!=i*2654435761u){bad1++;}
  printf("guest write -> GPU copy: %d bad words\n",bad1);
  CK(vkResetCommandBuffer(cb,0)); CK(vkBeginCommandBuffer(cb,&bi)); vkCmdFillBuffer(cb,A,0,SZ,0x5a5a1234u); CK(vkEndCommandBuffer(cb));
  CK(vkQueueSubmit(q,1,&si,0)); CK(vkQueueWaitIdle(q));
  int bad2=0; for(unsigned i=0;i<SZ/4;i++) if(pa[i]!=0x5a5a1234u){bad2++;}
  printf("GPU fill -> guest read: %d bad words\n",bad2);
  LARGE_INTEGER f,t0,t1; QueryPerformanceFrequency(&f);
  for(int k=0;k<2;k++){ unsigned *p=k?pb:pa; QueryPerformanceCounter(&t0); for(int r=0;r<8;r++) memset(p,r,SZ); QueryPerformanceCounter(&t1);
    printf("guest write %s: %.0f MB/s\n",k?"sysmem":"rebar",8.0*SZ/1048576/((double)(t1.QuadPart-t0.QuadPart)/f.QuadPart)); }
  int bad3=0, fails=0;
  for(int i=0;i<200;i++){ VkMemoryAllocateInfo m={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,(1ull+(i%8))<<20,bt}; VkDeviceMemory M; unsigned char *p;
    if(vkAllocateMemory(dev,&m,0,&M)){fails++;continue;} if(vkMapMemory(dev,M,0,VK_WHOLE_SIZE,0,(void**)&p)){fails++;vkFreeMemory(dev,M,0);continue;}
    memset(p,i,m.allocationSize); if(p[m.allocationSize-1]!=(unsigned char)i) bad3++; vkUnmapMemory(dev,M); vkFreeMemory(dev,M,0); }
  printf("200 alloc/map/write/free cycles: %d failed, %d bad\n",fails,bad3); fflush(stdout);
  if(argc>1){ VkMemoryAllocateInfo m={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,1u<<20,bt}; VkDeviceMemory M; void *p; vkAllocateMemory(dev,&m,0,&M); vkMapMemory(dev,M,0,VK_WHOLE_SIZE,0,&p); printf("pause\n"); fflush(stdout); Sleep(atoi(argv[1])); }
  vkDestroyCommandPool(dev,cp,0); vkDestroyBuffer(dev,A,0); vkDestroyBuffer(dev,B,0); vkFreeMemory(dev,MA,0); vkFreeMemory(dev,MB,0);
  vkDestroyDevice(dev,0); vkDestroyInstance(inst,0);
  printf("SUMMARY %s\n", bad1||bad2||bad3||fails ? "FAIL" : "PASS"); return 0;
}
