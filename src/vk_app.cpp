#include "vk_app.h"

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_vulkan.h"
#include "imgui_panel.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

#include <windows.h>

// Directory containing rt_gui.exe.  Shader .spv files live in
// "<exe_dir>/shaders", so the app works regardless of the working directory
// (e.g. launching via Explorer double-click).
static std::string exe_dir() {
    char buf[1024];
    DWORD n = GetModuleFileNameA(NULL, buf, sizeof(buf));
    std::string p(buf, n);
    size_t slash = p.find_last_of("\\/");
    return slash == std::string::npos ? "." : p.substr(0, slash);
}

// Frame-time histogram (debug telemetry): collect inter-frame deltas in RAM,
// dump once at shutdown.  No I/O in the hot path.
static const int kHistBins = 64;
static long long g_hist[kHistBins] = {0};   // index = frameTimeMs bucket (log2)
static long long g_histCount = 0;
static long long g_histMaxMs = 0;
static long long g_histSlow[128];
static long long g_histSlowIdx[128];
static double g_histSlowT[128];
static double g_histSlowWall[128];
static int g_histSlowCount = 0;
static std::chrono::steady_clock::time_point g_histStart = {};
static std::chrono::steady_clock::time_point g_histLast = {};

// Per-stage max tracking (single writer, dumped once at exit).
static float g_maxPoll = 0, g_maxImgui = 0, g_maxWait = 0, g_maxAcquire = 0;
static float g_maxRender = 0, g_maxSubmit = 0, g_maxPresent = 0;

// Wall-clock seconds (for aligning with external nvidia-smi sampling).
static double wall_now() {
    return std::chrono::duration<double>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

static void hist_record() {
    auto now = std::chrono::steady_clock::now();
    if (g_histLast != std::chrono::steady_clock::time_point{}) {
        long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           now - g_histLast).count();
        if (ms < 0) ms = 0;
        if (ms > g_histMaxMs) g_histMaxMs = ms;
        int idx = 0;
        long long v = 1;
        while (idx < kHistBins - 1 && v * 2 <= ms) { v *= 2; idx++; }
        g_hist[idx]++;
        g_histCount++;
        if (ms >= 16 && g_histSlowCount < 128) {
            g_histSlow[g_histSlowCount] = ms;
            g_histSlowIdx[g_histSlowCount] = g_histCount;
            g_histSlowT[g_histSlowCount] = std::chrono::duration<double>(
                now - g_histStart).count();
            g_histSlowWall[g_histSlowCount] = wall_now();
            g_histSlowCount++;
        }
    } else {
        g_histStart = now;
    }
    g_histLast = now;
}

static void hist_dump() {
    fprintf(stderr, "[hist] frames=%lld maxFrameMs=%lld\n", g_histCount, g_histMaxMs);
    for (int i = 0; i < kHistBins; i++) {
        if (g_hist[i] == 0) continue;
        long long lo = (1LL << i);
        fprintf(stderr, "[hist] %3lldms-%3lldms: %lld\n", lo,
                lo * 2 - 1, g_hist[i]);
    }
    if (g_histSlowCount > 0) {
        fprintf(stderr, "[hist] slow(>=16ms) @t+ms: ");
        for (int i = 0; i < (int)g_histSlowCount; i++)
            fprintf(stderr, "[%.1fs]%lldms ", g_histSlowT[i], g_histSlow[i]);
        fprintf(stderr, "\n");
        fprintf(stderr, "[hist] slow wall: ");
        for (int i = 0; i < (int)g_histSlowCount; i++)
            fprintf(stderr, "[%.1fs]%lldms ", g_histSlowWall[i], g_histSlow[i]);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "[hist] max poll=%.1f imgui=%.1f wait=%.1f acquire=%.1f "
                    "render=%.1f submit=%.1f present=%.1f\n",
            g_maxPoll, g_maxImgui, g_maxWait, g_maxAcquire, g_maxRender,
            g_maxSubmit, g_maxPresent);
}


#define CHECK_VK(expr)                                                         \
    do {                                                                       \
        VkResult _r = (expr);                                                  \
        if (_r != VK_SUCCESS) {                                                \
            FILE *_f = fopen("vulkan_error.log", "ab");                        \
            if (_f) {                                                          \
                fprintf(_f, "Vulkan error %d at %s:%d (%s)\n", _r, __FILE__,   \
                        __LINE__, #expr);                                      \
                fclose(_f);                                                    \
            }                                                                  \
            fprintf(stderr, "Vulkan error %d at %s:%d (%s)\n", _r, __FILE__,   \
                    __LINE__, #expr);                                          \
            fflush(stderr);                                                    \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)

// Physical device actually used, chosen by pick_phys() (needs the instance and
// surface at init time, so it can't live as a simple struct field default).
VkPhysicalDevice g_phys_selected = VK_NULL_HANDLE;

namespace {

// ---------------------------------------------------------------------------
//  Small helpers
// ---------------------------------------------------------------------------
bool g_validation = false;

void check_vk_result(VkResult err) {
    if (err != VK_SUCCESS) {
        fprintf(stderr, "ImGui vulkan error: %d\n", err);
        if (err < 0) std::exit(1);
    }
}

uint32_t find_memtype(VkPhysicalDevice pd, uint32_t typeFilter, VkFlags props) {
    VkPhysicalDeviceMemoryProperties m;
    vkGetPhysicalDeviceMemoryProperties(pd, &m);
    for (uint32_t i = 0; i < m.memoryTypeCount; ++i)
        if (typeFilter & (1u << i) && (m.memoryTypes[i].propertyFlags & props) == props)
            return i;
    throw std::runtime_error("no memory type");
}

VkBuffer create_buffer(VkDevice dev, VkPhysicalDevice pd, VkDeviceSize size,
                       VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                       VkDeviceMemory *outMem) {
    VkBufferCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = size;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer b;
    CHECK_VK(vkCreateBuffer(dev, &ci, nullptr, &b));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, b, &req);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = find_memtype(pd, req.memoryTypeBits, props);
    CHECK_VK(vkAllocateMemory(dev, &ai, nullptr, outMem));
    CHECK_VK(vkBindBufferMemory(dev, b, *outMem, 0));
    return b;
}

#include "shaders_embedded.h"

VkShaderModule load_shader(VkDevice dev, const char *rel) {
    // Prefer the SPIR-V baked into the exe so a single-file build works on
    // machines without the dev tree.  Falls back to a real file so a
    // freshly edited .comp can be hot-tested without rebuilding the exe.
    for (const EmbeddedSpv *e = kEmbeddedSpvs; e->name; ++e) {
        if (strcmp(e->name, rel) == 0) {
            VkShaderModuleCreateInfo ci = {};
            ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            ci.codeSize = e->size;
            ci.pCode = (const uint32_t *)e->data;
            VkShaderModule m;
            CHECK_VK(vkCreateShaderModule(dev, &ci, nullptr, &m));
            return m;
        }
    }
    std::string path = exe_dir() + "\\" + rel;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) throw std::runtime_error(std::string("cannot open shader: ") + path);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<char> code(sz);
    fread(code.data(), 1, sz, f);
    fclose(f);
    VkShaderModuleCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = (size_t)code.size();
    ci.pCode = (const uint32_t *)code.data();
    VkShaderModule m;
    CHECK_VK(vkCreateShaderModule(dev, &ci, nullptr, &m));
    return m;
}

std::vector<const char *> get_instance_exts() {
    uint32_t count = 0;
    const char **glfwExts = glfwGetRequiredInstanceExtensions(&count);
    std::vector<const char *> exts(glfwExts, glfwExts + count);
    exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);   // ensure surface present
    if (g_validation) exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    return exts;
}

// ---------------------------------------------------------------------------
//  Device selection
// ---------------------------------------------------------------------------
uint32_t find_q(VkPhysicalDevice pd, VkSurfaceKHR surf, VkQueueFlags need) {
    uint32_t qc = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qc, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qc);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qc, qfs.data());
    for (uint32_t i = 0; i < qc; ++i) {
        VkBool32 s = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surf, &s);
        if ((qfs[i].queueFlags & need) == need && s) return i;
    }
    throw std::runtime_error("no queue family");
}

VkSurfaceFormatKHR pick_format(VkPhysicalDevice pd, VkSurfaceKHR surf) {
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &n, fmts.data());
    for (auto &f : fmts)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM &&
            f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            return f;
    return fmts[0];
}

VkExtent2D pick_extent(VkPhysicalDevice pd, VkSurfaceKHR surf, int w, int h) {
    VkSurfaceCapabilitiesKHR cap;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &cap);
    if (cap.currentExtent.width != 0xFFFFFFFF) return cap.currentExtent;
    VkExtent2D e;
    e.width = std::max(cap.minImageExtent.width,
                       std::min(cap.maxImageExtent.width, (uint32_t)w));
    e.height = std::max(cap.minImageExtent.height,
                        std::min(cap.maxImageExtent.height, (uint32_t)h));
    return e;
}

} // namespace

