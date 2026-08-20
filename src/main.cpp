// main.cpp - entry point: init Vulkan app, run the interactive loop with
// camera controls (drag to orbit, scroll to zoom), and the ImGui panel.

#include "vk_app.h"
#include "imgui_panel.h"
#include "rt_core.h"
#include "imgui.h"
#include "imgui_impl_glfw.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <windows.h>

AppState g_state;
static bool g_noimgui = false;

// Camera drag state (mirrors the Python GUI semantics).
static bool drag_rotate = false;
static double last_mx = 0, last_my = 0;

// A fully transparent 1x1 cursor.  Some screen capture / recording tools draw
// the OS pointer themselves no matter what GLFW reports, so hiding the cursor
// with GLFW_CURSOR_HIDDEN is not always enough -- swapping in a cursor that is
// literally invisible guarantees a clean recording.
static GLFWcursor *transparent_cursor() {
    static GLFWcursor *tc = nullptr;
    if (!tc) {
        unsigned char px[4] = {0, 0, 0, 0};
        GLFWimage img = {1, 1, px};
        tc = glfwCreateCursor(&img, 0, 0);
    }
    return tc;
}

// Keep yaw in [0, 2*pi) so it maps cleanly to a 0..360 deg slider.
static void wrap_yaw() {
    float &yaw = g_state.camYaw;
    yaw = std::fmod(yaw, 6.283185307179586f);
    if (yaw < 0.0f) yaw += 6.283185307179586f;
}

// NOTE: these callbacks replace (not chain) the ones installed by
// ImGui_ImplGlfw_InitForVulkan(), so we must forward every event to the
// ImGui back-end first, otherwise the panel never receives mouse input.
static void cursor_pos_cb(GLFWwindow *w, double x, double y) {
    ImGui_ImplGlfw_CursorPosCallback(w, x, y);
    if (drag_rotate) {
        double dx = x - last_mx;
        double dy = y - last_my;
        g_state.camYaw -= (float)(dx * 0.005);
        g_state.camPitch += (float)(dy * 0.005);
        g_state.camPitch = std::max(0.05f, std::min(3.0f, g_state.camPitch));
        wrap_yaw();
        g_state.needsRender = true;
    }
    last_mx = x;
    last_my = y;
}

static void mouse_button_cb(GLFWwindow *w, int button, int action, int mods) {
    ImGui_ImplGlfw_MouseButtonCallback(w, button, action, mods);
    if (button != GLFW_MOUSE_BUTTON_LEFT) return;
    double x, y;
    glfwGetCursorPos(w, &x, &y);
    // If the ImGui window is hovered, let ImGui handle it (no camera drag).
    ImGuiIO &io = ImGui::GetIO();
    bool overImgui = io.WantCaptureMouse;
    if (action == GLFW_PRESS) {
        drag_rotate = !overImgui;
        g_state.dragging = drag_rotate;
        last_mx = x;
        last_my = y;
    } else {
        drag_rotate = false;
        g_state.dragging = false;
    }
}

static void scroll_cb(GLFWwindow *w, double dx, double dy) {
    ImGui_ImplGlfw_ScrollCallback(w, dx, dy);
    // Scrolling over the ImGui panel scrolls its widgets; don't zoom the
    // camera in that case (only zoom when the viewport is hovered).
    if (ImGui::GetIO().WantCaptureMouse) return;
    g_state.camDist = std::max(2.0f, std::min(30.0f, g_state.camDist - (float)dy));
    g_state.needsRender = true;
}

// WASD slow camera rotation + ESPESC/view-mode handling.  Forwarded to ImGui
// first (these callbacks replace the ones installed by the ImGui back-end).
static void key_cb(GLFWwindow *w, int key, int scancode, int action, int mods) {
    ImGui_ImplGlfw_KeyCallback(w, key, scancode, action, mods);
    if (action == GLFW_REPEAT) return;
    bool down = (action == GLFW_PRESS);
    switch (key) {
    case GLFW_KEY_A: g_state.keyA = down; break;
    case GLFW_KEY_D: g_state.keyD = down; break;
    case GLFW_KEY_W: g_state.keyW = down; break;
    case GLFW_KEY_S: g_state.keyS = down; break;
    case GLFW_KEY_ESCAPE:
        if (down && g_state.viewMode) {
            g_state.viewMode = false;
            g_state.needsRender = true;
        }
        break;
    }
}

