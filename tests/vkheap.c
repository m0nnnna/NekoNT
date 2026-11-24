/* vkheap.exe - GPU bridge shared-heap test (ours): prints the memory heaps / budget the guest sees, then <rounds> times allocates <MB> of
   HOST_VISIBLE memory in 64 MB chunks (the size DXVK's d3d11 asked for when Wow's exit crashed on "shared heap full"), writes and checks every
   chunk zeroed on allocation, and frees it all. With the old 512 MB heap and memset zeroing, 1536 MB failed; now it must pass and the host
   RSS of ntgpu must not keep the freed pages.
   Build: x86_64-w64-mingw32-gcc -O2 -I gpu/out/inc -o tests/vkheap.exe tests/vkheap.c   usage: vkheap.exe [MB [rounds]] (default 1536 3) */
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_);return 1;}}while(0)
#define F(n) PFN_##n n
static PFN_vkGetInstanceProcAddr gipa;
int main(int argc, char **argv){
  int mb = argc > 1 ? atoi(argv[1]) : 1536, rounds = argc > 2 ? atoi(argv[2]) : 3, nch = mb / 64;
  HMODULE vk=LoadLibraryA("vulkan-1.dll"); if(!vk){printf("FAIL no vulkan-1.dll\n");return 1;}
  gipa=(PFN_vkGetInstanceProcAddr)GetProcAddress(vk,"vkGetInstanceProcAddr");
  F(vkCreateInstance)=(void*)gipa(0,"vkCreateInstance");
  VkApplicationInfo ai={VK_STRUCTURE_TYPE_APPLICATION_INFO,0,"vkheap",1,"nekont",1,VK_API_VERSION_1_1};
  VkInstanceCreateInfo ic={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,0,0,&ai};
  VkInstance inst; CK(vkCreateInstance(&ic,0,&inst));
#define L(n) F(n)=(void*)gipa(inst,#n); if(!n){printf("FAIL no %s\n",#n);return 1;}
  L(vkEnumeratePhysicalDevices) L(vkGetPhysicalDeviceProperties) L(vkGetPhysicalDeviceQueueFamilyProperties) L(vkCreateDevice)
  L(vkGetPhysicalDeviceMemoryProperties) L(vkGetPhysicalDeviceMemoryProperties2) L(vkAllocateMemory) L(vkMapMemory) L(vkUnmapMemory) L(vkFreeMemory)
  L(vkDestroyDevice) L(vkDestroyInstance)
  uint32_t n=8; VkPhysicalDevice pd[8]; CK(vkEnumeratePhysicalDevices(inst,&n,pd));
  int pick=0; for(uint32_t i=0;i<n;i++){VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i],&p); if(p.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU){pick=i;break;}}
  VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd[pick],&pp); printf("device %s\n", pp.deviceName);
  VkPhysicalDeviceMemoryBudgetPropertiesEXT bu={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
  VkPhysicalDeviceMemoryProperties2 m2={VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,&bu}; vkGetPhysicalDeviceMemoryProperties2(pd[pick],&m2);
  VkPhysicalDeviceMemoryProperties *mp=&m2.memoryProperties; int ty=-1;
  for(uint32_t h=0;h<mp->memoryHeapCount;h++) printf(" heap %u: %llu MB flags %x budget %llu MB\n",h,(unsigned long long)(mp->memoryHeaps[h].size>>20),mp->memoryHeaps[h].flags,(unsigned long long)(bu.heapBudget[h]>>20));
  for(uint32_t t=0;t<mp->memoryTypeCount;t++){ printf(" type %u: heap %u flags %x\n",t,mp->memoryTypes[t].heapIndex,mp->memoryTypes[t].propertyFlags);
    if(ty<0 && (mp->memoryTypes[t].propertyFlags&(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))==(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ty=t; }
  VkPhysicalDeviceMemoryProperties m1; vkGetPhysicalDeviceMemoryProperties(pd[pick],&m1);
  printf(" (v1 query: heap %u %llu MB)\n", m1.memoryTypes[ty].heapIndex, (unsigned long long)(m1.memoryHeaps[m1.memoryTypes[ty].heapIndex].size>>20));
  if(ty<0){printf("FAIL no host-visible type\n");return 1;}
  uint32_t qn=16; VkQueueFamilyProperties qf[16]; vkGetPhysicalDeviceQueueFamilyProperties(pd[pick],&qn,qf);
  float pr=1; VkDeviceQueueCreateInfo qc={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,0,0,0,1,&pr};
  VkDeviceCreateInfo dc={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,0,0,1,&qc}; VkDevice dev; CK(vkCreateDevice(pd[pick],&dc,0,&dev));
  VkDeviceMemory *mem=calloc(nch,sizeof *mem); int bad=0;
  for(int r=0;r<rounds;r++){
    DWORD t0=GetTickCount(); int got=0;
    for(int i=0;i<nch;i++){
      VkMemoryAllocateInfo ma={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,64ull<<20,ty};
      VkResult e=vkAllocateMemory(dev,&ma,0,&mem[i]); if(e){printf("round %d: alloc %d of %d failed %d\n",r,i,nch,e); break;}
      got++; unsigned char *p; CK(vkMapMemory(dev,mem[i],0,VK_WHOLE_SIZE,0,(void**)&p));
      for(size_t o=0;o<(64u<<20);o+=4096) if(p[o]){bad++;break;}   /* zeroed on allocation, even though the previous round wrote it */
      memset(p,0xa5,64u<<20); vkUnmapMemory(dev,mem[i]);
    }
    for(int i=0;i<got;i++) vkFreeMemory(dev,mem[i],0);
    printf("round %d: %d x 64 MB allocated+written+freed in %lu ms, nonzero-on-alloc chunks %d\n",r,got,GetTickCount()-t0,bad);
    if(got<nch){printf("SUMMARY FAIL\n");return 1;}
  }
  printf("idle 4 s (read ntgpu's RSS now)\n"); fflush(stdout); Sleep(4000);
  vkDestroyDevice(dev,0); vkDestroyInstance(inst,0);
  printf("SUMMARY %s\n", bad ? "FAIL" : "PASS"); return 0;
}
