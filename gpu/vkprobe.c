/* NekoNT GPU bridge step 1: prove the host Vulkan driver works from a plain dynamic process. */
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d\n",#x,r_);return 1;}}while(0)
int main(void){
  VkApplicationInfo ai={VK_STRUCTURE_TYPE_APPLICATION_INFO,0,"vkprobe",1,"nekont",1,VK_API_VERSION_1_1};
  VkInstanceCreateInfo ic={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,0,0,&ai};
  VkInstance inst; CK(vkCreateInstance(&ic,0,&inst));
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
  float pr=1; VkDeviceQueueCreateInfo qc={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,0,0,gq,1,&pr};
  VkDeviceCreateInfo dc={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,0,0,1,&qc};
  VkDevice dev; CK(vkCreateDevice(pd[pick],&dc,0,&dev));
  VkQueue q; vkGetDeviceQueue(dev,gq,0,&q);
  /* host-visible buffer, clear it with vkCmdFillBuffer on the GPU, read back */
  VkBufferCreateInfo bc={VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,0,0,4096,VK_BUFFER_USAGE_TRANSFER_DST_BIT};
  VkBuffer buf; CK(vkCreateBuffer(dev,&bc,0,&buf));
  VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev,buf,&mr);
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd[pick],&mp);
  int mt=-1; for(uint32_t i=0;i<mp.memoryTypeCount;i++) if((mr.memoryTypeBits&(1u<<i))&&(mp.memoryTypes[i].propertyFlags&(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))==(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)){mt=i;break;}
  VkMemoryAllocateInfo ma={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,0,mr.size,mt};
  VkDeviceMemory mem; CK(vkAllocateMemory(dev,&ma,0,&mem)); CK(vkBindBufferMemory(dev,buf,mem,0));
  VkCommandPoolCreateInfo pc={VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,0,0,gq}; VkCommandPool pool; CK(vkCreateCommandPool(dev,&pc,0,&pool));
  VkCommandBufferAllocateInfo ca={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,0,pool,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1}; VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev,&ca,&cb));
  VkCommandBufferBeginInfo bi={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CK(vkBeginCommandBuffer(cb,&bi));
  vkCmdFillBuffer(cb,buf,0,4096,0xC0FFEE42); CK(vkEndCommandBuffer(cb));
  VkSubmitInfo si={VK_STRUCTURE_TYPE_SUBMIT_INFO,0,0,0,0,1,&cb}; CK(vkQueueSubmit(q,1,&si,0)); CK(vkQueueWaitIdle(q));
  uint32_t*p; CK(vkMapMemory(dev,mem,0,4096,0,(void**)&p));
  printf("readback[0]=0x%08X [1023]=0x%08X -> %s\n",p[0],p[1023],(p[0]==0xC0FFEE42&&p[1023]==0xC0FFEE42)?"GPU OK":"MISMATCH");
  return !(p[0]==0xC0FFEE42);
}