// ---------------------------------------------------------------------------
//  Device selection (file scope so it can reference global g_state)
// ---------------------------------------------------------------------------
// Enumerate usable physical devices (graphics + compute + present on one
// queue family), fill AppState::vk_gpus with labeled names, then pick one:
//   - gpu_index in [0, n)  -> that exact device
//   - gpu_index < 0        -> auto: prefer discrete GPU, then integrated,
//                             then CPU / other (first match each tier).
// Stores the chosen device in g_phys_selected and its index in st.vk_chosen.
const char *typeLabel(int t);
void pick_phys(VkInstance inst, VkSurfaceKHR surf) {
    extern AppState g_state;
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    if (!n) throw std::runtime_error("no physical device");
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(inst, &n, devs.data());

    auto typeScore = [](VkPhysicalDeviceType t) {
        switch (t) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 3;
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 2;
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return 1;
        default: return 0;
        }
    };

    g_state.vk_gpus.clear();
    std::vector<VkPhysicalDevice> usable;
    std::vector<int> scores;
    for (auto d : devs) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(d, &props);
        uint32_t qc = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qc, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qc);
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qc, qfs.data());
        bool ok = false;
        for (uint32_t i = 0; i < qc; ++i) {
            VkBool32 supported = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(d, i, surf, &supported);
            if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT &&
                qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT && supported) {
                ok = true;
                break;
            }
        }
        if (!ok) continue;
        char label[512];
        std::snprintf(label, sizeof label, "[%s] %s", typeLabel(props.deviceType),
                      props.deviceName);
        g_state.vk_gpus.push_back(label);
        usable.push_back(d);
        scores.push_back(typeScore((VkPhysicalDeviceType)props.deviceType));
    }
    if (usable.empty()) throw std::runtime_error("no suitable device");

    int chosen = g_state.gpu_index;
    if (chosen < 0 || chosen >= (int)usable.size()) {
        // Auto: best tier, first occurrence wins.
        int bestScore = -1;
        chosen = 0;
        for (size_t i = 0; i < usable.size(); ++i)
            if (scores[i] > bestScore) { bestScore = scores[i]; chosen = (int)i; }
    }
    g_phys_selected = usable[chosen];
    g_state.vk_chosen = chosen;
    fprintf(stderr, "[vk] device %d/%zu: %s\n", chosen, g_state.vk_gpus.size(),
            g_state.vk_gpus[chosen].c_str());
}

const char *typeLabel(int t) {
    switch ((VkPhysicalDeviceType)t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "独显 dGPU";
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "集显 iGPU";
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return "CPU";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "虚拟 vGPU";
    case VK_PHYSICAL_DEVICE_TYPE_OTHER: return "其他 other";
    default: return "?";
    }
}

// ==========================================================================
//  VkApplication implementation
// ==========================================================================

