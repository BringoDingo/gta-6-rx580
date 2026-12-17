#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <fstream>
#include <iterator>
#define CK(x) do{VkResult r_=(x); if(r_){std::printf("FAIL %s = %d line %d\n",#x,r_,__LINE__);std::exit(1);}}while(0)
int main(int argc,char**argv){
  VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO}; ai.apiVersion=VK_API_VERSION_1_2;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo=&ai; VkInstance inst; CK(vkCreateInstance(&ici,nullptr,&inst));
  uint32_t n=0; vkEnumeratePhysicalDevices(inst,&n,nullptr); std::vector<VkPhysicalDevice> pd(n); vkEnumeratePhysicalDevices(inst,&n,pd.data());
  VkPhysicalDevice phys=nullptr; for(auto d:pd){VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(d,&p); std::printf("device: %s type %d\n",p.deviceName,p.deviceType); if(p.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU&&!phys)phys=d;}
  if(!phys){std::printf("no discrete\n");return 1;}
  VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES}; f12.bufferDeviceAddress=VK_TRUE;
  float pr=1; VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; 
  uint32_t qn=0; vkGetPhysicalDeviceQueueFamilyProperties(phys,&qn,nullptr); std::vector<VkQueueFamilyProperties> qf(qn); vkGetPhysicalDeviceQueueFamilyProperties(phys,&qn,qf.data());
  uint32_t fam=0; for(uint32_t i=0;i<qn;i++) if(qf[i].queueFlags&VK_QUEUE_COMPUTE_BIT){fam=i;break;}
  qi.queueFamilyIndex=fam; qi.queueCount=1; qi.pQueuePriorities=&pr;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; dci.pNext=&f12; dci.queueCreateInfoCount=1; dci.pQueueCreateInfos=&qi; VkDevice dev; CK(vkCreateDevice(phys,&dci,nullptr,&dev));
  VkQueue q; vkGetDeviceQueue(dev,fam,0,&q);
  auto getAddr=(PFN_vkGetBufferDeviceAddress)vkGetDeviceProcAddr(dev,"vkGetBufferDeviceAddress");
  std::ifstream fs((argc>1?argv[1]:"atomic_probe.spv"),std::ios::binary); std::vector<char> code((std::istreambuf_iterator<char>(fs)),{});
  VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; smi.codeSize=code.size(); smi.pCode=(uint32_t*)code.data(); VkShaderModule sm; CK(vkCreateShaderModule(dev,&smi,nullptr,&sm));
  std::printf("module loaded: %zu bytes\n",code.size());
  VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT,0,8}; VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; pli.pushConstantRangeCount=1; pli.pPushConstantRanges=&pcr; VkPipelineLayout pl; CK(vkCreatePipelineLayout(dev,&pli,nullptr,&pl));
  VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO}; cpi.layout=pl; cpi.stage={VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,nullptr,0,VK_SHADER_STAGE_COMPUTE_BIT,sm,"main",nullptr}; VkPipeline pipe; CK(vkCreateComputePipelines(dev,nullptr,1,&cpi,nullptr,&pipe));
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(phys,&mp);
  VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; cpci.queueFamilyIndex=fam; VkCommandPool pool; CK(vkCreateCommandPool(dev,&cpci,nullptr,&pool));
  struct Case{const char*name; VkMemoryPropertyFlags need, avoid; VkDeviceSize size;};
  VkMemoryPropertyFlags HV=VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, DL=VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  Case cases[]={{"system memory, host visible+coherent (no device-local)",HV,DL,64ull<<20},{"host visible+coherent+device-local (BAR window)",HV|DL,0,64ull<<20},{"device-local only (read back by copy)",DL,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,64ull<<20}};
  for(auto&c:cases){
    int mt=-1; for(uint32_t i=0;i<mp.memoryTypeCount;i++){auto fl=mp.memoryTypes[i].propertyFlags; if((fl&c.need)==c.need&&!(fl&c.avoid)){mt=i;break;}}
    if(mt<0){std::printf("[%s] no such memory type\n",c.name);continue;}
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bi.size=c.size; bi.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT; VkBuffer buf; CK(vkCreateBuffer(dev,&bi,nullptr,&buf));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev,buf,&mr);
    VkMemoryAllocateFlagsInfo fi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO}; fi.flags=VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,&fi,mr.size,(uint32_t)mt}; VkDeviceMemory mem; CK(vkAllocateMemory(dev,&mai,nullptr,&mem)); CK(vkBindBufferMemory(dev,buf,mem,0));
    VkBufferDeviceAddressInfo ba{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO}; ba.buffer=buf; VkDeviceAddress base=getAddr(dev,&ba);
    const VkDeviceSize off=0x7E000; VkDeviceAddress addr=base+off;
    // staging for readback / clear
    VkBuffer sb; VkBufferCreateInfo sbi=bi; sbi.size=4096; CK(vkCreateBuffer(dev,&sbi,nullptr,&sb)); VkMemoryRequirements smr; vkGetBufferMemoryRequirements(dev,sb,&smr);
    int smt=-1; for(uint32_t i=0;i<mp.memoryTypeCount;i++){auto fl=mp.memoryTypes[i].propertyFlags; if((fl&HV)==HV&&!(fl&DL)){smt=i;break;}}
    VkMemoryAllocateInfo smai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,&fi,smr.size,(uint32_t)smt}; VkDeviceMemory smem; CK(vkAllocateMemory(dev,&smai,nullptr,&smem)); CK(vkBindBufferMemory(dev,sb,smem,0));
    uint32_t* sp; CK(vkMapMemory(dev,smem,0,4096,0,(void**)&sp));
    uint32_t* hp=nullptr; bool hostmap=(mp.memoryTypes[mt].propertyFlags&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)!=0; if(hostmap){CK(vkMapMemory(dev,mem,0,VK_WHOLE_SIZE,0,(void**)&hp)); std::memset((char*)hp+off,0,64);}
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,nullptr,pool,VK_COMMAND_BUFFER_LEVEL_PRIMARY,1}; VkCommandBuffer cb; CK(vkAllocateCommandBuffers(dev,&cai,&cb));
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; CK(vkBeginCommandBuffer(cb,&cbi));
    if(!hostmap){ vkCmdFillBuffer(cb,buf,off,64,0); VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,VK_ACCESS_TRANSFER_WRITE_BIT,VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT}; vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&mb,0,nullptr,0,nullptr);}
    vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,pipe); uint64_t pc=addr; vkCmdPushConstants(cb,pl,VK_SHADER_STAGE_COMPUTE_BIT,0,8,&pc); vkCmdDispatch(cb,1,1,1);
    VkMemoryBarrier mb2{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_HOST_READ_BIT|VK_ACCESS_TRANSFER_READ_BIT}; vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_HOST_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&mb2,0,nullptr,0,nullptr);
    if(!hostmap){VkBufferCopy cp{off,0,64}; vkCmdCopyBuffer(cb,buf,sb,1,&cp);}
    CK(vkEndCommandBuffer(cb)); VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; VkFence fe; CK(vkCreateFence(dev,&fci,nullptr,&fe));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount=1; si.pCommandBuffers=&cb; CK(vkQueueSubmit(q,1,&si,fe)); CK(vkWaitForFences(dev,1,&fe,VK_TRUE,~0ull));
    const uint32_t* r=hostmap?(const uint32_t*)((char*)hp+off):sp;   // read only after the fence
    std::printf("[%s] type %d: counter=%u (want 64) plain=0x%x (want 0xbeef) cas=0x%x (want 0x1234)\n",c.name,mt,r[0],r[1],r[2]);
  }
  return 0;}