// Precise wall-clock sleep.  Windows Sleep() honours timeBeginPeriod(1)'s 1ms
// resolution (MinGW's std::this_thread::sleep_for does NOT), but it can still
// overshoot to a whole ~15.6ms quantum on a coalesced tick.  For short budgets
// (<=15ms, e.g. the 90fps cap) we therefore spin-wait the whole budget so the
// cap is honoured exactly; longer budgets use Sleep()+a short spin tail.
static void paced_sleep(double seconds) {
    double fullMs = seconds * 1000.0;
    if (fullMs <= 0.0) return;
    auto start = std::chrono::steady_clock::now();
    auto full = std::chrono::duration<double>(seconds);
    if (fullMs > 15.0) Sleep((DWORD)(fullMs - 3.0));
    while (std::chrono::steady_clock::now() - start < full) {
    }
}

// Runs one full app lifetime: window + Vulkan + render loop.  Returns true
// when the GPU device was changed and the process should re-initialize with
// the (already updated) g_state (new VkApplication picks up gpu_index during
// a clean startup, which is reliable even on integrated GPUs).
static bool run_app(int win_w, int win_h, int rt_w, int rt_h,
                    const std::string *dumpPath) {
    // Fresh run state; everything else in g_state persists across relaunches.
    g_state.needsRender = true;
    g_state.dragging = false;
    g_state.gpu_restart = false;

    VkApplication app;
    app.on_imgui = imgui_panel;
    if (g_noimgui) app.on_imgui = nullptr;
    try {
        if (!app.init("RT GUI (C++ / Vulkan / ImGui)", win_w, win_h, rt_w, rt_h))
            return false;
    } catch (const std::exception &e) {
        fprintf(stderr, "init failed: %s\n", e.what());
        FILE *lf = fopen("vulkan_error.log", "ab");
        if (lf) {
            fprintf(lf, "init failed: %s\n", e.what());
            fclose(lf);
        }
        return false;
    }

    if (dumpPath && !dumpPath->empty()) app.dump_rt(dumpPath->c_str(), 2);

    // copy params into the app's uniform staging array
    memcpy(app.uniformData, g_state.params, sizeof(float) * 104);

    // Auto-rotate test mode: rotate the camera continuously to exercise the
    // full render path (used to measure render latency / stutter).
    if (g_state.autoRotate) {
        float yaw = g_state.camYaw;
        auto start = std::chrono::steady_clock::now();
        bool rotating = false;
        while (true) {
            auto tFrame = std::chrono::steady_clock::now();
            double el = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - start).count();
            // Burst: rotate for 1.2s, idle for 2.2s (simulates mouse drag/release).
            rotating = (std::fmod(el, 3.4) < 1.2);
            if (g_state.autoRotate < 0.0f) rotating = true;   // --autorotate -1: continuous
            if (rotating) {
                yaw += 0.01f;
                g_state.camYaw = (float)std::fmod(yaw, 6.283185307179586f);
                rtcore::update_camera(g_state, g_state.rt_w, g_state.rt_h, 7.0f);
                memcpy(app.uniformData, g_state.params, sizeof(float) * 104);
            }
            g_state.needsRender = rotating;
            if (!app.frame()) break;
            if (g_state.maxFps > 0.0f) {
                double target = 1.0 / g_state.maxFps;
                double spent = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - tFrame).count();
                if (spent < target) paced_sleep(target - spent);
            }
            if (el > 60.0) break;
        }
        app.shutdown();
        return false;
    }


    glfwSetCursorPosCallback(app.window, cursor_pos_cb);
    glfwSetMouseButtonCallback(app.window, mouse_button_cb);
    glfwSetScrollCallback(app.window, scroll_cb);
    glfwSetKeyCallback(app.window, key_cb);

    using clk = std::chrono::steady_clock;

    // Startup warm-up: render continuously for a few seconds before the
    // interactive loop so the NVIDIA DVFS ramp transient (a one-off ~5-7s
    // deep clock dip after launch, which otherwise stalls ~1s of frames) is
    // absorbed behind the "Preparing..." banner.  --warmsec 0 disables it.
    if (g_state.warmupFrames != 0 && g_state.warmSecs > 0.0f) {
        auto w0 = clk::now();
        int warmed = 0;
        g_state.warmingUp = true;
        while (true) {
            auto wFrame = clk::now();
            g_state.needsRender = true;
            if (!app.frame()) break;
            warmed++;
            bool done = g_state.warmupFrames > 0 ? (warmed >= g_state.warmupFrames)
                                                 : (clk::now() - w0 >=
                                                    std::chrono::seconds((int)g_state.warmSecs));
            if (done) break;
            if (g_state.maxFps > 0.0f) {
                double target = 1.0 / g_state.maxFps;
                double spent = std::chrono::duration<double>(
                    clk::now() - wFrame).count();
                if (spent < target) paced_sleep(target - spent);
            }
        }
        g_state.warmingUp = false;
        fprintf(stderr, "[warmup] done after %d frames\n", warmed);
    }

    // --holdkey: simulate holding A (or D) so the real main loop render path is
    // exercised exactly as when the user holds the key (unlike --autorotate,
    // which bypasses the event loop and drag/imGui logic).
    // Optional --holddelay N: idle N seconds first (GPU clock drops), then start
    // holding.  This reproduces the real-world case of "start the app, pause,
    // then rotate" where a startup-only warm-up cannot help.
    if (g_state.holdDelayS > 0) {
        auto d0 = clk::now();
        while (clk::now() - d0 < std::chrono::seconds(g_state.holdDelayS)) {
            if (!app.frame()) break;   // idle frames: just blit + ImGui
        }
    }
    if (g_state.holdKey == 'a') g_state.keyA = true;
    if (g_state.holdKey == 'd') g_state.keyD = true;

    int frames = 0;
    float acc = 0.0f;
    bool prev_dragging = false;
    bool prev_view_mode = false;

    auto lastT = clk::now();

        auto holdStart = clk::now();
        bool ok = true;
        while (true) {
            if (g_state.maxRunSeconds > 0 &&
                clk::now() - holdStart > std::chrono::seconds(g_state.maxRunSeconds)) {
                ok = false;   // normal test exit: don't relaunch
                break;
            }
            // Frame delta; drives FPS sampling + slow keyboard camera motion.
            auto now = clk::now();
        float dt = std::chrono::duration<float>(now - lastT).count();
        lastT = now;
        acc += dt;
        frames++;
        if (acc >= 0.5f) {
            g_state.fps = frames / acc;
            frames = 0;
            acc = 0.0f;
        }

        // ---- WASD slow camera rotation (kept out of ImGui's keyboard focus) ----
        if (g_state.keyA || g_state.keyD || g_state.keyW || g_state.keyS) {
            // In --holdkey simulation the window may not have OS focus, so
            // ImGui reports WantCaptureKeyboard=true and would block WASD.
            // Treat the simulated keypress as if the window is focused.
            bool cap = g_state.holdKey ? false
                                       : ImGui::GetIO().WantCaptureKeyboard;
            if (!cap) {
                float yawSpeed = 0.7f, pitchSpeed = 0.45f;  // rad/s (slow)
                if (g_state.rotSpeed > 0.0f) yawSpeed = g_state.rotSpeed;
                if (g_state.rotSpeed < 0.0f) yawSpeed = 0.0f;  // fixed view, keep rendering
                if (g_state.keyA) g_state.camYaw += yawSpeed * dt;   // left
                if (g_state.keyD) g_state.camYaw -= yawSpeed * dt;   // right
                if (g_state.keyW) g_state.camPitch -= pitchSpeed * dt;  // up
                if (g_state.keyS) g_state.camPitch += pitchSpeed * dt;  // down
                wrap_yaw();
                g_state.camPitch = std::max(0.05f, std::min(3.0f, g_state.camPitch));
                g_state.needsRender = true;
            }
        }

        // ---- effective render resolution from scale (full quality while orbiting;
//      only the optional drag-fast-preview toggle drops samples/scale) ----
        bool fastPreview = g_state.dragFastPreview && g_state.dragging;
        float s = g_state.renderScale;
        if (fastPreview) s = std::min(s, 0.35f);
        int ew = std::max(128, (int)(g_state.rt_w * s));
        int eh = std::max(128, (int)(g_state.rt_h * s));
        if (ew != g_state.eff_w || eh != g_state.eff_h) {
            g_state.eff_w = ew;
            g_state.eff_h = eh;
            g_state.needsRender = true;  // RT image was recreated -> re-render
        }
        app.set_rt_size(ew, eh);  // no-op unless resolution actually changed

        // Entering/leaving drag preview switches quality; force a re-render so
        // the newly chosen sample/resolution is applied promptly.
        if (g_state.dragging != prev_dragging) {
            prev_dragging = g_state.dragging;
            g_state.needsRender = true;
        }

        // --keepalive: force a re-render every frame so the GPU workload stays
        // continuous.  Avoids the NVIDIA driver rolling the perf state down to
        // P2 during idle gaps, which makes the next dispatch run at ~1% speed.
        if (g_state.keepAlive) g_state.needsRender = true;

        // View mode: no forced re-render here.  Camera motion (WASD / drag)
        // and panel changes already set needsRender, so idle frames just
        // re-blit the last RT image -- keeping FPS high while only rendering
        // full quality when the view actually changes.
        if (g_state.viewMode != prev_view_mode) {
            prev_view_mode = g_state.viewMode;
            glfwSetCursor(app.window,
                          g_state.viewMode ? transparent_cursor() : nullptr);
        }
        ImGuiIO &io = ImGui::GetIO();
        if (g_state.viewMode)
            io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        else
            io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;

        // ---- rebuild uniforms whenever a render is pending ----
        if (g_state.needsRender) {
            rtcore::update_camera(g_state, ew, eh, 7.0f);
            if (g_state.dragFastPreview && g_state.dragging)
                g_state.params[97] = 1.0f;   // 1 sample while orbiting
            memcpy(app.uniformData, g_state.params, sizeof(float) * 104);
        }

        auto c0 = clk::now();
        if (!app.frame()) {
            ok = g_state.gpu_restart;   // true => relaunch, false => closed
            break;
        }
        g_state.frameCallMs = std::chrono::duration<float>(clk::now() - c0)
                                 .count() * 1000.0f;
        g_state.loopBeforeMs = std::chrono::duration<float>(c0 - now)
                                   .count() * 1000.0f;

        // Slow-frame diagnostic: log when a single loop iteration takes >40ms
        // so a periodic stall can be correlated with camera angle / stage.
        g_state.loopAfterMs = std::chrono::duration<float>(clk::now() - c0)
                                  .count() * 1000.0f;

        // Slow-frame recency counter (cheap, no I/O in the hot path).
        if (dt > 0.040f) {
            g_state.slowFrames++;
            g_state.slowTotalMs += dt * 1000.0f;
            g_state.slowMaxMs = std::max(g_state.slowMaxMs, dt * 1000.0f);
            fprintf(stderr, "[slow-main] dt=%.0fms before=%.0f call=%.0f "
                            "after=%.0f wait=%.0f\n",
                    dt * 1000.0f, g_state.loopBeforeMs, g_state.frameCallMs,
                    g_state.loopAfterMs, g_state.gpuWaitMs);
        }

        g_state.frameCounter++;

        if (g_state.maxFps > 0.0f) {
            double target = 1.0 / g_state.maxFps;
            double spent = std::chrono::duration<double>(clk::now() - now)
                               .count();
            if (spent < target) paced_sleep(target - spent);
        }

        // ---- button-requested screenshot (save current RT image as BMP) ----
        if (g_state.screenshotRequested) {
            g_state.screenshotRequested = false;
            std::time_t t = std::time(nullptr);
            struct tm tmv;
            localtime_s(&tmv, &t);
            char name[64];
            std::strftime(name, sizeof name, "rt_shot_%Y%m%d_%H%M%S.bmp", &tmv);
            app.save_screenshot(name);
            fprintf(stderr, "[shot] saved %s\n", name);
        }
    }

    app.shutdown();
    return ok;
}