// Probe the picked physical device for the VK_KHR_acceleration_structure /
// ray_query / buffer_device_address feature set.  Fills hw_available (and the
// feature structs used when creating the logical device).
void VkApplication::setup_hw_rt() {
    hw_available = false;

    // Ray tracing on Vulkan 1.2 needs the extensions enabled on top of 1.2
    // core.  vkGetPhysicalDeviceFeatures2 is core 1.1, so it's always there.
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(phys_dev, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    vkEnumerateDeviceExtensionProperties(phys_dev, nullptr, &n, exts.data());

    auto has = [&](const char *name) {
        for (auto &e : exts)
            if (!strcmp(e.extensionName, name)) return true;
        return false;
    };
    if (!has(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) ||
        !has(VK_KHR_RAY_QUERY_EXTENSION_NAME) ||
        !has(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) ||
        !has(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME))
        return;   // support missing -> stay on the software path

    hw_as_feats.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    hw_rq_feats.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
    hw_bda_feats.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
    hw_as_feats.pNext = &hw_rq_feats;
    hw_rq_feats.pNext = &hw_bda_feats;

    VkPhysicalDeviceFeatures2 f2 = {};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &hw_as_feats;
    vkGetPhysicalDeviceFeatures2(phys_dev, &f2);

    if (hw_as_feats.accelerationStructure && hw_rq_feats.rayQuery &&
        hw_bda_feats.bufferDeviceAddress)
        hw_available = true;
}
bool VkApplication::init(const char *title, int w, int h, int rt_w_, int rt_h_) {
    win_w = w;
    win_h = h;
    rt_w = rt_w_;
    rt_h = rt_h_;

    if (!glfwInit()) throw std::runtime_error("glfwInit failed");
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    window = glfwCreateWindow(w, h, title, nullptr, nullptr);
    if (!window) throw std::runtime_error("glfwCreateWindow failed");

    // Keep a fixed width/height ratio while the user resizes the window.
    aspect = (double)w / (double)h;
    glfwSetWindowUserPointer(window, this);
    glfwSetWindowSizeCallback(window, +[](GLFWwindow *win, int nw, int nh) {
        VkApplication *app = (VkApplication *)glfwGetWindowUserPointer(win);
        app->on_window_size(win, nw, nh);
    });

    VkApplicationInfo appInfo = {};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.apiVersion = VK_API_VERSION_1_2;

    uint32_t lc = 0;
    vkEnumerateInstanceLayerProperties(&lc, nullptr);
    std::vector<VkLayerProperties> layers(lc);
    vkEnumerateInstanceLayerProperties(&lc, layers.data());
    for (auto &l : layers)
        if (!strcmp(l.layerName, "VK_LAYER_KHRONOS_validation")) g_validation = true;

    auto exts = get_instance_exts();
    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &appInfo;
    ici.enabledExtensionCount = (uint32_t)exts.size();
    ici.ppEnabledExtensionNames = exts.data();
    std::vector<const char *> layersList;
    if (g_validation) layersList.push_back("VK_LAYER_KHRONOS_validation");
    ici.enabledLayerCount = (uint32_t)layersList.size();
    ici.ppEnabledLayerNames = layersList.data();
    CHECK_VK(vkCreateInstance(&ici, nullptr, &instance));

    CHECK_VK(glfwCreateWindowSurface(instance, window, nullptr, &surface));

    pick_phys(instance, surface);
    phys_dev = g_phys_selected;

    extern AppState g_state;
    setup_hw_rt();
    g_state.hwAvailable = hw_available;

    create_device_resources();

    // initial uniform upload
    rt_changed = false;
    return true;
}

// Create the device owned by the currently selected physical device: logical
// device + queue, swapchain, command pool/buffer, sync objects, render pass,
// framebuffers, descriptors, pipelines, ImGui Vulkan backend.
void VkApplication::create_device_resources() {
    VkDeviceQueueCreateInfo qcis[2];
    float prio = 1.0f;
    uint32_t qc = 0;

    // find a family that does graphics + compute + present
    graphics_family = find_q(phys_dev, surface,
                             VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT);
    compute_family = graphics_family;  // use same queue for simplicity
    qcis[qc] = {};
    qcis[qc].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qcis[qc].queueFamilyIndex = graphics_family;
    qcis[qc].queueCount = 1;
    qcis[qc].pQueuePriorities = &prio;
    ++qc;

    // Hardware ray tracing extensions + features (enabled only when the device
    // actually supports them; setup_hw_rt fills the feature structs).
    std::vector<const char *> devExts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (hw_available) {
        devExts.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
        devExts.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
        devExts.push_back(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
        devExts.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    }
    VkDeviceCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = qc;
    dci.pQueueCreateInfos = qcis;
    dci.enabledExtensionCount = (uint32_t)devExts.size();
    dci.ppEnabledExtensionNames = devExts.data();
    if (hw_available) {
        hw_as_feats = {};
        hw_rq_feats = {};
        hw_bda_feats = {};
        hw_as_feats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
        hw_rq_feats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
        hw_bda_feats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
        hw_as_feats.accelerationStructure = VK_TRUE;
        hw_rq_feats.rayQuery = VK_TRUE;
        hw_bda_feats.bufferDeviceAddress = VK_TRUE;
        // chain: pNext -> BDA -> rayQuery -> accelerationStructure
        dci.pNext = &hw_bda_feats;
        hw_bda_feats.pNext = &hw_rq_feats;
        hw_rq_feats.pNext = &hw_as_feats;
    }
    CHECK_VK(vkCreateDevice(phys_dev, &dci, nullptr, &device));

    vkGetDeviceQueue(device, graphics_family, 0, &graphics_queue);
    compute_queue = graphics_queue;

    // Resolve the RT entry points now that the device exists.
    if (hw_available) {
        pfnGetBufferDeviceAddress = (PFN_vkGetBufferDeviceAddressKHR)
            vkGetDeviceProcAddr(device, "vkGetBufferDeviceAddressKHR");
        pfnCreateAS = (PFN_vkCreateAccelerationStructureKHR)
            vkGetDeviceProcAddr(device, "vkCreateAccelerationStructureKHR");
        pfnDestroyAS = (PFN_vkDestroyAccelerationStructureKHR)
            vkGetDeviceProcAddr(device, "vkDestroyAccelerationStructureKHR");
        pfnGetBuildSizes = (PFN_vkGetAccelerationStructureBuildSizesKHR)
            vkGetDeviceProcAddr(device, "vkGetAccelerationStructureBuildSizesKHR");
        pfnCmdBuildAS = (PFN_vkCmdBuildAccelerationStructuresKHR)
            vkGetDeviceProcAddr(device, "vkCmdBuildAccelerationStructuresKHR");
        pfnGetASAddr = (PFN_vkGetAccelerationStructureDeviceAddressKHR)
            vkGetDeviceProcAddr(device, "vkGetAccelerationStructureDeviceAddressKHR");
        if (!pfnGetBufferDeviceAddress || !pfnCreateAS || !pfnDestroyAS ||
            !pfnGetBuildSizes || !pfnCmdBuildAS || !pfnGetASAddr)
            hw_available = false;   // unreliable entry points -> stay software
    }

    swapchain_format = pick_format(phys_dev, surface).format;
    recreate_swapchain();  // also creates render pass + framebuffers

    VkCommandPoolCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = graphics_family;
    CHECK_VK(vkCreateCommandPool(device, &pci, nullptr, &pool));

    VkCommandBufferAllocateInfo abi = {};
    abi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    abi.commandPool = pool;
    abi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    abi.commandBufferCount = 1;
    CHECK_VK(vkAllocateCommandBuffers(device, &abi, &cmd));

    VkSemaphoreCreateInfo sci = {};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    vkCreateSemaphore(device, &sci, nullptr, &image_ready);
    vkCreateSemaphore(device, &sci, nullptr, &render_finished);
    VkFenceCreateInfo fci = {};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(device, &fci, nullptr, &frame_fence);

    // GPU timestamp pool for compute/blit timing.
    {
        extern AppState g_state;
        VkPhysicalDeviceProperties pdp;
        vkGetPhysicalDeviceProperties(phys_dev, &pdp);
        uint32_t qc = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys_dev, &qc, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qc);
        vkGetPhysicalDeviceQueueFamilyProperties(phys_dev, &qc, qfs.data());
        bool tsBits = false;
        for (auto &qf : qfs)
            if (qf.timestampValidBits >= 32) tsBits = true;
        if (pdp.limits.timestampComputeAndGraphics && tsBits &&
            pdp.limits.timestampPeriod > 0.0f) {
            tsPeriodNs = pdp.limits.timestampPeriod;
            VkQueryPoolCreateInfo qpci = {};
            qpci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qpci.queryCount = 4;
            if (vkCreateQueryPool(device, &qpci, nullptr, &tsPool) == VK_SUCCESS)
                g_state.tsEnabled = true;
        }
    }

    // Seed the geometry from the current scene params (uniformData is the CPU
    // mirror updated by main() before frame()).
    hw_built = false;
    create_descriptors();
    create_pipelines();
    init_imgui();
}

// Destroy everything on the current VkDevice (keeps window/instance/surface so
// a different physical device can be bound right after).  Resets all handles.
void VkApplication::destroy_device_resources() {
    if (!device) return;
    vkDeviceWaitIdle(device);
    destroy_imgui();
    destroy_hw_rt();
    destroy_rt();
    if (dumpBuf) vkDestroyBuffer(device, dumpBuf, nullptr);
    dumpBuf = VK_NULL_HANDLE;
    if (dumpMem) vkFreeMemory(device, dumpMem, nullptr);
    dumpMem = VK_NULL_HANDLE;
    dumpAfterFrame = -1;
    if (uniformBuf) vkDestroyBuffer(device, uniformBuf, nullptr);
    if (uniformMem) vkFreeMemory(device, uniformMem, nullptr);
    if (descPool) vkDestroyDescriptorPool(device, descPool, nullptr);
    if (imguiPool) vkDestroyDescriptorPool(device, imguiPool, nullptr);
    if (computeSetLayout) vkDestroyDescriptorSetLayout(device, computeSetLayout, nullptr);
    if (fullSetLayout) vkDestroyDescriptorSetLayout(device, fullSetLayout, nullptr);
    if (computePipeline) vkDestroyPipeline(device, computePipeline, nullptr);
    if (hwPipeline) vkDestroyPipeline(device, hwPipeline, nullptr);
    if (computeLayout) vkDestroyPipelineLayout(device, computeLayout, nullptr);
    if (fullscreenPipeline) vkDestroyPipeline(device, fullscreenPipeline, nullptr);
    if (fullscreenLayout) vkDestroyPipelineLayout(device, fullscreenLayout, nullptr);
    if (render_pass) vkDestroyRenderPass(device, render_pass, nullptr);
    for (auto fb : framebuffers) vkDestroyFramebuffer(device, fb, nullptr);
    framebuffers.clear();
    for (auto v : swap_views) vkDestroyImageView(device, v, nullptr);
    swap_views.clear();
    if (swapchain) vkDestroySwapchainKHR(device, swapchain, nullptr);
    if (cmd) vkFreeCommandBuffers(device, pool, 1, &cmd);
    if (pool) vkDestroyCommandPool(device, pool, nullptr);
    if (image_ready) vkDestroySemaphore(device, image_ready, nullptr);
    if (render_finished) vkDestroySemaphore(device, render_finished, nullptr);
    if (frame_fence) vkDestroyFence(device, frame_fence, nullptr);
    if (tsPool) vkDestroyQueryPool(device, tsPool, nullptr);
    if (device) vkDestroyDevice(device, nullptr);

    uniformBuf = VK_NULL_HANDLE; uniformMem = VK_NULL_HANDLE;
    descPool = VK_NULL_HANDLE; imguiPool = VK_NULL_HANDLE;
    computeSetLayout = VK_NULL_HANDLE; fullSetLayout = VK_NULL_HANDLE;
    computePipeline = VK_NULL_HANDLE; hwPipeline = VK_NULL_HANDLE;
    computeLayout = VK_NULL_HANDLE;
    fullscreenPipeline = VK_NULL_HANDLE; fullscreenLayout = VK_NULL_HANDLE;
    render_pass = VK_NULL_HANDLE;
    swapchain = VK_NULL_HANDLE;
    pool = VK_NULL_HANDLE; cmd = VK_NULL_HANDLE;
    image_ready = VK_NULL_HANDLE; render_finished = VK_NULL_HANDLE;
    frame_fence = VK_NULL_HANDLE;
    tsPool = VK_NULL_HANDLE;
    device = VK_NULL_HANDLE;
    graphics_queue = VK_NULL_HANDLE; compute_queue = VK_NULL_HANDLE;
}

void VkApplication::on_window_size(GLFWwindow *win, int nw, int nh) {
    if (resize_guard || nw <= 0 || nh <= 0) return;
    float dw = std::fabs(nw - (float)win_w);
    float dh = std::fabs(nh - (float)win_h);
    resize_guard = true;
    if (dh > dw) {
        // Vertical drag drives: lock the height, follow with width.
        int nw2 = (int)std::lround(nh * aspect);
        win_w = nw2;
        win_h = nh;
        if (nw2 != nw) glfwSetWindowSize(win, nw2, nh);  // re-fire, guard blocks
    } else {
        // Horizontal drag drives: lock the width, follow with height.
        int nh2 = (int)std::lround(nw / aspect);
        win_w = nw;
        win_h = nh2;
        if (nh2 != nh) glfwSetWindowSize(win, nw, nh2);  // re-fire, guard blocks
    }
    resize_guard = false;
}

void VkApplication::recreate_swapchain() {
    vkDeviceWaitIdle(device);
    if (swapchain) {
        for (auto v : swap_views) vkDestroyImageView(device, v, nullptr);
        for (auto f : framebuffers) vkDestroyFramebuffer(device, f, nullptr);
        vkDestroySwapchainKHR(device, swapchain, nullptr);
        if (render_pass) vkDestroyRenderPass(device, render_pass, nullptr);
    }
    swap_views.clear();
    framebuffers.clear();

    swapchain_format = pick_format(phys_dev, surface).format;
    swap_extent = pick_extent(phys_dev, surface, win_w, win_h);

    VkSwapchainCreateInfoKHR ci = {};
    ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci.surface = surface;
    ci.minImageCount = 3;
    ci.imageFormat = swapchain_format;
    ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = swap_extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    ci.clipped = VK_TRUE;
    CHECK_VK(vkCreateSwapchainKHR(device, &ci, nullptr, &swapchain));

    uint32_t n = 0;
    vkGetSwapchainImagesKHR(device, swapchain, &n, nullptr);
    swap_images.resize(n);
    vkGetSwapchainImagesKHR(device, swapchain, &n, swap_images.data());

    for (auto img : swap_images) {
        VkImageViewCreateInfo v = {};
        v.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        v.image = img;
        v.viewType = VK_IMAGE_VIEW_TYPE_2D;
        v.format = swapchain_format;
        v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view;
        vkCreateImageView(device, &v, nullptr, &view);
        swap_views.push_back(view);
    }

    create_render_pass();
    create_framebuffers();
}

void VkApplication::create_render_pass() {
    VkAttachmentDescription att = {};
    att.format = swapchain_format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference ref = {};
    ref.attachment = 0;
    ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription sub = {};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;

    VkSubpassDependency dep = {};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rp = {};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp.attachmentCount = 1;
    rp.pAttachments = &att;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    rp.dependencyCount = 1;
    rp.pDependencies = &dep;
    CHECK_VK(vkCreateRenderPass(device, &rp, nullptr, &render_pass));
}

void VkApplication::create_framebuffers() {
    for (auto view : swap_views) {
        VkFramebufferCreateInfo fi = {};
        fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fi.renderPass = render_pass;
        fi.attachmentCount = 1;
        fi.pAttachments = &view;
        fi.width = swap_extent.width;
        fi.height = swap_extent.height;
        fi.layers = 1;
        VkFramebuffer fb;
        CHECK_VK(vkCreateFramebuffer(device, &fi, nullptr, &fb));
        framebuffers.push_back(fb);
    }
}

// ---------------------------------------------------------------------------
//  RT image + buffers + descriptors
// ---------------------------------------------------------------------------
void VkApplication::create_descriptors() {
    // --- layout: compute uses set 0: [0]=storage img, [1]=ubo,
    //     (+[2]=TLAS, [3]=vert data when hardware ray tracing is available;
    //      the software shader ignores the extra bindings).
    VkDescriptorSetLayoutBinding cbs[4] = {};
    cbs[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    cbs[1] = {1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    uint32_t ncb = 2;
    if (hw_available) {
        cbs[2] = {2, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        cbs[3] = {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                  VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        ncb = 4;
    }
    VkDescriptorSetLayoutCreateInfo cli = {};
    cli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    cli.bindingCount = ncb;
    cli.pBindings = cbs;
    CHECK_VK(vkCreateDescriptorSetLayout(device, &cli, nullptr, &computeSetLayout));

    VkDescriptorSetLayoutBinding fbs = {
        0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
        VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo fli = {};
    fli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    fli.bindingCount = 1;
    fli.pBindings = &fbs;
    CHECK_VK(vkCreateDescriptorSetLayout(device, &fli, nullptr, &fullSetLayout));

    // --- pool
    VkDescriptorPoolSize poolSizes[] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
    };
    VkDescriptorPoolCreateInfo pci = {};
    pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pci.maxSets = 2;
    pci.poolSizeCount = hw_available ? 5 : 4;
    pci.pPoolSizes = poolSizes;
    CHECK_VK(vkCreateDescriptorPool(device, &pci, nullptr, &descPool));

    // ImGui descriptor pool (separate, bigger)
    {
        VkDescriptorPoolSize sizes[] = {
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2},
        };
        VkDescriptorPoolCreateInfo ipi = {};
        ipi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        ipi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        ipi.maxSets = 32;
        ipi.poolSizeCount = 4;
        ipi.pPoolSizes = sizes;
        CHECK_VK(vkCreateDescriptorPool(device, &ipi, nullptr, &imguiPool));
    }

    VkDescriptorSetAllocateInfo sai = {};
    sai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    sai.descriptorPool = descPool;
    sai.descriptorSetCount = 1;
    sai.pSetLayouts = &computeSetLayout;
    CHECK_VK(vkAllocateDescriptorSets(device, &sai, &computeDesc));
    sai.pSetLayouts = &fullSetLayout;
    CHECK_VK(vkAllocateDescriptorSets(device, &sai, &fullDesc));

    // --- uniform buffer (104 floats). std140 float array stride = 16B, so
    //     the buffer stores each param in its own 16-byte slot.
    uniformBuf = create_buffer(device, phys_dev, sizeof(float) * 104 * 4,
                               VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                               &uniformMem);

    // --- RT storage image + stack buffers + descriptor writes (sized by the
    //     current rt_w/rt_h); factored out so the render resolution can change
    //     at runtime (see set_rt_size).
    setup_rt();
}

// Create RT image and (re)write compute/fullscreen descriptor sets for the
// current rt_w x rt_h. Trace stacks now live in private shader arrays, so no
// per-pixel stack buffers are allocated here.
void VkApplication::setup_rt() {
    create_rt_image();

    // --- write compute descriptors
    VkDescriptorBufferInfo ubo = {uniformBuf, 0, sizeof(float) * 104 * 4};
    VkDescriptorImageInfo img = {VK_NULL_HANDLE, rtView, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[4] = {};
    uint32_t nwrites = 2;
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = computeDesc;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[0].pImageInfo = &img;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = computeDesc;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[1].pBufferInfo = &ubo;

    // Hardware path: binding 2 = TLAS, binding 3 = vertex data.  Writes are
    // only issued once the AS + buffers exist (setup_rt may run before the
    // first build_hw_rt).
    if (hw_built && hw_available) {
        VkWriteDescriptorSetAccelerationStructureKHR asi = {};
        asi.sType =
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
        asi.accelerationStructureCount = 1;
        asi.pAccelerationStructures = &hwTlas;
        VkDescriptorBufferInfo vbi = {hwVertBuf, 0, hwVertSize};
        writes[nwrites].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[nwrites].dstSet = computeDesc;
        writes[nwrites].dstBinding = 2;
        writes[nwrites].descriptorCount = 1;
        writes[nwrites].descriptorType =
            VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        writes[nwrites].pNext = &asi;
        ++nwrites;
        writes[nwrites].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[nwrites].dstSet = computeDesc;
        writes[nwrites].dstBinding = 3;
        writes[nwrites].descriptorCount = 1;
        writes[nwrites].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[nwrites].pBufferInfo = &vbi;
        ++nwrites;
    }
    vkUpdateDescriptorSets(device, nwrites, writes, 0, nullptr);

    // --- fullscreen descriptor (rt image as sampled)
    VkDescriptorImageInfo fim = {rtSampler, rtView,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet fw = {};
    fw.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    fw.dstSet = fullDesc;
    fw.dstBinding = 0;
    fw.descriptorCount = 1;
    fw.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    fw.pImageInfo = &fim;
    vkUpdateDescriptorSets(device, 1, &fw, 0, nullptr);
}

// Change the internal render resolution at runtime: recreate the RT storage
// image and stack buffers (sized by pixel count) and rewire descriptors.
void VkApplication::set_rt_size(int w, int h) {
    if (w == (int)rt_w && h == (int)rt_h) return;
    vkDeviceWaitIdle(device);
    destroy_rt();
    rt_w = w;
    rt_h = h;
    setup_rt();
}

void VkApplication::create_rt_image() {
    VkImageCreateInfo ii = {};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {(uint32_t)rt_w, (uint32_t)rt_h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    CHECK_VK(vkCreateImage(device, &ii, nullptr, &rtImage));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, rtImage, &req);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = find_memtype(phys_dev, req.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    CHECK_VK(vkAllocateMemory(device, &ai, nullptr, &rtImageMem));
    CHECK_VK(vkBindImageMemory(device, rtImage, rtImageMem, 0));

    VkImageViewCreateInfo vi = {};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = rtImage;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    CHECK_VK(vkCreateImageView(device, &vi, nullptr, &rtView));

    VkSamplerCreateInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = VK_FILTER_LINEAR;
    si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    CHECK_VK(vkCreateSampler(device, &si, nullptr, &rtSampler));
}

void VkApplication::destroy_rt() {
    vkDeviceWaitIdle(device);
    if (rtView) vkDestroyImageView(device, rtView, nullptr);
    if (rtSampler) vkDestroySampler(device, rtSampler, nullptr);
    if (rtImage) vkDestroyImage(device, rtImage, nullptr);
    if (rtImageMem) vkFreeMemory(device, rtImageMem, nullptr);
    rtView = VK_NULL_HANDLE;
    rtSampler = VK_NULL_HANDLE;
    rtImage = VK_NULL_HANDLE;
    rtImageMem = VK_NULL_HANDLE;
}

void VkApplication::dump_rt(const char *path, int afterFrame) {
    dumpPath = path;
    dumpAfterFrame = afterFrame;
    ensure_dump_buffer();
}

// (Re)create the host-visible buffer used to download the RT image.  Keeps it
// sized to the current rt_w*rt_h*4 so it stays valid when the internal
// resolution changes at runtime.
void VkApplication::ensure_dump_buffer() {
    VkDeviceSize need = (VkDeviceSize)rt_w * rt_h * 4;
    if (need == 0) return;
    if (dumpBuf != VK_NULL_HANDLE && dumpSize >= need) return;
    if (dumpBuf) vkDestroyBuffer(device, dumpBuf, nullptr);
    if (dumpMem) vkFreeMemory(device, dumpMem, nullptr);
    dumpBuf = VK_NULL_HANDLE;
    dumpMem = VK_NULL_HANDLE;
    VkBufferCreateInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = need;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    CHECK_VK(vkCreateBuffer(device, &bi, nullptr, &dumpBuf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, dumpBuf, &req);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = find_memtype(phys_dev, req.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK_VK(vkAllocateMemory(device, &ai, nullptr, &dumpMem));
    CHECK_VK(vkBindBufferMemory(device, dumpBuf, dumpMem, 0));
    dumpSize = need;
}

void VkApplication::do_dump() {
    if (dumpAfterFrame < 0 || dumpAfterFrame != frames_done) return;
    vkDeviceWaitIdle(device);

    VkCommandBuffer cb = begin_temp_cmd();
    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.image = rtImage;
    b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy region = {};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {rt_w, rt_h, 1};
    vkCmdCopyImageToBuffer(cb, rtImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dumpBuf, 1, &region);
    end_temp_cmd(cb);

    void *mapped = nullptr;
    vkMapMemory(device, dumpMem, 0, (VkDeviceSize)rt_w * rt_h * 4, 0, &mapped);
    unsigned char *p = (unsigned char *)mapped;
    FILE *f = fopen(dumpPath, "wb");
    if (f) {
        fprintf(f, "P6\n%d %d\n255\n", (int)rt_w, (int)rt_h);
        for (uint32_t y = 0; y < rt_h; y++) {
            for (uint32_t x = 0; x < rt_w; x++) {
                unsigned char *q = p + (y * rt_w + x) * 4;
                unsigned char rgb[3] = {q[0], q[1], q[2]};
                fwrite(rgb, 1, 3, f);
            }
        }
        fclose(f);
    }
    vkUnmapMemory(device, dumpMem);
    dumpAfterFrame = -1;
}

// Save the current RT image as a 24-bit BMP (Windows-native, no deps).  Uses
// the same host-visible dump buffer; the image is in SHADER_READ_ONLY layout
// when the app is idle between frames, so the transfer copy is safe here.
void VkApplication::save_screenshot(const char *path) {
    if (!rtImage || !rt_w || !rt_h) return;
    vkDeviceWaitIdle(device);
    ensure_dump_buffer();
    if (dumpBuf == VK_NULL_HANDLE) return;

    VkCommandBuffer cb = begin_temp_cmd();
    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.image = rtImage;
    b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy region = {};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {rt_w, rt_h, 1};
    vkCmdCopyImageToBuffer(cb, rtImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dumpBuf, 1, &region);
    // restore layout for the next frame's blit/sampling
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    end_temp_cmd(cb);

    void *mapped = nullptr;
    vkMapMemory(device, dumpMem, 0, (VkDeviceSize)rt_w * rt_h * 4, 0, &mapped);
    const unsigned char *p = (const unsigned char *)mapped;

    int rowSize = ((int)rt_w * 3 + 3) & ~3;   // BMP rows are 4-byte aligned
    size_t dataSize = (size_t)rowSize * rt_h;
    size_t fileSize = 54 + dataSize;
    std::vector<unsigned char> bmp(fileSize, 0);

    bmp[0] = 'B'; bmp[1] = 'M';
    bmp[2] = (unsigned char)(fileSize & 0xFF); bmp[3] = (unsigned char)((fileSize >> 8) & 0xFF);
    bmp[4] = (unsigned char)((fileSize >> 16) & 0xFF); bmp[5] = (unsigned char)((fileSize >> 24) & 0xFF);
    bmp[10] = 54;                 // pixel data offset
    bmp[14] = 40;                 // BITMAPINFOHEADER size
    int w = (int)rt_w, h = (int)rt_h;
    bmp[18] = (unsigned char)(w & 0xFF); bmp[19] = (unsigned char)((w >> 8) & 0xFF);
    bmp[20] = (unsigned char)((w >> 16) & 0xFF); bmp[21] = (unsigned char)((w >> 24) & 0xFF);
    bmp[22] = (unsigned char)(h & 0xFF); bmp[23] = (unsigned char)((h >> 8) & 0xFF);
    bmp[24] = (unsigned char)((h >> 16) & 0xFF); bmp[25] = (unsigned char)((h >> 24) & 0xFF);
    bmp[26] = 1;  bmp[28] = 24;  // planes, bpp
    bmp[34] = (unsigned char)(dataSize & 0xFF); bmp[35] = (unsigned char)((dataSize >> 8) & 0xFF);
    bmp[36] = (unsigned char)((dataSize >> 16) & 0xFF); bmp[37] = (unsigned char)((dataSize >> 24) & 0xFF);

    // BMP stores rows bottom-up, BGR, each row padded to 4 bytes.
    size_t out = 54;
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) {
            const unsigned char *q = p + ((size_t)y * w + x) * 4;
            bmp[out++] = q[2];    // B
            bmp[out++] = q[1];    // G
            bmp[out++] = q[0];    // R
        }
        for (int padN = w * 3; padN < rowSize; padN++) bmp[out++] = 0;
    }

    vkUnmapMemory(device, dumpMem);

    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(bmp.data(), 1, bmp.size(), f);
        fclose(f);
    }
}

// ---------------------------------------------------------------------------
//  Pipelines
// ---------------------------------------------------------------------------
void VkApplication::create_pipelines() {
    // Compute pipeline
    {
        VkShaderModule sm = load_shader(device, "shaders/rt_render.comp.spv");
        VkPipelineShaderStageCreateInfo ss = {};
        ss.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ss.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ss.module = sm;
        ss.pName = "main";
        VkPipelineLayoutCreateInfo pli = {};
        pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &computeSetLayout;
        CHECK_VK(vkCreatePipelineLayout(device, &pli, nullptr, &computeLayout));
        VkComputePipelineCreateInfo cpi = {};
        cpi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpi.stage = ss;
        cpi.layout = computeLayout;
        CHECK_VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpi, nullptr,
                                          &computePipeline));
        vkDestroyShaderModule(device, sm, nullptr);
    }

    // Hardware ray tracing compute pipeline (same set layout: the software
    // shader simply never touches bindings 2/3).
    if (hw_available) {
        VkShaderModule sm = load_shader(device, "shaders/rt_render_hw.comp.spv");
        VkPipelineShaderStageCreateInfo ss = {};
        ss.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ss.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ss.module = sm;
        ss.pName = "main";
        VkComputePipelineCreateInfo cpi = {};
        cpi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpi.stage = ss;
        cpi.layout = computeLayout;
        CHECK_VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpi, nullptr,
                                          &hwPipeline));
        vkDestroyShaderModule(device, sm, nullptr);
    }

    // Fullscreen graphics pipeline
    {
        VkShaderModule vs = load_shader(device, "shaders/screen.vert.spv");
        VkShaderModule fs = load_shader(device, "shaders/screen.frag.spv");
        VkPipelineShaderStageCreateInfo stages[2] = {};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vs;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fs;
        stages[1].pName = "main";

        VkPipelineLayoutCreateInfo pli = {};
        pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &fullSetLayout;
        CHECK_VK(vkCreatePipelineLayout(device, &pli, nullptr, &fullscreenLayout));

        VkPipelineVertexInputStateCreateInfo vi = {};
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VkPipelineInputAssemblyStateCreateInfo ia = {};
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp = {};
        vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1;
        vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs = {};
        rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms = {};
        ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState cba = {};
        cba.colorWriteMask = 0xF;
        cba.blendEnable = VK_FALSE;
        VkPipelineColorBlendStateCreateInfo cb = {};
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1;
        cb.pAttachments = &cba;
        VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dy = {};
        dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;

        VkGraphicsPipelineCreateInfo gpi = {};
        gpi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        gpi.stageCount = 2;
        gpi.pStages = stages;
        gpi.pVertexInputState = &vi;
        gpi.pInputAssemblyState = &ia;
        gpi.pViewportState = &vp;
        gpi.pRasterizationState = &rs;
        gpi.pMultisampleState = &ms;
        gpi.pColorBlendState = &cb;
        gpi.pDynamicState = &dy;
        gpi.layout = fullscreenLayout;
        gpi.renderPass = render_pass;
        CHECK_VK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi,
                                           nullptr, &fullscreenPipeline));
        vkDestroyShaderModule(device, vs, nullptr);
        vkDestroyShaderModule(device, fs, nullptr);
    }
}

