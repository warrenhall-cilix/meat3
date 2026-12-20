// storage_late: the GPU-write detector (src/layer/mirror/memory.cpp, storage_rw.h) when a descriptor is classified before the
// pipeline that writes it exists, as with asynchronous pipeline compiles. Runs against the loaded layer in mirror mode with
// WDB_TEST_MEM=shadow_cached,verify,no_shared[,extra] (no_shared: on a driver whose dma-buf / host-pointer probe passes, such as
// RADV, the upload buffers would otherwise be shared and the detector, which works on shadows, would have nothing to mark):
//   1. pipeline 1 (smoke_xform) reads binding 0 and writes binding 1 of one set layout;
//   2. upload buffer U (data written by the CPU) goes into binding 0 of set S (read-only: MIRROR_SHADOW_STORAGE_BIND rw=0), and
//      upload buffer W into binding 1;
//   3. S is copied to set T with one VkCopyDescriptorSet of two descriptors from binding 0 (it rolls over into binding 1): T's
//      record carries U and W;
//   4. pipeline 2 (smoke_late) is created: it WRITES binding 0;
//   5. T is bound with pipeline 2 and dispatched: the GPU overwrites U on A.
// The bind must re-evaluate T: binding 0 is now writable, so U's allocation gets MIRROR_SHADOW_UAV_BIND rw=1
// cmd=vkCmdBindDescriptorSets, a transition is counted, and the verify comparison skips U's pages (without the marking the
// GPU-written pages differ from the shadow: verify_mismatch_a). The data the GPU wrote is checked through a readback.
// Usage: storage_late [log file] [extra WDB_TEST_MEM items]. Last line: STORAGE_LATE_RESULT result=<PASS|FAIL> uav_late=<n>
// rw_transitions=<n> verify_skipped_gpu_pages=<n> verify_mismatch_a=<n> verify_mismatch_b=<n>
#include <dlfcn.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

#include "smoke_late.comp.spv.h"
#include "smoke_xform.comp.spv.h"

