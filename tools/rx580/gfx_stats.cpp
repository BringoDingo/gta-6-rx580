// gfx_stats <vs.spv> <ps.spv> [more pairs]: builds each vertex+fragment pair as one graphics pipeline (layout reflected
// from the modules; vertex inputs and render-target count inferred from their Location decorations) on the first RX 580 /
// Polaris device and prints the driver's statistics (VK_AMD_shader_info) for both stages: vgprs, sgprs, scratch,
// instructions (counted from the driver disassembly) and the waves per SIMD the registers allow.
// GFX_DIS=1 writes gfx_vs.isa.txt / gfx_ps.isa.txt (the last pair's disassembly) to the current directory;
// GFX_UNOPT=1 builds with VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT.
// Offline measurement only, no draw is issued. Build (MSVC): cl /O1 /EHsc /std:c++17 gfx_stats.cpp /link vulkan-1.lib
// Pack modules must be the exact shipped bytes: translate with the pack's flags (tools/rx580/translate_full_pack.sh
// COMMON line plus --wave32-split-compute --wave64-graphics off), or the register numbers describe another shader.
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <fstream>
#include <iterator>
#include <algorithm>
struct Var { uint32_t id, type, sc; };
struct Bind { uint32_t set, binding; VkDescriptorType type; uint32_t count; };
static std::vector<uint32_t> read(const char* p) {
    std::ifstream f(p, std::ios::binary); std::vector<char> b((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(b.size() / 4); std::memcpy(w.data(), b.data(), w.size() * 4); return w;
}
static std::vector<Bind> reflect(const std::vector<uint32_t>& w, bool& push, uint32_t& pushsize) {
    std::map<uint32_t, uint32_t> set, bind, ptrt, ptrsc, arrt, arrlen, imgsampled, constv, structsz;
    std::map<uint32_t, int> kind;  // 1 image 2 sampler 3 sampledimage 4 struct 5 array 6 runtime array
    std::vector<Var> vars; std::set<uint32_t> block, bufblock;
    push = false; pushsize = 0;
    for (size_t i = 5; i < w.size();) {
        uint32_t op = w[i] & 0xFFFF, n = w[i] >> 16; const uint32_t* p = &w[i];
        switch (op) {
        case 71: if (p[2] == 34) set[p[1]] = p[3]; else if (p[2] == 33) bind[p[1]] = p[3]; else if (p[2] == 2) block.insert(p[1]); break;
        case 25: kind[p[1]] = 1; imgsampled[p[1]] = p[7]; break;
        case 26: kind[p[1]] = 2; break;
        case 27: kind[p[1]] = 3; break;
        case 30: kind[p[1]] = 4; break;
        case 28: kind[p[1]] = 5; arrt[p[1]] = p[2]; arrlen[p[1]] = p[3]; break;
        case 29: kind[p[1]] = 6; arrt[p[1]] = p[2]; break;
        case 32: ptrsc[p[1]] = p[2]; ptrt[p[1]] = p[3]; break;
        case 43: constv[p[2]] = p[3]; break;
        case 59: vars.push_back({p[2], p[1], p[3]}); break;
        }
        i += n ? n : 1;
    }
    std::vector<Bind> out;
    for (auto& v : vars) {
        uint32_t t = ptrt[v.type];
        if (v.sc == 9) { push = true; pushsize = 256; continue; }
        if (!set.count(v.id)) continue;
        uint32_t count = 1;
        while (kind[t] == 5 || kind[t] == 6) { count *= kind[t] == 5 ? std::max(1u, constv[arrlen[t]]) : 1024u; t = arrt[t]; }
        VkDescriptorType dt;
        if (v.sc == 2) dt = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        else if (v.sc == 12) dt = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        else if (kind[t] == 2) dt = VK_DESCRIPTOR_TYPE_SAMPLER;
        else if (kind[t] == 3) dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        else if (kind[t] == 1) dt = imgsampled[t] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        else if (kind[t] == 4 && v.sc == 0) dt = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        else continue;
        bool dup = false;
        for (auto& b : out) if (b.set == set[v.id] && b.binding == bind[v.id]) { b.count = std::max(b.count, count); dup = true; }
        if (!dup) out.push_back({set[v.id], bind[v.id], dt, count});
    }
    return out;
}

#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::fprintf(stderr, "%s failed %d\n", #x, r_); return 1; } } while (0)
// outputs (Location, Output) and inputs (Location, Input) of a module
static void io(const std::vector<uint32_t>& w, unsigned& nin, unsigned& nout) {
    std::map<uint32_t, uint32_t> loc; nin = nout = 0; std::vector<std::pair<uint32_t,uint32_t>> vars;
    for (size_t i = 5; i < w.size();) { uint32_t op = w[i] & 0xFFFF, n = w[i] >> 16; const uint32_t* p = &w[i];
        if (op == 71 && p[2] == 30) loc[p[1]] = p[3]; if (op == 59) vars.push_back({p[2], p[3]}); i += n ? n : 1; }
    for (auto& v : vars) if (loc.count(v.first)) { if (v.second == 1) ++nin; else if (v.second == 3) ++nout; }
}
static void stats(PFN_vkGetShaderInfoAMD info, VkDevice dev, VkPipeline pipe, VkShaderStageFlagBits st, const char* name) {
    VkShaderStatisticsInfoAMD s{}; size_t sz = sizeof s;
    if (info(dev, pipe, st, VK_SHADER_INFO_TYPE_STATISTICS_AMD, &sz, &s) != VK_SUCCESS) { std::printf("  %s: no statistics\n", name); return; }
    size_t dn = 0; info(dev, pipe, st, VK_SHADER_INFO_TYPE_DISASSEMBLY_AMD, &dn, nullptr);
    std::vector<char> text(dn + 1, 0); info(dev, pipe, st, VK_SHADER_INFO_TYPE_DISASSEMBLY_AMD, &dn, text.data());
    unsigned lines = 0, scratch_ops = 0; std::string t(text.data()); size_t pos = 0;
    while (pos < t.size()) { size_t e = t.find('\n', pos); if (e == std::string::npos) e = t.size(); std::string l = t.substr(pos, e - pos); pos = e + 1;
        size_t k = l.find_first_not_of(" \t"); if (k == std::string::npos) continue; if (l[k] == ';' || l[k] == '.' || (l.find(':') != std::string::npos && l.find(' ', k) == std::string::npos)) continue; ++lines;
        if (l.find("scratch_") != std::string::npos || (l.find("buffer_") != std::string::npos && l.find("offen") != std::string::npos && l.find("scratch") != std::string::npos)) ++scratch_ops; }
    unsigned vg = s.resourceUsage.numUsedVgprs; unsigned waves = vg ? std::min(10u, 256u / ((vg + 3) / 4 * 4)) : 10;
    std::printf("  %s: vgprs=%u sgprs=%u scratch=%llu instr~%u scratch_ops=%u waves/simd<=%u\n", name, vg, s.resourceUsage.numUsedSgprs,
        (unsigned long long)s.resourceUsage.scratchMemUsageInBytes, lines, scratch_ops, waves);
    if (std::getenv("GFX_DIS")) { std::ofstream o(std::string("gfx_") + name + ".isa.txt"); o << t; }
}
int main(int argc, char** argv) {   // gfx_stats <vs.spv> <ps.spv> [more pairs]
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO}; ai.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &ai;
    VkInstance inst; CK(vkCreateInstance(&ici, nullptr, &inst));
    uint32_t n = 0; vkEnumeratePhysicalDevices(inst, &n, nullptr); std::vector<VkPhysicalDevice> pd(n); vkEnumeratePhysicalDevices(inst, &n, pd.data());
    VkPhysicalDevice phys = pd[0];
    for (auto d : pd) { VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(d, &pr); if (std::strstr(pr.deviceName, "580") || std::strstr(pr.deviceName, "Polaris")) phys = d; }
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2}; f2.pNext = &f12;
    vkGetPhysicalDeviceFeatures2(phys, &f2);
    float pri = 1; VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}; qi.queueCount = 1; qi.pQueuePriorities = &pri;
    const char* exts[] = {"VK_AMD_shader_info"};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; dci.pNext = &f2; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qi; dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = exts;
    VkDevice dev; CK(vkCreateDevice(phys, &dci, nullptr, &dev));
    auto info = (PFN_vkGetShaderInfoAMD)vkGetDeviceProcAddr(dev, "vkGetShaderInfoAMD");
    for (int a = 1; a + 1 < argc; a += 2) {
        auto vsw = read(argv[a]), psw = read(argv[a + 1]);
        bool push1, push2; uint32_t p1, p2;
        auto b1 = reflect(vsw, push1, p1), b2 = reflect(psw, push2, p2);
        std::map<std::pair<uint32_t,uint32_t>, VkDescriptorSetLayoutBinding> merged; uint32_t maxset = 0;
        auto add = [&](std::vector<Bind>& bs, VkShaderStageFlags stg) { for (auto& b : bs) { auto& x = merged[{b.set, b.binding}]; x.binding = b.binding; x.descriptorType = b.type; x.descriptorCount = std::max(x.descriptorCount, b.count); x.stageFlags |= stg; maxset = std::max(maxset, b.set); } };
        add(b1, VK_SHADER_STAGE_VERTEX_BIT); add(b2, VK_SHADER_STAGE_FRAGMENT_BIT);
        std::vector<VkDescriptorSetLayout> layouts;
        for (uint32_t s = 0; s <= maxset; ++s) {
            std::vector<VkDescriptorSetLayoutBinding> v; for (auto& kv : merged) if (kv.first.first == s) v.push_back(kv.second);
            VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO}; li.bindingCount = (uint32_t)v.size(); li.pBindings = v.data();
            VkDescriptorSetLayout l; CK(vkCreateDescriptorSetLayout(dev, &li, nullptr, &l)); layouts.push_back(l);
        }
        VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO}; pli.setLayoutCount = (uint32_t)layouts.size(); pli.pSetLayouts = layouts.data();
        if (push1 || push2) { pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pr; }
        VkPipelineLayout pl; CK(vkCreatePipelineLayout(dev, &pli, nullptr, &pl));
        unsigned vin, vout, pin, pout; io(vsw, vin, vout); io(psw, pin, pout);
        if (!pout) pout = 1;
        std::vector<VkAttachmentDescription> att(pout); std::vector<VkAttachmentReference> ref(pout);
        for (unsigned i = 0; i < pout; ++i) { att[i] = {}; att[i].format = VK_FORMAT_R8G8B8A8_UNORM; att[i].samples = VK_SAMPLE_COUNT_1_BIT; att[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; att[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE; att[i].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED; att[i].finalLayout = VK_IMAGE_LAYOUT_GENERAL; ref[i] = {i, VK_IMAGE_LAYOUT_GENERAL}; }
        VkSubpassDescription sp{}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = pout; sp.pColorAttachments = ref.data();
        VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO}; rpi.attachmentCount = pout; rpi.pAttachments = att.data(); rpi.subpassCount = 1; rpi.pSubpasses = &sp;
        VkRenderPass rp; CK(vkCreateRenderPass(dev, &rpi, nullptr, &rp));
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO}; VkShaderModule vm, pm;
        mi.codeSize = vsw.size() * 4; mi.pCode = vsw.data(); CK(vkCreateShaderModule(dev, &mi, nullptr, &vm));
        mi.codeSize = psw.size() * 4; mi.pCode = psw.data(); CK(vkCreateShaderModule(dev, &mi, nullptr, &pm));
        VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main", nullptr},
                                                 {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, pm, "main", nullptr}};
        std::vector<VkVertexInputAttributeDescription> va(vin); for (unsigned i = 0; i < vin; ++i) va[i] = {i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, i * 16};
        VkVertexInputBindingDescription vb{0, std::max(16u, vin * 16), VK_VERTEX_INPUT_RATE_VERTEX};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO}; vi.vertexBindingDescriptionCount = vin ? 1 : 0; vi.pVertexBindingDescriptions = &vb; vi.vertexAttributeDescriptionCount = vin; vi.pVertexAttributeDescriptions = va.data();
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO}; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkViewport vp{0, 0, 64, 64, 0, 1}; VkRect2D sc{{0, 0}, {64, 64}};
        VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO}; vps.viewportCount = 1; vps.pViewports = &vp; vps.scissorCount = 1; vps.pScissors = &sc;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO}; rs.lineWidth = 1; rs.cullMode = VK_CULL_MODE_NONE;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO}; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState cba{}; cba.colorWriteMask = 0xf; std::vector<VkPipelineColorBlendAttachmentState> cbas(pout, cba);
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO}; cb.attachmentCount = pout; cb.pAttachments = cbas.data();
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}; gi.stageCount = 2; gi.pStages = st; gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vps; gi.pRasterizationState = &rs; gi.pMultisampleState = &ms; gi.pColorBlendState = &cb; gi.layout = pl; gi.renderPass = rp;
        if (std::getenv("GFX_UNOPT")) gi.flags = VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
        VkPipeline pipe; VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gi, nullptr, &pipe);
        std::printf("%s + %s (vs in=%u ps out=%u)\n", argv[a], argv[a + 1], vin, pout);
        if (r != VK_SUCCESS) { std::printf("  pipeline failed %d\n", r); continue; }
        stats(info, dev, pipe, VK_SHADER_STAGE_VERTEX_BIT, "vs"); stats(info, dev, pipe, VK_SHADER_STAGE_FRAGMENT_BIT, "ps");
    }
    return 0;
}