// ---------------------------------------------------------------------------
//  Hardware ray tracing: vertex data + BLAS/TLAS
// ---------------------------------------------------------------------------
// Vertex layout shared with rt_render.comp (-DHW_RT): per vertex 8 floats =
// [pos.xyz, pad, nrm.xyz, pad] = two vec4 → each triangle = 6 vec4 = 96 bytes.
//   dat[prim*6+0] = v0.pos, [prim*6+1] = v0.nrm, [+2]=v1.pos, [+3]=v1.nrm,
//   [+4]=v2.pos, [+5]=v2.nrm
// The BLAS re-reads the same buffer: vertexStride 32B, R32G32B32_SFLOAT at
// offset 0 (= position), non-indexed, 3 consecutive vertices per triangle.

// Push one triangle (3 x pos+nrm = float[6] each) into vout as 24 floats.
static void emit_tri(std::vector<float> &out, const float A[6],
                     const float B[6], const float C[6]) {
    for (int i = 0; i < 4; ++i) out.push_back(i < 3 ? A[i] : 0.0f);
    for (int i = 0; i < 4; ++i) out.push_back(i < 3 ? A[3 + i] : 0.0f);
    for (int i = 0; i < 4; ++i) out.push_back(i < 3 ? B[i] : 0.0f);
    for (int i = 0; i < 4; ++i) out.push_back(i < 3 ? B[3 + i] : 0.0f);
    for (int i = 0; i < 4; ++i) out.push_back(i < 3 ? C[i] : 0.0f);
    for (int i = 0; i < 4; ++i) out.push_back(i < 3 ? C[3 + i] : 0.0f);
}