namespace {

int g_fail = 0;
#define CHECK(c, ...)                                  \
    do {                                               \
        if (!(c)) {                                    \
            std::fprintf(stderr, "FAIL: " __VA_ARGS__); \
            std::fprintf(stderr, "\n");                \
            ++g_fail;                                  \
        }                                              \
    } while (0)
#define VK(call)                                                                                            \
    do {                                                                                                    \
        VkResult r_ = (call);                                                                               \
        if (r_ < 0) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s = %d\n", __FILE__, __LINE__, #call, static_cast<int>(r_)); \
            std::exit(2);                                                                                   \
        }                                                                                                   \
    } while (0)

// key=<integer> of a record line; -1 when absent.
long long numf(const std::string& line, const char* key) {
    const size_t at = line.find(std::string(" ") + key + "=");
    return at == std::string::npos ? -1 : std::atoll(line.c_str() + at + std::strlen(key) + 2);
}

}  // namespace

int main(int argc, char** argv) {
    // Line-buffered: an exit-time abort (first RADV run) must not swallow STORAGE_LATE_RESULT.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const std::string log = argc > 1 ? argv[1] : "/tmp/storage_late.log";
    const std::string extra = (argc > 2 && argv[2][0]) ? std::string(",") + argv[2] : "";
    ::setenv("WDB_ENABLE", "1", 0);
    ::setenv("WDB_MODE", "mirror", 0);
    ::setenv("WDB_TEST_SAME_DEVICE", "1", 0);
    ::setenv("WDB_LOG", log.c_str(), 1);
    ::setenv("WDB_TEST_MEM", ("shadow_cached,verify,no_shared" + extra).c_str(), 1);
    ::unlink(log.c_str());

    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::fprintf(stderr, "no libvulkan.so.1\n");
        return 2;
    }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    VkInstance inst;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "storage_late", 1, "none", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
    VK(reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"))(&ici, nullptr, &inst));
#define IF(name) auto name = reinterpret_cast<PFN_##name>(gipa(inst, #name))
    IF(vkEnumeratePhysicalDevices);
    IF(vkGetPhysicalDeviceMemoryProperties);
    IF(vkGetPhysicalDeviceQueueFamilyProperties);
    IF(vkCreateDevice);
    IF(vkGetDeviceProcAddr);
    IF(vkDestroyInstance);
    uint32_t n = 1;
    VkPhysicalDevice pd = nullptr;
    VK(vkEnumeratePhysicalDevices(inst, &n, &pd));
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t qf = 0, nq = 8;
    VkQueueFamilyProperties qp[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (uint32_t i = 0; i < nq; ++i)
        if (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            qf = i;
            break;
        }
    float prio = 1;
    VkDeviceQueueCreateInfo dq{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, qf, 1, &prio};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &dq, 0, nullptr, 0, nullptr, nullptr};
    VkDevice dev;
    VK(vkCreateDevice(pd, &dci, nullptr, &dev));
#define DF(name) auto name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(dev, #name))
    DF(vkGetDeviceQueue); DF(vkCreateBuffer); DF(vkGetBufferMemoryRequirements); DF(vkAllocateMemory); DF(vkBindBufferMemory);
    DF(vkMapMemory); DF(vkUnmapMemory); DF(vkInvalidateMappedMemoryRanges); DF(vkCreateCommandPool); DF(vkAllocateCommandBuffers);
    DF(vkBeginCommandBuffer); DF(vkEndCommandBuffer); DF(vkQueueSubmit); DF(vkCreateFence); DF(vkWaitForFences); DF(vkFreeMemory);
    DF(vkDestroyBuffer); DF(vkDestroyFence); DF(vkDestroyCommandPool); DF(vkDestroyDevice); DF(vkDeviceWaitIdle);
    DF(vkCreateShaderModule); DF(vkDestroyShaderModule); DF(vkCreateDescriptorSetLayout); DF(vkDestroyDescriptorSetLayout);
    DF(vkCreatePipelineLayout); DF(vkDestroyPipelineLayout); DF(vkCreateComputePipelines); DF(vkDestroyPipeline);
    DF(vkCreateDescriptorPool); DF(vkDestroyDescriptorPool); DF(vkAllocateDescriptorSets); DF(vkUpdateDescriptorSets);
    DF(vkCmdBindPipeline); DF(vkCmdBindDescriptorSets); DF(vkCmdPushConstants); DF(vkCmdDispatch); DF(vkCmdPipelineBarrier);
    VkQueue q;
    vkGetDeviceQueue(dev, qf, 0, &q);

    // Two upload buffers in their own allocations (the first host-visible type; shadow_cached makes lavapipe's cached type upload).
    constexpr uint32_t kN = 4096;  // elements: 16 KiB, four pages
    constexpr VkDeviceSize kSize = kN * 4;
    auto make = [&](VkBuffer* b, VkDeviceMemory* m) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, kSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        VK(vkCreateBuffer(dev, &bi, nullptr, b));
        VkMemoryRequirements rq;
        vkGetBufferMemoryRequirements(dev, *b, &rq);
        uint32_t t = 0;
        for (; t < mp.memoryTypeCount; ++t)
            if (((rq.memoryTypeBits >> t) & 1u) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) break;
        if (t == mp.memoryTypeCount) {
            std::fprintf(stderr, "no host-visible type\n");
            std::exit(2);
        }
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, rq.size, t};
        VK(vkAllocateMemory(dev, &ai, nullptr, m));
        VK(vkBindBufferMemory(dev, *b, *m, 0));
    };
    VkBuffer ub, wb, cbuf;
    VkDeviceMemory um, wm, cm;
    make(&ub, &um);
    make(&wb, &wm);
    make(&cbuf, &cm);  // control: never in a descriptor, so the verify comparison still checks its pages
    uint32_t *u = nullptr, *w = nullptr, *ctl = nullptr;
    VK(vkMapMemory(dev, um, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&u)));
    VK(vkMapMemory(dev, wm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&w)));
    VK(vkMapMemory(dev, cm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&ctl)));
    for (uint32_t i = 0; i < kN; ++i) {
        u[i] = 0x5000 + i;  // data in every page: the verify comparison would look at them
        w[i] = i;
        ctl[i] = 0x7000 + i;
    }

    // 1. one set layout (two storage buffers), pipeline 1 = smoke_xform: binding 0 read-only, binding 1 written
    const VkDescriptorSetLayoutBinding lb[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo lci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, lb};
    VkDescriptorSetLayout dsl;
    VK(vkCreateDescriptorSetLayout(dev, &lci, nullptr, &dsl));
    const VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, 1, &pcr};
    VkPipelineLayout pl;
    VK(vkCreatePipelineLayout(dev, &plci, nullptr, &pl));
    auto pipeline = [&](const uint32_t* code, size_t bytes, VkShaderModule* sm, VkPipeline* p) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, bytes, code};
        VK(vkCreateShaderModule(dev, &smci, nullptr, sm));
        VkComputePipelineCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, *sm, "main", nullptr};
        cpci.layout = pl;
        VK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, p));
    };
    VkShaderModule sm1, sm2;
    VkPipeline p1, p2;
    pipeline(smoke_xform_comp_spv, sizeof smoke_xform_comp_spv, &sm1, &p1);

    // 2. U into binding 0 of S (read-only so far), W into binding 1
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 2, 1, &ps};
    VkDescriptorPool dp;
    VK(vkCreateDescriptorPool(dev, &dpci, nullptr, &dp));
    const VkDescriptorSetLayout two[2] = {dsl, dsl};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 2, two};
    VkDescriptorSet sets[2];  // S, T
    VK(vkAllocateDescriptorSets(dev, &dsai, sets));
    const VkDescriptorBufferInfo bis[2] = {{ub, 0, VK_WHOLE_SIZE}, {wb, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet wr{};
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet = sets[0];
    wr.dstBinding = 0;
    wr.descriptorCount = 2;  // rolls over: U -> binding 0, W -> binding 1
    wr.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr.pBufferInfo = bis;
    vkUpdateDescriptorSets(dev, 1, &wr, 0, nullptr);
    // 3. S -> T, two descriptors from binding 0 (rolls over into binding 1)
    VkCopyDescriptorSet cp{};
    cp.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
    cp.srcSet = sets[0];
    cp.dstSet = sets[1];
    cp.descriptorCount = 2;
    vkUpdateDescriptorSets(dev, 0, nullptr, 1, &cp);
    // 4. the late pipeline: writes binding 0
    pipeline(smoke_late_comp_spv, sizeof smoke_late_comp_spv, &sm2, &p2);

    // 5. bind T, dispatch pipeline 2: U[i] = W[i] * 3 + 1
    VkCommandPool cpool;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, qf};
    VK(vkCreateCommandPool(dev, &pci, nullptr, &cpool));
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VK(vkAllocateCommandBuffers(dev, &cai, &cb));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    VK(vkBeginCommandBuffer(cb, &bi));
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p2);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &sets[1], 0, nullptr);
    const uint32_t pc[2] = {3, kN};
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(cb, kN / 64, 1, 1);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    VK(vkEndCommandBuffer(cb));
    VkFence fence;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    VK(vkCreateFence(dev, &fci, nullptr, &fence));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
    VK(vkQueueSubmit(q, 1, &si, fence));
    VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10ull * 1000000000ull));
    VkMappedMemoryRange rr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, um, 0, VK_WHOLE_SIZE};
    VK(vkInvalidateMappedMemoryRanges(dev, 1, &rr));  // the GPU's bytes reach the shadow
    size_t wrong = 0;
    for (uint32_t i = 0; i < kN; ++i) wrong += u[i] != i * 3 + 1;
    CHECK(wrong == 0, "%zu words of U were not written by pipeline 2", wrong);
    // A CPU write after the GPU write: a dirty pass must still run (and the verify comparison with it).
    u[0] = 1;
    VK(vkBeginCommandBuffer(cb, &bi));
    VK(vkEndCommandBuffer(cb));
    VK(vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE));
    VK(vkDeviceWaitIdle(dev));

    vkUnmapMemory(dev, um);
    vkUnmapMemory(dev, wm);
    vkUnmapMemory(dev, cm);
    vkDestroyFence(dev, fence, nullptr);
    vkDestroyCommandPool(dev, cpool, nullptr);
    vkDestroyDescriptorPool(dev, dp, nullptr);
    vkDestroyPipeline(dev, p1, nullptr);
    vkDestroyPipeline(dev, p2, nullptr);
    vkDestroyShaderModule(dev, sm1, nullptr);
    vkDestroyShaderModule(dev, sm2, nullptr);
    vkDestroyPipelineLayout(dev, pl, nullptr);
    vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    vkDestroyBuffer(dev, ub, nullptr);
    vkDestroyBuffer(dev, wb, nullptr);
    vkDestroyBuffer(dev, cbuf, nullptr);
    vkFreeMemory(dev, um, nullptr);
    vkFreeMemory(dev, wm, nullptr);
    vkFreeMemory(dev, cm, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);

    usleep(300000);
    std::ifstream f(log);
    std::string line, total, gw, ro_line;
    long long uav_late = 0;
    while (std::getline(f, line)) {
        if (line.find("MIRROR_MEM_TOTAL ") != std::string::npos) total = line;
        if (line.find("MIRROR_SHADOW_GPU_WRITE_TOTAL ") != std::string::npos) gw = line;
        if (line.find("MIRROR_SHADOW_STORAGE_BIND ") != std::string::npos && line.find(" rw=0") != std::string::npos) ro_line = line;
        if (line.find("MIRROR_SHADOW_UAV_BIND ") != std::string::npos && line.find(" binding=0 rw=1 cmd=vkCmdBindDescriptorSets ") != std::string::npos) {
            std::printf("%s\n", line.c_str());
            ++uav_late;
        }
        if (line.find("MIRROR_ASSERT") != std::string::npos) {
            std::fprintf(stderr, "%s\n", line.c_str());
            ++g_fail;
        }
    }
    std::printf("%s\n%s\n", gw.c_str(), total.c_str());
    CHECK(!total.empty(), "no MIRROR_MEM_TOTAL in %s (was the layer loaded in mirror mode?)", log.c_str());
    CHECK(!ro_line.empty(), "U was not first classified read-only (no MIRROR_SHADOW_STORAGE_BIND rw=0)");
    CHECK(uav_late == 1, "the bind did not report U's binding as written (MIRROR_SHADOW_UAV_BIND binding=0 rw=1 cmd=vkCmdBindDescriptorSets: %lld)", uav_late);
    CHECK(numf(gw, "rw_transitions") > 0, "no rw_transitions counted");
    CHECK(numf(gw, "uav_binds") >= 2, "uav_binds=%lld (W at the write, U at the bind)", numf(gw, "uav_binds"));
    CHECK(numf(total, "verify_pages") > 0, "the verify mode checked no pages (the control allocation)");
    CHECK(numf(total, "verify_skipped_gpu_pages") > 0, "no GPU-written page was skipped");
    CHECK(numf(total, "verify_mismatch_a") == 0 && numf(total, "verify_mismatch_b") == 0, "verify mismatches (a=%lld b=%lld)", numf(total, "verify_mismatch_a"),
          numf(total, "verify_mismatch_b"));
    std::printf("STORAGE_LATE_RESULT result=%s uav_late=%lld rw_transitions=%lld verify_skipped_gpu_pages=%lld verify_mismatch_a=%lld verify_mismatch_b=%lld\n",
                g_fail ? "FAIL" : "PASS", uav_late, numf(gw, "rw_transitions"), numf(total, "verify_skipped_gpu_pages"), numf(total, "verify_mismatch_a"),
                numf(total, "verify_mismatch_b"));
    return g_fail ? 1 : 0;
}