int main(int argc, char **argv) {
    // Defaults: window matches monitor-ish (fixed 1920x1080 here; can pass CLI).
    // Internal RT resolution is fixed at 2560x1600 (max quality) while the
    // window can be smaller -- set_image-style stretch is inherent in the
    // fullscreen pass, so a smaller window just means a crisper image.
    int win_w = 1280, win_h = 800;
    int rt_w = 2560, rt_h = 1600;
    std::string dumpPath;
    int win_w_s = 0;
    g_state.maxFps = 90.0f;   // pacing default: sustains steady P-state, avoids DVFS deep drops
    bool forceGlass = false;
    bool forceRuby = false;
    bool forceHW = false;
    bool autoRotate = false;
    float caustics = -1.0f;  // <0 = use preset default
    float tint = -1.0f;      // glass absorption scale
    float reflectivity = -1.0f;  // <0 = use preset default
    float emission = -1.0f;  // <0 = use preset default
    float algorithm = -1.0f; // <0 = path tracing (0), 1 lambert, 2 soft shadows
    int objColor[3] = {255, 107, 107};
    for (int i = 1; i < argc; ) {
        std::string k = argv[i];
        if (i + 1 >= argc) break;
        if (k == "--width" || k == "-w") { win_w_s = atoi(argv[i + 1]); i += 2; }
        else if (k == "--win-w") { win_w = atoi(argv[i + 1]); i += 2; }
        else if (k == "--win-h") { win_h = atoi(argv[i + 1]); i += 2; }
        else if (k == "--rt-w") { rt_w = atoi(argv[i + 1]); i += 2; }
        else if (k == "--rt-h") { rt_h = atoi(argv[i + 1]); i += 2; }
        else if (k == "--dump") { dumpPath = argv[i + 1]; i += 2; }
        else if (k == "--glass") { forceGlass = (atoi(argv[i + 1]) != 0); i += 2; }
        else if (k == "--ruby") { forceRuby = (atoi(argv[i + 1]) != 0); i += 2; }
        else if (k == "--hw") { forceHW = (atoi(argv[i + 1]) != 0); i += 2; }
        else if (k == "--autorotate") { autoRotate = (atoi(argv[i + 1]) != 0); i += 2; }
        else if (k == "--noimgui") { g_noimgui = true; i += 1; }
        else if (k == "--holdkey") { g_state.holdKey = argv[i + 1][0]; i += 2; }
        else if (k == "--holddelay") { g_state.holdDelayS = atoi(argv[i + 1]); i += 2; }
        else if (k == "--rotspeed") { g_state.rotSpeed = (float)atof(argv[i + 1]); i += 2; }
        else if (k == "--norot") { g_state.rotSpeed = -1.0f; i += 2; }
        else if (k == "--warmup") { g_state.warmupFrames = atoi(argv[i + 1]); i += 2; }
        else if (k == "--warmsec") { g_state.warmSecs = (float)atof(argv[i + 1]); i += 2; }
        else if (k == "--keepalive") { g_state.keepAlive = (atoi(argv[i + 1]) != 0); i += 2; }
        else if (k == "--maxtime") { g_state.maxRunSeconds = atoi(argv[i + 1]); i += 2; }
        else if (k == "--maxfps") { g_state.maxFps = (float)atof(argv[i + 1]); i += 2; }
        else if (k == "--caustics") { caustics = (float)atof(argv[i + 1]); i += 2; }
        else if (k == "--reflectivity") { reflectivity = (float)atof(argv[i + 1]); i += 2; }
        else if (k == "--emission") { emission = (float)atof(argv[i + 1]); i += 2; }
        else if (k == "--algorithm" || k == "--algo") { algorithm = (float)atof(argv[i + 1]); i += 2; }
        else if (k == "--tint") { tint = (float)atof(argv[i + 1]); i += 2; }
        else if (k == "--gpu") { g_state.gpu_index = atoi(argv[i + 1]); i += 2; }
        else if (k == "--color") {
            for (int j = 0; j < 3 && i + 1 + j < argc; j++) objColor[j] = atoi(argv[i + 1 + j]);
            i += 4;
        }
        else i += 2;
    }
    if (win_w_s > 0) {
        // "--width" sets both window width and aspect-derived window height.
        win_w = win_w_s;
        win_h = win_w_s * 800 / 1280;
    }

    g_state.rt_w = rt_w;
    g_state.rt_h = rt_h;
    g_state.samples = 4;
    g_state.depth = 8;
    g_state.exposure = 1.0f;
    g_state.warmupFrames = -1;   // adaptive warm-up; --warmup N overrides
    g_state.warmSecs = 0.0f;     // 0 = no warm-up (--warmsec N enables, e.g. 10
                                 // to hide the one-off startup DVFS dip)
    rtcore::reset_params(g_state);
    g_state.hwEnabled = forceHW;
    g_state.autoRotate = autoRotate;
    g_state.params[56] = (float)objColor[0]; g_state.params[57] = (float)objColor[1]; g_state.params[58] = (float)objColor[2];
    if (caustics >= 0.0f) g_state.params[76] = caustics;
    if (reflectivity >= 0.0f) g_state.params[63] = reflectivity;
    if (emission >= 0.0f) g_state.params[67] = emission;
    if (algorithm >= 0.0f) g_state.params[98] = algorithm;
    if (forceGlass) {
        float *p = g_state.params;
        // Colored glass preset: body inherits the object color, stays
        // transparent/refractive (reference glass + a visible tint).
        p[60] = 0.35f; p[61] = 0.15f; p[62] = 0.0f; p[63] = 0.05f;
        p[64] = 0.85f; p[65] = 1.5f; p[66] = 0.0f;
        p[67] = 0.0f; p[72] = 1.0f; p[75] = 1.0f;
        p[77] = 1.5f;  // causticsIntensity (reference glass)
        if (tint >= 0.0f) g_state.glassAbsorptionScale = tint;
        g_state.params[56] = (float)objColor[0]; g_state.params[57] = (float)objColor[1]; g_state.params[58] = (float)objColor[2];
        float k = tint >= 0.0f ? tint : 0.5f;
        p[92] = (255.0f - p[56]) / 255.0f * k;
        p[93] = (255.0f - p[57]) / 255.0f * k;
        p[94] = (255.0f - p[58]) / 255.0f * k;
        g_state.depth = 12;
        p[96] = 12.0f;
    }
    if (forceRuby) {
        float *p = g_state.params;
        // Ruby gem (reference CPU gem table: strong fixed absorption)
        p[60] = 0.0f; p[61] = 0.1f; p[62] = 0.0f; p[63] = 0.1f;
        p[64] = 0.8f; p[65] = 1.76f; p[66] = 0.0f;
        p[67] = 0.0f; p[72] = 1.0f; p[75] = 1.0f;
        p[77] = 2.0f;
        p[80] = 240.0f; p[81] = 80.0f; p[82] = 120.0f;
        p[56] = 224.0f; p[57] = 17.0f; p[58] = 95.0f;
        p[92] = 0.3f; p[93] = 0.8f; p[94] = 0.7f;
        p[96] = 12.0f;
    }
    rtcore::update_camera(g_state, rt_w, rt_h, 7.0f);

    // 1ms timer: --maxfps sleep must be accurate (default Windows timer is 15.6ms).
    timeBeginPeriod(1);

    // Main lifetime loop: relaunch after a GPU change so the next selection is
    // applied on a clean startup (same process, fresh window + Vulkan device).
    while (true) {
        if (!run_app(win_w, win_h, rt_w, rt_h, &dumpPath)) break;
        dumpPath.clear();   // one-shot dump only (never on relaunch)
    }
    timeEndPeriod(1);
    return 0;
}