// Tessellate the main object to match the analytic intersect_* routines.
// otype u[48]: <0.5 sphere(r=u[52]), <1.5 cube(s=u[53]), <2.5 cylinder
// (r=u[54],h=u[55]), else diamond (fixed, half_size=1).
// Returns number of triangles.
static int make_main_object(std::vector<float> &out, const float u[104]) {
    out.clear();
    float otype = u[48];
    if (otype < 0.5f) {
        // UV sphere, radius u[52].  Normals radial (matches analytic).
        float r = u[52];
        const int S = 48, T = 32;
        for (int tj = 0; tj < T; ++tj) {
            float th0 = (float)tj / T * 3.14159265f;
            float th1 = (float)(tj + 1) / T * 3.14159265f;
            for (int si = 0; si < S; ++si) {
                float ph0 = (float)si / S * 6.28318530f;
                float ph1 = (float)(si + 1) / S * 6.28318530f;
                auto V = [&](float th, float ph) {
                    float st = std::sin(th), ct = std::cos(th);
                    float sp = std::sin(ph), cp = std::cos(ph);
                    float x = r * st * cp, y = r * ct, z = r * st * sp;
                    return std::array<float, 6>{x, y, z, x / r, y / r, z / r};
                };
                auto a = V(th0, ph0), b = V(th0, ph1);
                auto c = V(th1, ph0), d = V(th1, ph1);
                emit_tri(out, a.data(), b.data(), c.data());
                emit_tri(out, b.data(), d.data(), c.data());
            }
        }
    } else if (otype < 1.5f) {
        // Cube, size u[53]: flat per-face normals (matches the epsilon slab).
        float h = u[53] / 2.0f;
        auto quad = [&](float nx, float ny, float nz,
                        float ax, float ay, float az,
                        float bx, float by, float bz,
                        float cx, float cy, float cz,
                        float dx, float dy, float dz) {
            float nrm[3] = {nx, ny, nz};
            float A[6] = {ax, ay, az, nx, ny, nz};
            float B[6] = {bx, by, bz, nx, ny, nz};
            float C[6] = {cx, cy, cz, nx, ny, nz};
            float D[6] = {dx, dy, dz, nx, ny, nz};
            (void)nrm;
            emit_tri(out, A, B, C);
            emit_tri(out, A, C, D);
        };
        quad( 1,0,0,  h,-h, h,  h,-h,-h,  h, h,-h,  h, h, h);
        quad(-1,0,0,  -h,-h,-h,  -h,-h, h,  -h, h, h,  -h, h,-h);
        quad(0, 1,0,  -h, h,-h,  h, h,-h,  h, h, h,  -h, h, h);
        quad(0,-1,0,  h,-h,-h,  -h,-h,-h,  -h,-h, h,  h,-h, h);
        quad(0,0, 1,  h,-h, h,  -h,-h, h,  -h, h, h,  h, h, h);
        quad(0,0,-1,  -h,-h,-h,  h,-h,-h,  h, h,-h,  -h, h,-h);
    } else if (otype < 2.5f) {
        // Cylinder r=u[54] h=u[55]: side (radial nrm) + top/bottom disk (+/-Y).
        float cr = u[54], ch = u[55];
        const int S = 64;
        float hy = ch / 2.0f;
        for (int si = 0; si < S; ++si) {
            float p0 = (float)si / S * 6.28318530f;
            float p1 = (float)(si + 1) / S * 6.28318530f;
            auto Q = [&](float ph, float y) {
                float x = cr * std::cos(ph), z = cr * std::sin(ph);
                return std::array<float, 6>{x, y, z, x / cr, 0.0f, z / cr};
            };
            auto a = Q(p0, -hy), b = Q(p1, -hy), c = Q(p0, hy), d = Q(p1, hy);
            emit_tri(out, a.data(), b.data(), c.data());
            emit_tri(out, b.data(), d.data(), c.data());
            // top cap (+Y)
            float top[6] = {0, hy, 0, 0, 1, 0};
            float t0[6] = {cr * std::cos(p0), hy, cr * std::sin(p0), 0, 1, 0};
            float t1[6] = {cr * std::cos(p1), hy, cr * std::sin(p1), 0, 1, 0};
            emit_tri(out, top, t0, t1);
            // bottom cap (-Y)
            float bot[6] = {0, -hy, 0, 0, -1, 0};
            float b0[6] = {cr * std::cos(p0), -hy, cr * std::sin(p0), 0, -1, 0};
            float b1[6] = {cr * std::cos(p1), -hy, cr * std::sin(p1), 0, -1, 0};
            emit_tri(out, bot, b1, b0);
        }
    } else {
        // Diamond: exactly the 8 analytic triangles (intersect_diamond).
        const float h = 1.0f;
        auto vt = [](float x, float y, float z) {
            return std::array<float, 3>{x, y, z};
        };
        auto t0 = vt(0, h, 0), b0 = vt(0, -h, 0);
        auto e1 = vt(h, 0, 0), e2 = vt(0, 0, h), e3 = vt(-h, 0, 0), e4 = vt(0, 0, -h);
        auto face = [&](std::array<float, 3> a, std::array<float, 3> b,
                        std::array<float, 3> c) {
            float ux = b[0]-a[0], uy = b[1]-a[1], uz = b[2]-a[2];
            float vx = c[0]-a[0], vy = c[1]-a[1], vz = c[2]-a[2];
            float nx = uy*vz - uz*vy, ny = uz*vx - ux*vz, nz = ux*vy - uy*vx;
            float l = std::sqrt(nx*nx + ny*ny + nz*nz) + 1e-9f;
            nx /= l; ny /= l; nz /= l;
            float A[6] = {a[0], a[1], a[2], nx, ny, nz};
            float B[6] = {b[0], b[1], b[2], nx, ny, nz};
            float C[6] = {c[0], c[1], c[2], nx, ny, nz};
            emit_tri(out, A, B, C);
        };
        face(b0, e1, e2); face(b0, e2, e3); face(b0, e3, e4); face(b0, e4, e1);
        face(t0, e1, e2); face(t0, e2, e3); face(t0, e3, e4); face(t0, e4, e1);
        (void)t0; (void)b0; (void)e1; (void)e2; (void)e3; (void)e4;
    }
    return (int)(out.size() / 24);
}

