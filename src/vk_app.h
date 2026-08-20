#pragma once
// vk_app.h - Vulkan application context (GLFW window, instance, device,
// swapchain, render pass, compute-to-present pipeline, Dear ImGui).
//
// Render loop per frame:
//   1. rt_render.comp compute shader writes scene color into a storage image
//      (RTImage) at native internal resolution (rt_w x rt_h).
//   2. A fullscreen pass blits RTImage -> swapchain image.
//   3. ImGui draws the control panel on top.
//
// The old Python version was CPU-bound because it round-tripped the frame
// through numpy each frame.  Here everything stays on the GPU, and ImGui gives
// full control over font size (fixing the "small panel text" issue).

#include <vulkan/vulkan.h>
#define GLFW_INCLUDE_VULKAN
#include <GLFW/glfw3.h>

#include <cstdint>
#include <string>
#include <vector>

struct AppState;

struct VkApplication {
    // GLFW
    GLFWwindow *window = nullptr;
    int win_w = 0;
    int win_h = 0;

    // Vulkan core
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys_dev = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue graphics_queue = VK_NULL_HANDLE;
    uint32_t graphics_family = 0;
    VkQueue compute_queue = VK_NULL_HANDLE;
    uint32_t compute_family = 0;
    VkSurfaceKHR surface = VK_NULL_HANDLE;

    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapchain_format = VK_FORMAT_UNDEFINED;
    VkExtent2D swap_extent{};
    std::vector<VkImage> swap_images;
    std::vector<VkImageView> swap_views;
    std::vector<VkFramebuffer> framebuffers;
    VkRenderPass render_pass = VK_NULL_HANDLE;

    // RT target (native internal resolution)
    uint32_t rt_w = 0, rt_h = 0;
    bool rt_changed = false;
    VkImage rtImage = VK_NULL_HANDLE;
    VkDeviceMemory rtImageMem = VK_NULL_HANDLE;
    VkImageView rtView = VK_NULL_HANDLE;
    VkSampler rtSampler = VK_NULL_HANDLE;

    // Buffers
    VkBuffer uniformBuf = VK_NULL_HANDLE;
    VkDeviceMemory uniformMem = VK_NULL_HANDLE;
    float uniformData[104];          // CPU copy; written to uniformBuf each frame

    // Descriptors
    VkDescriptorSetLayout computeSetLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout fullSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSet computeDesc = VK_NULL_HANDLE;
    VkDescriptorSet fullDesc = VK_NULL_HANDLE;
    VkDescriptorPool imguiPool = VK_NULL_HANDLE;

    // Pipelines
    VkPipelineLayout computeLayout = VK_NULL_HANDLE;
    VkPipeline computePipeline = VK_NULL_HANDLE;
    VkPipeline hwPipeline = VK_NULL_HANDLE;   // hardware-accel variant
    VkPipelineLayout fullscreenLayout = VK_NULL_HANDLE;
    VkPipeline fullscreenPipeline = VK_NULL_HANDLE;

