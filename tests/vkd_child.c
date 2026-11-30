/* vkd_child.exe - which build runs which program (ours; tests/vkd_select.sh). Fills and reads back a buffer (vkfill's steps), appends
   "<own file name> <pid> <GPU OK|MISMATCH>" to the result file, then - its Vulkan device still alive - starts the next program of the chain,
   with the rest of the chain, and waits for it.
   usage: vkd_child.exe <result-file> [next-program.exe ...]     Build: gpu/build-nekovk.sh (64- and 32-bit) */
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <string.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_);return 1;}}while(0)
#define F(n) PFN_##n n
static PFN_vkGetInstanceProcAddr gipa;
static int gpu_fill(VkDevice *keep){
  HMODULE vk=LoadLibraryA("vulkan-1.dll"); if(!vk){printf("FAIL no vulkan-1.dll\n");return 1;}
  gipa=(PFN_vkGetInstanceProcAddr)GetProcAddress(vk,"vkGetInstanceProcAddr");
  F(vkCreateInstance)=(void*)gipa(0,"vkCreateInstance");
  VkApplicationInfo ai={VK_STRUCTURE_TYPE_APPLICATION_INFO,0,"vkfill",1,"nekont",1,VK_API_VERSION_1_1};
  VkInstanceCreateInfo ic={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,0,0,&ai};
  VkInstance inst; CK(vkCreateInstance(&ic,0,&inst));
#define L(n) F(n)=(void*)gipa(inst,#n); if(!n){printf("FAIL no %s\n",#n);return 1;}
  L(vkEnumeratePhysicalDevices) L(vkGetPhysicalDeviceProperties) L(vkGetPhysicalDeviceQueueFamilyProperties) L(vkCreateDevice) L(vkGetDeviceQueue)
  L(vkCreateBuffer) L(vkGetBufferMemoryRequirements) L(vkGetPhysicalDeviceMemoryProperties) L(vkAllocateMemory) L(vkBindBufferMemory)
  L(vkCreateCommandPool) L(vkAllocateCommandBuffers) L(vkBeginCommandBuffer) L(vkCmdFillBuffer) L(vkEndCommandBuffer) L(vkQueueSubmit)
  L(vkQueueWaitIdle) L(vkMapMemory) L(vkDestroyDevice) L(vkDestroyInstance) L(vkFreeMemory) L(vkDestroyBuffer) L(vkDestroyCommandPool)
  uint32_t n=0; CK(vkEnumeratePhysicalDevices(inst,&n,0)); printf("devices: %u\n",n);
  VkPhysicalDevice pd[8]; if(n>8)n=8; CK(vkEnumeratePhysicalDevices(inst,&n,pd));
  int pick=-1;
  for(uint32_t i=0;i<n;i++){VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd[i],&p);
    printf(" [%u] %s type=%d api=%u.%u.%u\n",i,p.deviceName,p.deviceType,VK_VERSION_MAJOR(p.apiVersion),VK_VERSION_MINOR(p.apiVersion),VK_VERSION_PATCH(p.apiVersion));
    if(p.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU&&pick<0)pick=i;}
  if(pick<0)pick=0;
  uint32_t qn=0; vkGetPhysicalDeviceQueueFamilyProperties(pd[pick],&qn,0);
  VkQueueFamilyProperties qf[16]; if(qn>16)qn=16; vkGetPhysicalDeviceQueueFamilyProperties(pd[pick],&qn,qf);
  int gq=-1; for(uint32_t i=0;i<qn;i++) if(qf[i].queueFlags&VK_QUEUE_GRAPHICS_BIT){gq=i;break;}
  if(gq<0){printf("FAIL no graphics queue\n");return 1;}
  float pr=1; VkDeviceQueueCreateInfo qc={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,0,0,gq,1,&pr};
  VkDeviceCreateInfo dc={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,0,0,1,&qc};
  VkDevice dev; CK(vkCreateDevice(pd[pick],&dc,0,&dev));
  VkQueue q; vkGetDeviceQueue(dev,gq,0,&q);
  VkBufferCreateInfo bc={VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,0,0,4096,VK_BUFFER_USAGE_TRANSFER_DST_BIT};
  VkBuffer buf; CK(vkCreateBuffer(dev,&bc,0,&buf));
  VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev,buf,&mr);
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd[pick],&mp);
  const VkMemoryPropertyFlags want=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  int mt=-1; for(uint32_t i=0;i<mp.memoryTypeCount;i++) if((mr.memoryTypeBits&(1u<<i))&&(mp.memoryTypes[i].propertyFlags&want)==want){mt=i;break;}
  if(mt<0){printf("FAIL no host-visible memory type\n");return 1;}
  printf("memory type %d (bits 0x%x)\n",mt,mr.memoryTypeBits);
  VkMemoryAllocateInfo ma={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,mr.size,mt};
  VkDeviceMemory mem; CK(vkAllocateMemory(dev,&ma,0,&mem)); CK(vkBindBufferMemory(dev,buf,mem,0));
  VkCommandPoolCreateInfo pc={VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,0,0,gq}; VkCommandPool pool; CK(vkCreateCommandPool(dev,&pc,0,&pool));
  VkCommandBufferAllocateInfo ca={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,0,pool,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1}; VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev,&ca,&cb));
  VkCommandBufferBeginInfo bi={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CK(vkBeginCommandBuffer(cb,&bi));
  vkCmdFillBuffer(cb,buf,0,4096,0xC0FFEE42); CK(vkEndCommandBuffer(cb));
  VkSubmitInfo si={VK_STRUCTURE_TYPE_SUBMIT_INFO,0,0,0,0,1,&cb}; CK(vkQueueSubmit(q,1,&si,0)); CK(vkQueueWaitIdle(q));
  uint32_t*p; CK(vkMapMemory(dev,mem,0,4096,0,(void**)&p));
  int ok=p[0]==0xC0FFEE42&&p[1023]==0xC0FFEE42;
  printf("readback[0]=0x%08X [1023]=0x%08X -> %s\n",p[0],p[1023],ok?"GPU OK":"MISMATCH");
  *keep=dev;
  return !ok;
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    VkDevice dev = 0; int bad = gpu_fill(&dev);
    char self[MAX_PATH]; GetModuleFileNameA(0, self, sizeof self); const char *base = strrchr(self, '\\'); base = base ? base + 1 : self;
    FILE *o = fopen(argv[1], "a"); if (!o) return 2;
    fprintf(o, "%s|%lu|%s\n", base, (unsigned long)GetCurrentProcessId(), bad ? "MISMATCH" : "GPU OK"); fclose(o);
    if (argc > 2) {
        static char cl[4096]; int n = 0;
        n += snprintf(cl + n, sizeof cl - n, "\"%s\" \"%s\"", argv[2], argv[1]);
        for (int i = 3; i < argc; i++) n += snprintf(cl + n, sizeof cl - n, " \"%s\"", argv[i]);
        STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
        if (!CreateProcessA(argv[2], cl, 0, 0, TRUE, 0, 0, 0, &si, &pi)) { printf("FAIL CreateProcess %s: %lu\n", argv[2], GetLastError()); return 1; }
        WaitForSingleObject(pi.hProcess, 60000);
    }
    return bad;
}