// Ground quad: the analytic ground is the infinite plane y=-2; a large quad
// is an invisible approximation for any finite camera.  Returns triangle count.
static int make_ground(std::vector<float> &out) {
    out.clear();
    const float S = 300.0f, y = -2.0f;
    float a[6] = {-S, y, -S, 0, 1, 0};
    float b[6] = { S, y, -S, 0, 1, 0};
    float c[6] = { S, y,  S, 0, 1, 0};
    float d[6] = {-S, y,  S, 0, 1, 0};
    emit_tri(out, a, b, c);
    emit_tri(out, a, c, d);
    return 2;
}

// Create one bottom-level AS over a range of the shared vertex buffer
// (vaddr = device address of hwVertBuf, firstByte = offset within it).
static void create_blas(VkApplication &app, VkDeviceAddress vaddr,
                        VkDeviceSize firstByte, uint32_t nTris,
                        VkDeviceAddress scratchAddr,
                        VkBuffer *bufOut, VkDeviceMemory *memOut,
                        VkAccelerationStructureKHR *asOut,
                        VkDeviceAddress *addrOut) {
    VkDevice dev = app.device;
    VkAccelerationStructureGeometryKHR geom = {};
    geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    geom.geometry.triangles.sType =
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    geom.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    geom.geometry.triangles.vertexData.deviceAddress = vaddr + firstByte;
    geom.geometry.triangles.vertexStride = 32;
    geom.geometry.triangles.maxVertex = nTris * 3 - 1;
    geom.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;

    VkAccelerationStructureBuildGeometryInfoKHR bgi = {};
    bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    bgi.geometryCount = 1;
    bgi.pGeometries = &geom;
    bgi.scratchData.deviceAddress = scratchAddr;

    uint32_t ncount = nTris;
    VkAccelerationStructureBuildSizesInfoKHR sizes = {};
    sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    app.pfnGetBuildSizes(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                         &bgi, &ncount, &sizes);
    if (sizes.buildScratchSize > app.hwScratchSize) {
        fprintf(stderr, "[hw-rt] ERROR: scratch too small\n");
        std::exit(1);
    }

    *bufOut = create_buffer(
        dev, app.phys_dev, sizes.accelerationStructureSize,
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, memOut);
    VkAccelerationStructureCreateInfoKHR aci = {};
    aci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    aci.buffer = *bufOut;
    aci.size = sizes.accelerationStructureSize;
    aci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    CHECK_VK(app.pfnCreateAS(dev, &aci, nullptr, asOut));

    VkAccelerationStructureDeviceAddressInfoKHR dai = {};
    dai.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    dai.accelerationStructure = *asOut;
    *addrOut = app.pfnGetASAddr(dev, &dai);

    VkCommandBuffer cb = app.begin_temp_cmd();
    VkAccelerationStructureBuildRangeInfoKHR range = {};
    range.primitiveCount = nTris;
    range.primitiveOffset = 0;
    range.firstVertex = 0;
    range.transformOffset = 0;
    const VkAccelerationStructureBuildRangeInfoKHR *prange = &range;
    VkAccelerationStructureBuildGeometryInfoKHR bgb = bgi;
    bgb.dstAccelerationStructure = *asOut;
    app.pfnCmdBuildAS(cb, 1, &bgb, &prange);
    app.end_temp_cmd(cb);
}

// (Re)build the whole hardware path from the current scene parameters:
//   shared vertex buffer (binding 3) → main BLAS + ground BLAS → TLAS.
void VkApplication::build_hw_rt() {
    vkDeviceWaitIdle(device);
    destroy_hw_rt();

    extern AppState g_state;
    // The compute params may not have been copied into uniformData yet, so
    // read straight from the state mirror main() keeps in sync.
    float par[104];
    for (int i = 0; i < 104; ++i) par[i] = g_state.params[i];

    std::vector<float> mainV, groundV;
    hw_main_prims = make_main_object(mainV, par);
    int gprims = make_ground(groundV);
    hw_prim_count = hw_main_prims + gprims;

    // Combined buffer: main triangles then ground triangles (both BLASes read
    // the SAME buffer at different offsets; binding 3 exposes all of it).
    std::vector<float> all;
    all.insert(all.end(), mainV.begin(), mainV.end());
    all.insert(all.end(), groundV.begin(), groundV.end());
    hwVertSize = (VkDeviceSize)all.size() * sizeof(float);
    VkDeviceMemory vmem;
    hwVertBuf = create_buffer(
        device, phys_dev, hwVertSize,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &vmem);
    hwVertMem = vmem;
    void *ptr;
    vkMapMemory(device, hwVertMem, 0, hwVertSize, 0, &ptr);
    std::memcpy(ptr, all.data(), (size_t)hwVertSize);
    vkUnmapMemory(device, hwVertMem);

    VkBufferDeviceAddressInfo bai = {};
    bai.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    bai.buffer = hwVertBuf;
    VkDeviceAddress vaddr = pfnGetBufferDeviceAddress(device, &bai);

    // One scratch buffer shared by every build.  The sphere (48x32) is the
    // largest BLAS here; 4 MB is far more than enough, so size it up front.
    hwScratchSize = 4ull * 1024 * 1024;
    hwScratch = create_buffer(
        device, phys_dev, hwScratchSize,
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &hwScratchMem);
    VkBufferDeviceAddressInfo sbi = {};
    sbi.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    sbi.buffer = hwScratch;
    VkDeviceAddress saddr = pfnGetBufferDeviceAddress(device, &sbi);

    // Main BLAS (from triangle 0) and ground BLAS (right after main).
    VkDeviceAddress mainAddr, groundAddr;
    create_blas(*this, vaddr, 0, (uint32_t)hw_main_prims, saddr,
                &hwBlaBuf, &hwBlaMem, &hwBla, &mainAddr);
    create_blas(*this, vaddr, (VkDeviceSize)hw_main_prims * 96, (uint32_t)gprims,
                saddr, &hwBlaGroundBuf, &hwBlaGroundMem, &hwBlaGround, &groundAddr);

    // Instance buffer (2 instances: 0 = main, 1 = ground), then the TLAS.
    {
        const uint32_t ninst = 2;
        VkDeviceSize isize = ninst * sizeof(VkAccelerationStructureInstanceKHR);
        hwInstBuf = create_buffer(
            device, phys_dev, isize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &hwInstMem);
        void *ip;
        vkMapMemory(device, hwInstMem, 0, isize, 0, &ip);
        std::memset(ip, 0, (size_t)isize);
        auto *inst = (VkAccelerationStructureInstanceKHR *)ip;
        for (uint32_t k = 0; k < ninst; ++k) {
            inst[k].transform.matrix[0][0] = 1.0f;
            inst[k].transform.matrix[1][1] = 1.0f;
            inst[k].transform.matrix[2][2] = 1.0f;
            inst[k].instanceCustomIndex = k;   // 0 = MAIN_INSTANCE, 1 = GROUND
            inst[k].mask = 0xFF;
            inst[k].instanceShaderBindingTableRecordOffset = 0;
            inst[k].flags = 0;
            inst[k].accelerationStructureReference =
                (k == 0) ? mainAddr : groundAddr;
        }
        vkUnmapMemory(device, hwInstMem);

        VkBufferDeviceAddressInfo ibi = {};
        ibi.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        ibi.buffer = hwInstBuf;
        VkDeviceAddress iaddr = pfnGetBufferDeviceAddress(device, &ibi);

        VkAccelerationStructureGeometryKHR ig = {};
        ig.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        ig.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        ig.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        ig.geometry.instances.sType =
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        ig.geometry.instances.arrayOfPointers = VK_FALSE;
        ig.geometry.instances.data.deviceAddress = iaddr;

        VkAccelerationStructureBuildGeometryInfoKHR tgi = {};
        tgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        tgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        tgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        tgi.geometryCount = 1;
        tgi.pGeometries = &ig;
        tgi.scratchData.deviceAddress = saddr;

        uint32_t ict = ninst;
        VkAccelerationStructureBuildSizesInfoKHR ts = {};
        ts.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        pfnGetBuildSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                         &tgi, &ict, &ts);
        if (ts.buildScratchSize > hwScratchSize) {
            fprintf(stderr, "[hw-rt] ERROR: scratch too small\n");
            std::exit(1);
        }

        hwTlasBuf = create_buffer(
            device, phys_dev, ts.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &hwTlasMem);
        VkAccelerationStructureCreateInfoKHR taci = {};
        taci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        taci.buffer = hwTlasBuf;
        taci.size = ts.accelerationStructureSize;
        taci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        CHECK_VK(pfnCreateAS(device, &taci, nullptr, &hwTlas));

        VkCommandBuffer cb = begin_temp_cmd();
        VkAccelerationStructureBuildRangeInfoKHR range = {};
        range.primitiveCount = ninst;
        range.primitiveOffset = 0;
        range.firstVertex = 0;
        range.transformOffset = 0;
        const VkAccelerationStructureBuildRangeInfoKHR *prange = &range;
        tgi.dstAccelerationStructure = hwTlas;
        pfnCmdBuildAS(cb, 1, &tgi, &prange);
        end_temp_cmd(cb);
    }

    // Remember the geometry signature so frame() can rebuild when it changes.
    hw_geom_sig[0] = (uint32_t)(par[48] * 1000.0f);
    hw_geom_sig[1] = (uint32_t)(par[52] * 1000.0f);
    hw_geom_sig[2] = (uint32_t)(par[53] * 1000.0f);
    hw_geom_sig[3] = (uint32_t)(par[54] * 1000.0f);
    hw_geom_sig[4] = (uint32_t)(par[55] * 1000.0f);
    hw_built = true;
    upload_descriptors_hw();
    fprintf(stderr, "[hw-rt] built: main=%d tris, ground=%d tris\n",
            hw_main_prims, gprims);
}