    // --- Hardware ray tracing (VK_KHR_acceleration_structure + ray query) ---
    bool hw_available = false;  // device supports the required extensions
    bool hw_built = false;      // AS + vertex buffers are up to date
    uint32_t hw_geom_sig[5] = {0, 0, 0, 0, 0};  // object geometry signature
    VkBuffer hwVertBuf = VK_NULL_HANDLE;        // interleaved pos+normal (vec4 pairs)
    VkDeviceMemory hwVertMem = VK_NULL_HANDLE;
    VkDeviceSize hwVertSize = 0;                 // bytes
    int hw_prim_count = 0;                       // total triangles (main + ground)
    int hw_main_prims = 0;                       // triangles of the main object
    VkBuffer hwBlaBuf = VK_NULL_HANDLE;          // BLAS storage (main)
    VkDeviceMemory hwBlaMem = VK_NULL_HANDLE;
    VkAccelerationStructureKHR hwBla = VK_NULL_HANDLE;
    VkBuffer hwBlaGroundBuf = VK_NULL_HANDLE;    // BLAS storage (ground)
    VkDeviceMemory hwBlaGroundMem = VK_NULL_HANDLE;
    VkAccelerationStructureKHR hwBlaGround = VK_NULL_HANDLE;
    VkBuffer hwTlasBuf = VK_NULL_HANDLE;         // TLAS storage
    VkDeviceMemory hwTlasMem = VK_NULL_HANDLE;
    VkAccelerationStructureKHR hwTlas = VK_NULL_HANDLE;
    VkBuffer hwInstBuf = VK_NULL_HANDLE;         // instance buffer (2 entries)
    VkDeviceMemory hwInstMem = VK_NULL_HANDLE;
    VkBuffer hwScratch = VK_NULL_HANDLE;         // build scratch (host-visible)
    VkDeviceMemory hwScratchMem = VK_NULL_HANDLE;
    VkDeviceSize hwScratchSize = 0;              // scratch capacity (bytes)
    // Feature structs re-used when creating the device (enable RT features).
    VkPhysicalDeviceAccelerationStructureFeaturesKHR hw_as_feats{};
    VkPhysicalDeviceRayQueryFeaturesKHR hw_rq_feats{};
    VkPhysicalDeviceBufferDeviceAddressFeatures hw_bda_feats{};
    // Runtime-resolved entry points (extensions aren't in the core loader's
    // static exports for every driver, so resolve via vkGetDeviceProcAddr).
    PFN_vkGetBufferDeviceAddressKHR pfnGetBufferDeviceAddress = nullptr;
    PFN_vkCreateAccelerationStructureKHR pfnCreateAS = nullptr;
    PFN_vkDestroyAccelerationStructureKHR pfnDestroyAS = nullptr;
    PFN_vkGetAccelerationStructureBuildSizesKHR pfnGetBuildSizes = nullptr;
    PFN_vkCmdBuildAccelerationStructuresKHR pfnCmdBuildAS = nullptr;
    PFN_vkGetAccelerationStructureDeviceAddressKHR pfnGetASAddr = nullptr;
    void setup_hw_rt();   // probe device + resolve entry points + registers
    void build_hw_rt();   // (re)build geometry buffer + BLAS/TLAS
    void destroy_hw_rt();
    void upload_descriptors_hw();

    // Commands + sync
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkSemaphore image_ready = VK_NULL_HANDLE;
    VkSemaphore render_finished = VK_NULL_HANDLE;
    VkFence frame_fence = VK_NULL_HANDLE;

    // GPU-side timing (timestamp queries). Slots: 0=dispatch start,
    // 1=dispatch end, 2=blit start, 3=blit end.
    VkQueryPool tsPool = VK_NULL_HANDLE;
    float tsPeriodNs = 1.0f;   // ns per timestamp tick
    float gpuDispatchMs = 0.0f; // last frame's compute dispatch GPU time (ms)
    float gpuBlitMs = 0.0f;     // last frame's blit+imgui GPU time (ms)

    // Debug: one-shot RT image dump (RGBA, rt_w*rt_h*4 bytes).
    VkBuffer dumpBuf = VK_NULL_HANDLE;
    VkDeviceMemory dumpMem = VK_NULL_HANDLE;
    VkDeviceSize dumpSize = 0;   // current dump buffer capacity (bytes)
    int dumpAfterFrame = -1;
    const char *dumpPath = nullptr;
    int frames_done = 0;
    void dump_rt(const char *path, int afterFrame);
    void do_dump();
    void save_screenshot(const char *path);   // copy current RT image to BMP
    void ensure_dump_buffer();

    // --- lifecycle ---
    bool init(const char *title, int w, int h, int rt_w_, int rt_h_);
    void shutdown();
    bool frame();
    void recreate_swapchain();

    // Window keeps a fixed width/height ratio on user resize.
    void on_window_size(GLFWwindow *win, int nw, int nh);
    double aspect = 0.0;    // width / height
    bool resize_guard = false;

    // Build / tear down everything that lives on a VkDevice, so the GPU can
    // be swapped at runtime (instance + surface + window stay).
    void create_device_resources();
    void destroy_device_resources();

    // --- internals ---
    void create_render_pass();
    void create_framebuffers();
    void create_descriptors();
    void create_rt_image();
    void destroy_rt();
    void setup_rt();
    void set_rt_size(int w, int h);
    void create_pipelines();
    void init_imgui();
    void destroy_imgui();
    VkCommandBuffer begin_temp_cmd();
    void end_temp_cmd(VkCommandBuffer cb);

    // Panel callback (set by main.cpp). Called each frame before rendering.
    void (*on_imgui)(class AppState &) = nullptr;
};