void VkApplication::destroy_hw_rt() {
    if (!device) return;
    vkDeviceWaitIdle(device);
    if (hwTlas) pfnDestroyAS(device, hwTlas, nullptr);
    if (hwBla) pfnDestroyAS(device, hwBla, nullptr);
    if (hwBlaGround) pfnDestroyAS(device, hwBlaGround, nullptr);
    if (hwTlasBuf) vkDestroyBuffer(device, hwTlasBuf, nullptr);
    if (hwTlasMem) vkFreeMemory(device, hwTlasMem, nullptr);
    if (hwBlaBuf) vkDestroyBuffer(device, hwBlaBuf, nullptr);
    if (hwBlaMem) vkFreeMemory(device, hwBlaMem, nullptr);
    if (hwBlaGroundBuf) vkDestroyBuffer(device, hwBlaGroundBuf, nullptr);
    if (hwBlaGroundMem) vkFreeMemory(device, hwBlaGroundMem, nullptr);
    if (hwInstBuf) vkDestroyBuffer(device, hwInstBuf, nullptr);
    if (hwInstMem) vkFreeMemory(device, hwInstMem, nullptr);
    if (hwScratch) vkDestroyBuffer(device, hwScratch, nullptr);
    if (hwScratchMem) vkFreeMemory(device, hwScratchMem, nullptr);
    if (hwVertBuf) vkDestroyBuffer(device, hwVertBuf, nullptr);
    if (hwVertMem) vkFreeMemory(device, hwVertMem, nullptr);
    hwTlas = hwBla = hwBlaGround = VK_NULL_HANDLE;
    hwTlasBuf = hwBlaBuf = hwBlaGroundBuf = VK_NULL_HANDLE;
    hwTlasMem = hwBlaMem = hwBlaGroundMem = VK_NULL_HANDLE;
    hwInstBuf = hwScratch = hwVertBuf = VK_NULL_HANDLE;
    hwInstMem = hwScratchMem = hwVertMem = VK_NULL_HANDLE;
    hwVertSize = 0;
    hwScratchSize = 0;
    hw_built = false;
}

// Rewrite the compute descriptor bindings 2 (TLAS) + 3 (vertex buffer).
void VkApplication::upload_descriptors_hw() {
    if (!hw_available || !hw_built) return;

    VkWriteDescriptorSetAccelerationStructureKHR asi = {};
    asi.sType =
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
    asi.accelerationStructureCount = 1;
    asi.pAccelerationStructures = &hwTlas;
    VkDescriptorBufferInfo vbi = {hwVertBuf, 0, hwVertSize};
    VkWriteDescriptorSet writes[2] = {};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = computeDesc;
    writes[0].dstBinding = 2;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    writes[0].pNext = &asi;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = computeDesc;
    writes[1].dstBinding = 3;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &vbi;
    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
}
void VkApplication::init_imgui() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui::StyleColorsDark();
    imgui_init_style(22.0f);

    ImGui_ImplGlfw_InitForVulkan(window, true);

    ImGui_ImplVulkan_InitInfo info = {};
    info.Instance = instance;
    info.PhysicalDevice = phys_dev;
    info.Device = device;
    info.QueueFamily = graphics_family;
    info.Queue = graphics_queue;
    info.DescriptorPool = imguiPool;
    info.Subpass = 0;
    info.MinImageCount = 2;
    info.ImageCount = (int)swap_images.size();
    info.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    info.CheckVkResultFn = check_vk_result;
    info.RenderPass = render_pass;
    ImGui_ImplVulkan_Init(&info);

    // Build font atlas
    VkCommandBuffer tmp = begin_temp_cmd();
    ImGui_ImplVulkan_CreateFontsTexture();
    end_temp_cmd(tmp);
}

VkCommandBuffer VkApplication::begin_temp_cmd() {
    VkCommandBufferAllocateInfo abi = {};
    abi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    abi.commandPool = pool;
    abi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    abi.commandBufferCount = 1;
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(device, &abi, &cb);
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    return cb;
}

void VkApplication::end_temp_cmd(VkCommandBuffer cb) {
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    vkQueueSubmit(graphics_queue, 1, &si, VK_NULL_HANDLE);
    vkDeviceWaitIdle(device);
    vkFreeCommandBuffers(device, pool, 1, &cb);
}

void VkApplication::destroy_imgui() {
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
}

// ---------------------------------------------------------------------------
//  Frame
// ---------------------------------------------------------------------------
bool VkApplication::frame() {
    extern AppState g_state;
    auto f0 = std::chrono::steady_clock::now();
    glfwPollEvents();
    g_state.pollMs = std::chrono::duration<float>(
        std::chrono::steady_clock::now() - f0).count() * 1000.0f;
    if (g_state.pollMs > g_maxPoll) g_maxPoll = g_state.pollMs;
    if (g_state.pollMs > 20.0f)
        fprintf(stderr, "[poll] t=%.3f poll=%.1fms\n", wall_now(), g_state.pollMs);
    if (glfwWindowShouldClose(window)) return false;

    frames_done++;
    if (dumpAfterFrame >= 0 && dumpAfterFrame == frames_done) do_dump();

    // Decide before ImGui: this snapshot reflects events from glfwPollEvents()
    // plus any request left by the panel last frame.  Consume it here so the
    // panel can set a fresh request for the *next* frame (which main will
    // rebuild uniforms for) without a stale-parameter render this frame.
    bool render = g_state.needsRender;
    g_state.needsRender = false;
    g_state.lastRender = render;

    // ---- ImGui frame (panel builds UI, may set needsRender) ----
    if (on_imgui) {
        auto i0 = std::chrono::steady_clock::now();
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        on_imgui(g_state);
        ImGui::Render();
        g_state.imguiMs = std::chrono::duration<float>(
            std::chrono::steady_clock::now() - i0).count() * 1000.0f;
        if (g_state.imguiMs > g_maxImgui) g_maxImgui = g_state.imguiMs;
    }

    // ---- GPU change requested by the panel: relaunch the app. Rebuilding the
    //      GPU mid-frame is unreliable on some drivers (window goes "not
    //      responding"), so signal main() to tear down and re-init; the new
    //      device is then chosen during a clean startup.
    if (g_state.gpu_switch_req >= 0) {
        g_state.gpu_index = g_state.gpu_switch_req;
        g_state.gpu_switch_req = -2;
        g_state.gpu_restart = true;
        return false;
    }
    // Re-apply auto policy (prefer discrete) on a clean relaunch.
    if (g_state.gpu_switch_req == -1) {
        g_state.gpu_index = -1;
        g_state.gpu_switch_req = -2;
        g_state.gpu_restart = true;
        return false;
    }

    // Only re-run the path tracer when something actually changed.  Idle
    // frames just re-blit the last RT image (and ImGui), which is ~free.
    if (render) {
        // update uniform buffer (host visible, coherent); std140 float array
        // stride is 16 bytes, so spread each param into its own 16B slot.
        void *data;
        vkMapMemory(device, uniformMem, 0, sizeof(float) * 104 * 4, 0, &data);
        {
            float *dst = (float *)data;
            for (int i = 0; i < 104; i++) dst[i * 4] = uniformData[i];
        }
        vkUnmapMemory(device, uniformMem);
    }

    // Wait for the previous frame to finish, but pump the event loop while a
    // slow GPU (e.g. integrated) is still baking so the window stays alive.
    // Track how long we actually block on the GPU so main() can attribute a
    // stutter to compute cost vs. present/acquire pacing.
    {
auto w0 = std::chrono::steady_clock::now();
        VkResult wfr;
        do {
            wfr = vkWaitForFences(device, 1, &frame_fence, VK_FALSE,
                                  25ull * 1000 * 1000);
            if (wfr != VK_SUCCESS) {
                glfwPollEvents();
                if (glfwWindowShouldClose(window)) return false;
            }
        } while (wfr != VK_SUCCESS);
        vkResetFences(device, 1, &frame_fence);
        g_state.gpuWaitMs =
            std::chrono::duration<float>(std::chrono::steady_clock::now() - w0)
                .count() * 1000.0f;
        if (g_state.gpuWaitMs > 20.0f)
            fprintf(stderr, "[wait] t=%.3f wait=%.1fms\n", wall_now(),
                    g_state.gpuWaitMs);
        if (g_state.gpuWaitMs > g_maxWait) g_maxWait = g_state.gpuWaitMs;

        // Read GPU timestamps (last submitted frame).  Slots not recorded this
        // frame (no compute) may be unavailable; use PARTIAL + no WAIT so the
        // read never blocks and up-to-4 slots are fetched anyway.
        if (tsPool) {
            uint64_t ts[4] = {0, 0, 0, 0};
            VkResult qr = vkGetQueryPoolResults(
                device, tsPool, 0, 4, sizeof ts, ts, sizeof(uint64_t),
                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_PARTIAL_BIT);
            if (qr == VK_SUCCESS && ts[0] && ts[1] && ts[1] > ts[0])
                g_state.gpuDispatchMs =
                    (float)(ts[1] - ts[0]) * tsPeriodNs / 1e6f;
            if (qr == VK_SUCCESS && ts[2] && ts[3] && ts[3] > ts[2])
                g_state.gpuBlitMs = (float)(ts[3] - ts[2]) * tsPeriodNs / 1e6f;
        }
    }

    uint32_t imageIndex;
    {
        auto a0 = std::chrono::steady_clock::now();
        VkResult r = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX,
                                           image_ready, VK_NULL_HANDLE,
                                           &imageIndex);
        g_state.acquireMs =
            std::chrono::duration<float>(std::chrono::steady_clock::now() - a0)
                .count() * 1000.0f;
        if (g_state.acquireMs > g_maxAcquire) g_maxAcquire = g_state.acquireMs;
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            recreate_swapchain();
            return true;
        }
    }

    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkBeginCommandBuffer(cmd, &bi);
    if (tsPool) vkCmdResetQueryPool(cmd, tsPool, 0, 4);

    // 1. Compute: render into rtImage (skipped entirely when scene is static)
    if (render) {
        auto t0 = std::chrono::steady_clock::now();
        if (tsPool) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                        tsPool, 0);
        // Hardware path: (re)build the AS when the scene geometry changed or
        // the backend was just switched on.  geometry signature = objType +
        // sizes (u[48],u[52],u[53],u[54],u[55]).
        bool wantHW = hw_available && g_state.hwEnabled;
        if (wantHW) {
            uint32_t sig[5] = {(uint32_t)(uniformData[48] * 1000.0f),
                               (uint32_t)(uniformData[52] * 1000.0f),
                               (uint32_t)(uniformData[53] * 1000.0f),
                               (uint32_t)(uniformData[54] * 1000.0f),
                               (uint32_t)(uniformData[55] * 1000.0f)};
            bool changed = !hw_built;
            for (int i = 0; i < 5; ++i)
                if (sig[i] != hw_geom_sig[i]) changed = true;
            if (changed) {
                build_hw_rt();   // also updates hw_geom_sig + descriptors
            }
        } else if (hw_built) {
            destroy_hw_rt();
        }

        // barrier: rtImage GENERAL before compute write
        VkImageMemoryBarrier bar = {};
        bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bar.image = rtImage;
        bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &bar);

        VkPipeline draw = (wantHW && hw_built) ? hwPipeline : computePipeline;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, draw);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                computeLayout, 0, 1, &computeDesc, 0, nullptr);
        vkCmdDispatch(cmd, (rt_w + 7) / 8, (rt_h + 7) / 8, 1);
        if (tsPool) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                        tsPool, 1);

        // barrier: compute write -> shader read
        VkImageMemoryBarrier bar2 = {};
        bar2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bar2.image = rtImage;
        bar2.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        bar2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        bar2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        bar2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bar2.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &bar2);
        g_state.lastRenderMs =
            std::chrono::duration<float>(std::chrono::steady_clock::now() - t0)
                .count() * 1000.0f;
        if (g_state.lastRenderMs > g_maxRender) g_maxRender = g_state.lastRenderMs;
    }

    // 2. Fullscreen blit of rtImage
    {
        if (tsPool) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                        tsPool, 2);
        VkRenderPassBeginInfo rpbi = {};
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass = render_pass;
        rpbi.framebuffer = framebuffers[imageIndex];
        rpbi.renderArea = {{0, 0}, swap_extent};
        VkClearValue clear = {{{0.0f, 0.0f, 0.0f, 1.0f}}};
        rpbi.clearValueCount = 1;
        rpbi.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport vp = {0, 0, (float)swap_extent.width, (float)swap_extent.height, 0, 1};
        VkRect2D sc = {{0, 0}, swap_extent};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, fullscreenPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                fullscreenLayout, 0, 1, &fullDesc, 0, nullptr);
        vkCmdDraw(cmd, 3, 1, 0, 0);

        // 3. ImGui on top
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);

        vkCmdEndRenderPass(cmd);
        if (tsPool) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                        tsPool, 3);
    }

    vkEndCommandBuffer(cmd);

    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &image_ready;
    si.pWaitDstStageMask = (VkPipelineStageFlags[]){VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &render_finished;
    {
        auto s0 = std::chrono::steady_clock::now();
        vkQueueSubmit(graphics_queue, 1, &si, frame_fence);
        g_state.submitMs =
            std::chrono::duration<float>(std::chrono::steady_clock::now() - s0)
                .count() * 1000.0f;
        if (g_state.submitMs > g_maxSubmit) g_maxSubmit = g_state.submitMs;
    }

    VkPresentInfoKHR pi = {};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &render_finished;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain;
    pi.pImageIndices = &imageIndex;
    {
        auto p0 = std::chrono::steady_clock::now();
        VkResult pr = vkQueuePresentKHR(graphics_queue, &pi);
        g_state.presentMs =
            std::chrono::duration<float>(std::chrono::steady_clock::now() - p0)
                .count() * 1000.0f;
        if (g_state.presentMs > g_maxPresent) g_maxPresent = g_state.presentMs;
        if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) {
            recreate_swapchain();
        }
    }
    g_state.frameTotalMs =
        std::chrono::duration<float>(std::chrono::steady_clock::now() - f0)
            .count() * 1000.0f;
    if (g_state.frameTotalMs > 40.0f)
        fprintf(stderr, "[slow] t=%.3f total=%.0fms poll=%.0f imgui=%.0f "
                        "wait=%.0f acquire=%.0f render=%.0f submit=%.0f "
                        "present=%.0f gpu_disp=%.1f gpu_blit=%.1f\n",
                wall_now(), g_state.frameTotalMs, g_state.pollMs,
                g_state.imguiMs, g_state.gpuWaitMs, g_state.acquireMs,
                g_state.lastRenderMs, g_state.submitMs, g_state.presentMs,
                g_state.gpuDispatchMs, g_state.gpuBlitMs);
    else if (g_state.frameCounter % 10 == 0)
        fprintf(stderr, "[perf] t=%.3f total=%.1f wait=%.1f gpu_disp=%.2f "
                        "blit=%.2f render=%d\n",
                wall_now(), g_state.frameTotalMs, g_state.gpuWaitMs,
                g_state.gpuDispatchMs, g_state.gpuBlitMs, (int)render);
    hist_record();
    return true;
}

void VkApplication::shutdown() {
    vkDeviceWaitIdle(device);
    hist_dump();
    destroy_imgui();
    destroy_rt();
    if (dumpBuf) vkDestroyBuffer(device, dumpBuf, nullptr);
    if (dumpMem) vkFreeMemory(device, dumpMem, nullptr);
    if (uniformBuf) vkDestroyBuffer(device, uniformBuf, nullptr);
    if (uniformMem) vkFreeMemory(device, uniformMem, nullptr);
    if (descPool) vkDestroyDescriptorPool(device, descPool, nullptr);
    if (imguiPool) vkDestroyDescriptorPool(device, imguiPool, nullptr);
    if (computeSetLayout) vkDestroyDescriptorSetLayout(device, computeSetLayout, nullptr);
    if (fullSetLayout) vkDestroyDescriptorSetLayout(device, fullSetLayout, nullptr);
    if (computePipeline) vkDestroyPipeline(device, computePipeline, nullptr);
    if (computeLayout) vkDestroyPipelineLayout(device, computeLayout, nullptr);
    if (fullscreenPipeline) vkDestroyPipeline(device, fullscreenPipeline, nullptr);
    if (fullscreenLayout) vkDestroyPipelineLayout(device, fullscreenLayout, nullptr);
    if (render_pass) vkDestroyRenderPass(device, render_pass, nullptr);
    for (auto fb : framebuffers) vkDestroyFramebuffer(device, fb, nullptr);
    for (auto v : swap_views) vkDestroyImageView(device, v, nullptr);
    if (swapchain) vkDestroySwapchainKHR(device, swapchain, nullptr);
    if (cmd) vkFreeCommandBuffers(device, pool, 1, &cmd);
    if (pool) vkDestroyCommandPool(device, pool, nullptr);
    if (image_ready) vkDestroySemaphore(device, image_ready, nullptr);
    if (render_finished) vkDestroySemaphore(device, render_finished, nullptr);
    if (frame_fence) vkDestroyFence(device, frame_fence, nullptr);
    if (tsPool) vkDestroyQueryPool(device, tsPool, nullptr);
    if (surface) vkDestroySurfaceKHR(instance, surface, nullptr);
    if (device) vkDestroyDevice(device, nullptr);
    if (instance) vkDestroyInstance(instance, nullptr);
    if (window) glfwDestroyWindow(window);
    glfwTerminate();
}