// State shared with imgui_panel (declared in vk_app.h so both can see it).
struct AppState {
    int rt_w = 2560;
    int rt_h = 1600;
    float camYaw = 0.78f;    // radians
    float camPitch = 0.80f;  // radians
    float camDist = 8.0f;
    float lightX = 5.0f, lightY = 5.0f, lightZ = 0.0f;
    float exposure = 1.0f;
    int samples = 4;
    int depth = 8;
    float lastRenderMs = 0.0f;
    float gpuWaitMs = 0.0f;  // last frame's vkWaitForFences block time (ms)
    float gpuDispatchMs = 0.0f; // last frame's compute dispatch GPU time (ms)
    float gpuBlitMs = 0.0f;     // last frame's blit+imgui GPU time (ms)
    float acquireMs = 0.0f;  // vkAcquireNextImageKHR block time (ms)
    float presentMs = 0.0f;  // vkQueuePresentKHR block time (ms)
    float submitMs = 0.0f;   // vkQueueSubmit block time (ms)
    float pollMs = 0.0f;    // glfwPollEvents block time (ms)
    float imguiMs = 0.0f;   // ImGui frame block time (ms)
    float frameTotalMs = 0.0f;  // entire frame() duration (ms)
    bool tsEnabled = false;     // GPU timestamp queries available
    float frameCallMs = 0.0f;   // main loop's app.frame() call time (ms)
    float loopBeforeMs = 0.0f;  // main loop time before app.frame() (ms)
    float loopAfterMs = 0.0f;   // main loop time after app.frame() (ms)
    float loopBottomMs = 0.0f;  // full loop time from `now` to bottom (ms)
    float printMs = 0.0f;    // fprintf time (ms)
    bool lastRender = false;    // did this frame run the compute render?
    int slowFrames = 0;      // slow-frame counter (telemetry)
    float slowTotalMs = 0.0f; // slow-frame accumulated dt (telemetry)
    float slowMaxMs = 0.0f;   // slow-frame max dt (telemetry)
    float fps = 0.0f;
    unsigned frameCounter = 0;
    bool needsRender = true;
    float renderScale = 1.0f;    // internal render resolution scale (0.25..1.0)
    bool hwEnabled = false;      // use hardware ray tracing when available
    bool hwAvailable = false;    // filled by VkApplication::setup_hw_rt
    bool dragFastPreview = false; // drop to low samples/res while dragging camera
    bool dragging = false;       // set by input callbacks while orbiting
    bool autoRotate = false;     // test mode: rotate camera continuously
    char holdKey = 0;            // test mode: simulate holding a key ('a'/'d')
    int holdDelayS = 0;          // test mode: idle N s before holding key
    float rotSpeed = 0.0f;       // test mode: override WASD yaw speed (0=default)
    int warmupFrames = -1;       // startup warm-up frames: -1=adaptive, 0=none, N=fixed
    float warmSecs = 0.0f;       // adaptive warm-up min wall-clock (0=unused)
    bool warmingUp = false;      // true while the startup warm-up is running
    bool keepAlive = false;      // keep rendering even when idle (GPU stays hot)
    int maxRunSeconds = 0;       // test mode: auto-exit after N seconds (0=off)
    float maxFps = 0.0f;         // test mode: cap frame rate (0=uncapped)
    bool showLight = true;       // draw light-position indicator overlay
    bool renderLight = false;    // render a luminous light orb in the scene
    float glassAbsorptionScale = 0.5f; // strength of glass color inheritance

    // --- input / view mode (added for the "view-only" experience) ---
    bool keyA = false, keyD = false, keyW = false, keyS = false; // WASD held
    bool showFPS = true;         // top-right semi-transparent FPS counter
    bool viewMode = false;       // 观赏模式: no UI, continuous render
    bool screenshotRequested = false; // panel button -> save next frame as BMP
    int eff_w = 0, eff_h = 0;    // last applied internal render resolution
    float params[104] = {0};

    // GPU device selection (filled by VkApplication::init).
    // vk_gpus[i] = display name of the i-th usable physical device.
    // gpu_index: -1 = auto (prefer discrete GPU), else index into vk_gpus.
    // vk_chosen = index actually picked at startup (for display).
    std::vector<std::string> vk_gpus;
    int gpu_index = -1;
    int vk_chosen = -1;
    // Requests a live GPU switch on the next frame. -2 = none, else target index.
    int gpu_switch_req = -2;
    // Set by VkApplication when a GPU change is pending; main() tears down and
    // re-inits (the next init picks up gpu_index on a clean startup).
    bool gpu_restart = false;
};