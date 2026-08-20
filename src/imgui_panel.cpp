#include "imgui_panel.h"
#include "imgui.h"
#include "rt_core.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static const char *MATERIALS[] = {
    "Plastic (Diffuse)", "Metal", "Glass", "Mirror", "Emissive", "Custom",
};
static const char *MATERIALS_CN[] = {
    "塑料（漫反射）", "金属", "玻璃", "镜面", "自发光", "自定义",
};
static const char *OBJECTS[] = {"Sphere", "Cube", "Cylinder", "Diamond"};
static const char *OBJECTS_CN[] = {"球体", "立方体", "圆柱", "钻石"};

// ---- Language support -----------------------------------------------------
// 0 = English, 1 = 中文.  Purely the UI labels; the font (Microsoft YaHei)
// contains both Latin and CJK glyphs so toggling needs no font reload.
int g_lang = 1;

static const char *T(const char *en, const char *cn) {
    return g_lang ? cn : en;
}

// Tooltip helper: call RIGHT AFTER a control (slider/combo/checkbox/color) so
// the hover state of the previous item is still active.  Hovering the label
// for ~0.4s shows a bilingual explanation of the parameter.
static void H(const char *en, const char *cn) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary |
                             ImGuiHoveredFlags_DelayNormal)) {
        ImGui::SetTooltip("%s", T(en, cn));
    }
}

// ColorEdit3 edits in 0..1, but the shader expects colors on a 0..255 scale.
// Convert before/after so the displayed and rendered colors match.
static bool color255(const char *label, float rgb[3]) {
    float tmp[3] = {rgb[0] / 255.0f, rgb[1] / 255.0f, rgb[2] / 255.0f};
    bool edited = ImGui::ColorEdit3(label, tmp);
    if (edited) {
        rgb[0] = tmp[0] * 255.0f;
        rgb[1] = tmp[1] * 255.0f;
        rgb[2] = tmp[2] * 255.0f;
    }
    return edited;
}

void imgui_init_style(float font_size_px) {
    ImGui::StyleColorsDark();
    ImGuiStyle &style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 3.0f;
    style.WindowBorderSize = 1.0f;
    style.FramePadding = ImVec2(6, 4);
    style.ItemSpacing = ImVec2(6, 5);

    ImGuiIO &io = ImGui::GetIO();
    io.Fonts->Clear();
    io.FontGlobalScale = 1.0f;
    ImFontConfig cfg;
    cfg.OversampleH = 3;
    cfg.OversampleV = 2;
    // Microsoft YaHei covers Latin + CJK, so one font serves both languages.
    const ImWchar *cjk = io.Fonts->GetGlyphRangesChineseFull();
    if (!io.Fonts->AddFontFromFileTTF("C:/Windows/Fonts/msyh.ttc", font_size_px, &cfg, cjk))
        if (!io.Fonts->AddFontFromFileTTF("C:/Windows/Fonts/simsun.ttc", font_size_px, &cfg, cjk))
            io.Fonts->AddFontFromFileTTF("C:/Windows/Fonts/arial.ttf", font_size_px, &cfg);
}

static const char *PRESETS_EN[] = {
    "Fast (50%, 1 spp)",
    "Balanced (75%, 2 spp)",
    "High (100%, 4 spp)",
    "Ultra (100%, 8 spp)",
};
static const char *PRESETS_CN[] = {
    "快速 (50%, 1 采样)",
    "均衡 (75%, 2 采样)",
    "高画质 (100%, 4 采样)",
    "极致 (100%, 8 采样)",
};

// Apply a basic material template.  Each template only touches the parameters
// relevant to it; a template never changes the object color (that lives in the
// Object section).  "Custom" (idx 5) leaves the sliders untouched.
static void apply_material_template(AppState &st, int idx, const float obj[3]) {
    float *p = st.params;
    switch (idx) {
    case 0: { // Plastic (diffuse)
        p[60] = 0.9f; p[61] = 0.1f; p[62] = 0.6f; p[63] = 0.05f;
        p[64] = 0.0f; p[65] = 1.5f; p[66] = 0.0f;
        p[67] = 0.0f; p[72] = 0.0f; p[75] = 0.0f;
        break;
    }
    case 1: { // Metal (mirror-y, colored reflections)
        p[60] = 0.1f; p[61] = 0.8f; p[62] = 0.3f; p[63] = 0.9f;
        p[64] = 0.0f; p[65] = 1.5f; p[66] = 1.0f;
        p[67] = 0.0f; p[72] = 1.0f; p[75] = 0.0f;
        break;
    }
    case 2: { // Glass (transparent, body inherits object color)
        p[60] = 0.35f; p[61] = 0.15f; p[62] = 0.0f; p[63] = 0.05f;
        p[64] = 0.85f; p[65] = 1.5f; p[66] = 0.0f;
        p[67] = 0.0f; p[72] = 1.0f; p[75] = 1.0f;
        p[77] = 1.5f;  // causticsIntensity
        float k = st.glassAbsorptionScale;
        p[92] = (255.0f - obj[0]) / 255.0f * k;
        p[93] = (255.0f - obj[1]) / 255.0f * k;
        p[94] = (255.0f - obj[2]) / 255.0f * k;
        break;
    }
    case 3: { // Mirror (fully reflecting, no tint)
        p[60] = 0.0f; p[61] = 1.0f; p[62] = 0.01f; p[63] = 0.95f;
        p[64] = 0.0f; p[65] = 1.5f; p[66] = 0.0f;
        p[67] = 0.0f; p[72] = 1.0f; p[75] = 0.0f;
        break;
    }
    case 4: { // Emissive
        p[60] = 0.0f; p[61] = 0.0f; p[62] = 1.0f; p[63] = 0.0f;
        p[64] = 0.0f; p[65] = 1.5f; p[66] = 0.0f;
        p[67] = 2.0f; p[72] = 0.0f; p[75] = 0.0f;
        break;
    }
    case 5: // Custom: leave the sliders as they are.
        break;
    }
}

// Keep glass absorption in sync with the object color: absorption is derived
// from color as (255-c)/255 * strength, so editing the object color recolors
// tinted glass.
static void sync_glass_absorption(AppState &st, bool edited) {
    if (!edited || st.params[75] < 0.5f) return;
    const float *c = &st.params[56];
    float k = st.glassAbsorptionScale;
    st.params[92] = (255.0f - c[0]) / 255.0f * k;
    st.params[93] = (255.0f - c[1]) / 255.0f * k;
    st.params[94] = (255.0f - c[2]) / 255.0f * k;
}

// Semi-transparent overlay drawn when showFPS is on: FPS + current GPU name.
static void draw_fps_overlay(const AppState &st) {
    if (!st.showFPS) return;
    char buf[128];
    std::snprintf(buf, sizeof buf, "%.1f fps", st.fps);
    std::string gpu;
    if (st.vk_chosen >= 0 && (size_t)st.vk_chosen < st.vk_gpus.size())
        gpu = st.vk_gpus[st.vk_chosen];

    ImFont *font = ImGui::GetFont();
    float fs = ImGui::GetFontSize();
    ImVec2 sz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, buf);
    if (!gpu.empty()) {
        ImVec2 gs = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, gpu.c_str());
        sz.x = std::max(sz.x, gs.x);
        sz.y += gs.y + 4.0f;
    }
    ImVec2 pos(ImGui::GetIO().DisplaySize.x - sz.x - 12.0f, 10.0f);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(ImVec2(pos.x - 6, pos.y - 3),
                      ImVec2(pos.x + sz.x + 6, pos.y + sz.y + 3),
                      IM_COL32(0, 0, 0, 90), 4.0f);
    dl->AddText(font, fs, pos, IM_COL32(255, 255, 255, 180), buf);
    if (!gpu.empty())
        dl->AddText(font, fs, ImVec2(pos.x, pos.y + ImGui::GetFontSize() + 4.0f),
                    IM_COL32(255, 255, 255, 140), gpu.c_str());
}

void imgui_panel(AppState &st) {
    // Startup warm-up banner: show "Preparing..." while the renderer warms the
    // GPU (one-time P2->P0 transition) so the first rotation isn't janky.
    if (st.warmingUp) {
        ImGuiIO &io = ImGui::GetIO();
        ImVec2 d = io.DisplaySize;
        float fs = ImGui::GetFontSize();
        const char *msg = g_lang ? "正在预热渲染器…" : "Preparing renderer...";
        ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0.0f, msg);
        ImVec2 pos((d.x - ts.x) * 0.5f, (d.y - ts.y) * 0.5f);
        ImDrawList *dl = ImGui::GetForegroundDrawList();
        dl->AddRectFilled(ImVec2(pos.x - 14, pos.y - 10),
                          ImVec2(pos.x + ts.x + 14, pos.y + ts.y + 10),
                          IM_COL32(0, 0, 0, 120), 6.0f);
        dl->AddText(ImGui::GetFont(), fs, pos, IM_COL32(255, 255, 255, 220), msg);
        return;
    }

    // 观赏模式 (view mode): hide the control panel + light marker, but keep
    // the top-right overlay (FPS + GPU) so the counter stays visible.
    if (st.viewMode) {
        draw_fps_overlay(st);
        return;
    }

    static float prev_samples = -1.0f;
    static float prev_depth = -1.0f;
    static float prev_params[104];

    if (prev_samples < 0.0f) {
        prev_samples = (float)st.samples;
        prev_depth = (float)st.depth;
        std::memcpy(prev_params, st.params, sizeof(prev_params));
    }

    ImGui::SetNextWindowPos(ImVec2(12, 12), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(360, 0), ImGuiCond_FirstUseEver);
    // Never let the panel overshoot the screen: cap height to the viewport so
    // the lower controls stay reachable (a vertical scrollbar appears).
    ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(340, 160),
        ImVec2(600, std::max(160.0f, display.y - 30.0f)));
    char winTitle[64];
    std::snprintf(winTitle, sizeof winTitle, "%s##c", T("Controls", "控制"));
    ImGui::Begin(winTitle);

    if (g_lang)
        ImGui::Text("渲染: %d x %d", st.rt_w, st.rt_h);
    else
        ImGui::Text("Render: %d x %d", st.rt_w, st.rt_h);
    ImGui::Separator();

    bool changed = false;
    changed |= ImGui::Checkbox(T("Show FPS (top-right)", "右上角显示帧数"), &st.showFPS);
    H("Draw a semi-transparent FPS counter in the top-right corner. Toggle off hides it.", "在右上角显示半透明帧数。可随时关闭。");

    int maxFps = (int)st.maxFps;
    if (ImGui::SliderInt(T("Max FPS (0=Unlimited)", "帧率上限 (0=不限)"), &maxFps, 0, 240)) {
        st.maxFps = (float)maxFps;
        changed = true;
    }
    H("Caps the render/present frame rate. A steady pace avoids the driver "
      "parking the GPU in low-power states where each compute dispatch runs "
      "far slower on some hybrid laptops.  0 = uncapped.",
      "限制渲染/提交帧率。稳定节奏可避免混合显卡笔记本上驱动把 GPU 停入低频省电状态，导致单次 compute 大幅变慢。0 = 不限帧。");

    // Hardware ray tracing toggle (Gadme: only enabled when the GPU supports it).
    if (st.hwAvailable) {
        changed |= ImGui::Checkbox(T("Hardware ray tracing", "硬件光追"), &st.hwEnabled);
        H("Trace rays with the GPU's RT cores (VK_KHR_ray_query) instead of the "
          "analytic software intersections.  Must rebuild the acceleration "
          "structure when geometry changes.",
          "使用显卡光追核心（VK_KHR_ray_query）代替软件解析求交。几何体变化时会自动重建加速结构。");
    } else {
        ImGui::TextUnformatted(T("Hardware ray tracing: unsupported",
                                  "硬件光追: 当前 GPU 不支持"));
    }

    const char *langs[] = {"English", "中文"};
    ImGui::Combo("Language / 语言", &g_lang, langs, 2);
    H("Switch UI language (English / Chinese).", "切换界面语言（英文 / 中文）。");

    // ---- GPU device picker (auto-enumerated, applied at next launch) ----
    {
        static const char *AUTO_EN = "Automatic (prefer discrete GPU)";
        static const char *AUTO_CN = "自动（优先独显）";
        std::vector<const char *> items;
        items.push_back(g_lang ? AUTO_CN : AUTO_EN);
        for (size_t i = 0; i < st.vk_gpus.size(); ++i)
            items.push_back(st.vk_gpus[i].c_str());
        int sel = st.gpu_index < 0 ? 0 : st.gpu_index + 1;
        if (ImGui::Combo(T("GPU Device", "图形设备"), &sel, items.data(),
                         (int)items.size())) {
            if (sel == 0) {
                // "Automatic": re-apply the launch-time preference (prefer
                // discrete over integrated) on a clean relaunch.
                st.gpu_index = -1;
                st.gpu_switch_req = -1;   // auto => relaunch with auto policy
                st.needsRender = true;
            } else {
                int want = sel - 1;
                if (want != st.vk_chosen) {
                    st.gpu_index = want;
                    st.gpu_switch_req = want;   // hot-swap on next frame
                }
            }
        }
        H("Pick which Vulkan GPU renders the scene. Choosing one switches "
          "immediately (no restart needed). All usable devices are enumerated "
          "automatically. \"Automatic\" prefers the discrete GPU at startup.",
          "选择用于渲染的 Vulkan 图形设备（已自动枚举全部可用设备）。选择后即时生效，无需重启。\"自动\"在启动时优先独显。");
        if (!st.vk_gpus.empty()) {
            int cur = st.vk_chosen < 0 ? 0 : st.vk_chosen;
            static std::string curLabel;
            curLabel = (g_lang ? std::string("当前使用: ") : std::string("Using: ")) +
                       st.vk_gpus[cur];
            ImGui::TextUnformatted(curLabel.c_str());
        }
    }
    ImGui::Separator();

    ImGui::TextUnformatted(T("Camera", "相机"));
    // Yaw is stored in radians but wrapped into [0, 2*pi); show it as 0..360 deg
    // with wraparound.  Editing the slider writes radians straight into st.
    float yawDeg = st.camYaw * 180.0f / 3.14159265358979f;
    if (ImGui::SliderFloat(T("Yaw (deg)", "水平角(度)"), &yawDeg, 0.0f, 360.0f)) {
        st.camYaw = yawDeg * 3.14159265358979f / 180.0f;
        if (st.camYaw >= 6.283185307179586f) st.camYaw -= 6.283185307179586f;
    }
    H("Camera yaw (horizontal orbit angle), 0-360 degrees, wraps around.", "相机水平角（围绕物体的水平旋转角度），0-360 度，循环显示。");
    ImGui::SliderFloat(T("Pitch", "俯仰角"), &st.camPitch, 0.05f, 3.0f);
    H("Camera pitch (vertical angle; >0 looks down at the scene).", "相机俯仰角（垂直角度；大于 0 从上方俯视场景）。");
    ImGui::SliderFloat(T("Distance", "距离"), &st.camDist, 2.0f, 30.0f);
    H("Camera distance from the origin. Smaller = closer.", "相机到原点的距离。越小越靠近物体。");
    ImGui::Separator();

    ImGui::TextUnformatted(T("Rendering", "渲染"));
    static const char *ALGO_EN[] = {"Path Tracing", "Basic Lambert", "Soft Shadows",
                                    "Recursive RT", "SDF Fake RT"};
    static const char *ALGO_CN[] = {"光线追踪", "基础朗伯", "软阴影",
                                    "递归光线追踪", "SDF 模拟光追"};
    int algo = (int)st.params[98];
    if (ImGui::Combo(T("Algorithm", "渲染算法"), &algo, g_lang ? ALGO_CN : ALGO_EN, 5)) {
        st.params[98] = (float)algo;
        changed = true;
    }
    H("Path tracing recurses reflections/refractions + caustics. "
      "Basic Lambert is a single-bounce flat shade (fast). "
      "Soft Shadows samples the light volume with Monte Carlo for a smooth penumbra. "
      "Recursive RT is a classic Whitted tracer: recursive reflections/refractions, "
      "clean shadows, no caustics or absorption. "
      "SDF Fake RT marches the scene as a signed distance field for cheap specular "
      "reflections, soft shadows and AO (minecraft-shader-style).",
      "光线追踪：递归反射/折射与焦散；基础朗伯：单弹射快速扁平着色；软阴影：蒙特卡洛采样光源立体角，产生平滑半影；递归光线追踪：经典 Whitted 递归反射/折射，清晰阴影，无焦散与吸收；SDF 模拟光追：把场景作为符号距离场步进，用极低成本得到镜面反射、柔和阴影与环境遮蔽（类似 MC 光影）。");
    ImGui::SliderInt(T("Samples", "采样数"), &st.samples, 1, 32);
    H("Samples per pixel (spp). Higher = less noise but slower.", "每像素采样数（spp）。越高噪点越少但越慢。");
    ImGui::SliderInt(T("Ray Depth", "光线深度"), &st.depth, 1, 16);
    H("Maximum ray bounces (reflections/refractions). Higher = more accurate.", "光线最大反弹次数（反射/折射）。越高越准确。");
    changed |= ImGui::SliderFloat(T("Exposure", "曝光"), &st.exposure, 0.1f, 2.0f, "%.3f", ImGuiSliderFlags_Logarithmic);
    H("Output exposure (multiplied into the final pixel before clamping).", "输出曝光（在钳制前乘到最终像素上）。");
    ImGui::Separator();

    ImGui::TextUnformatted(T("Performance", "性能"));
    int scalePct = (int)(st.renderScale * 100.0f + 0.5f);
    if (ImGui::SliderInt(T("Render Scale (%)", "渲染缩放 (%)"), &scalePct, 25, 100)) {
        st.renderScale = scalePct / 100.0f;
        changed = true;
    }
    H("Internal render resolution as %% of window size. Lower = faster preview.", "内部渲染分辨率占窗口的百分比。越低预览越快。");
    ImGui::Checkbox(T("Fast preview while dragging", "拖拽时快速预览"), &st.dragFastPreview);
    H("Use lower samples/scale while dragging a slider for snappy feedback.", "拖动滑条时自动降低采样/分辨率，获得流畅反馈。");
    static int preset = -1;
    if (ImGui::Combo(T("Quality Preset", "画质预设"), &preset,
                     g_lang ? PRESETS_CN : PRESETS_EN, 4)) {
        switch (preset) {
        case 0: st.renderScale = 0.50f; st.samples = 1; break;
        case 1: st.renderScale = 0.75f; st.samples = 2; break;
        case 2: st.renderScale = 1.00f; st.samples = 4; break;
        case 3: st.renderScale = 1.00f; st.samples = 8; break;
        }
        changed = true;
    }
    H("One-click combination of render scale and sample count.", "一键组合渲染分辨率与采样数。");

    // ---- Internal RT resolution presets (base size before Render Scale) ----
    static const int RES_W[] = {3840, 2560, 1920, 1280, 960, 640, 480, 320};
    static const int RES_H[] = {2400, 1600, 1200, 800, 600, 400, 300, 200};
    static const char *RES_EN[] = {"3840x2400 (4K)", "2560x1600 (Ultra)",
                                   "1920x1200 (High)", "1280x800 (Medium)",
                                   "960x600 (Low)", "640x400 (Very Low)",
                                   "480x300 (Fast)", "320x200 (Draft)"};
    static const char *RES_CN[] = {"3840x2400（4K）", "2560x1600（最高）",
                                   "1920x1200（高）", "1280x800（中）",
                                   "960x600（低）", "640x400（很低）",
                                   "480x300（快）", "320x200（草稿）"};
    int resIdx = 0;
    int best = (int)st.rt_w;
    for (int i = 0; i < 8; i++)
        if (RES_W[i] == (int)st.rt_w) resIdx = i;
        else if (std::abs(RES_W[i] - best) < std::abs(RES_W[resIdx] - best))
            resIdx = i;
    if (ImGui::Combo(T("Render Resolution", "渲染分辨率"), &resIdx,
                     g_lang ? RES_CN : RES_EN, 8)) {
        st.rt_w = RES_W[resIdx];
        st.rt_h = RES_H[resIdx];
        changed = true;
    }
    H("Base internal render resolution before Render Scale. Lower = much "
      "faster on integrated GPUs.",
      "渲染缩放前的基础内部渲染分辨率。越低在集显上越快。");
    ImGui::Separator();

    ImGui::TextUnformatted(T("Light", "灯光"));
    changed |= ImGui::SliderFloat(T("Light X", "灯光 X"), &st.lightX, -10.0f, 10.0f);
    H("Light position X (world space).", "光源位置 X（世界坐标）。");
    changed |= ImGui::SliderFloat(T("Light Y", "灯光 Y"), &st.lightY, -10.0f, 10.0f);
    H("Light position Y (world space).", "光源位置 Y（世界坐标）。");
    changed |= ImGui::SliderFloat(T("Light Z", "灯光 Z"), &st.lightZ, -10.0f, 10.0f);
    H("Light position Z (world space).", "光源位置 Z（世界坐标）。");
    changed |= ImGui::SliderFloat(T("Light Intensity", "灯光强度"), &st.params[23], 0.1f, 8.0f);
    H("Strength of the point light. Affects diffuse, specular and caustics.", "点光源强度。同时影响漫反射、镜面高光和焦散。");
    changed |= color255(T("Light Color", "灯光颜色"), &st.params[24]);
    H("Color of emitted light. Tints the whole scene and caustic blobs.", "光源颜色。给整个场景和焦散光斑染色。");
    changed |= ImGui::Checkbox(T("Show Light", "显示光源"), &st.showLight);
    H("Draw a marker showing the light position over the viewport.", "在视口上绘制光源位置标记。");
    changed |= ImGui::Checkbox(T("Render Light Glow", "渲染灯光光芒"), &st.renderLight);
    H("Render the light as a glowing orb in the image.", "将光源渲染为画面中的发光球体。");
    ImGui::Separator();

    ImGui::TextUnformatted(T("Ground", "地面"));
    changed |= ImGui::SliderFloat(T("Ground Reflectivity", "地面反射率"), &st.params[44], 0.0f, 1.0f);
    H("How much the ground reflects; higher gives mirror-like floor.", "地面反射率；越高地面越接近镜面反射。");
    changed |= color255(T("Ground 1", "地面 1"), &st.params[28]);
    H("Ground quadrant color (x>=0, z>=0).", "地面分区颜色（x>=0, z>=0）。");
    changed |= color255(T("Ground 2", "地面 2"), &st.params[32]);
    H("Ground quadrant color (x<0, z>=0).", "地面分区颜色（x<0, z>=0）。");
    changed |= color255(T("Ground 3", "地面 3"), &st.params[36]);
    H("Ground quadrant color (x<0, z<0).", "地面分区颜色（x<0, z<0）。");
    changed |= color255(T("Ground 4", "地面 4"), &st.params[40]);
    H("Ground quadrant color (x>=0, z<0).", "地面分区颜色（x>=0, z<0）。");
    ImGui::Separator();

    // ---- object / volume module (peer of material, not nested) ----
    ImGui::TextUnformatted(T("Object / Volume", "物体及体积"));
    bool obj_colored = color255(T("Object Color", "物体颜色"), &st.params[56]);
    if (obj_colored) {
        sync_glass_absorption(st, true);
        changed = true;
    }
    H("Base color of the object. For glass it recolors the tinted body.", "物体基础颜色。玻璃材质的颜色会随之变化。");
    int obj_type = (int)st.params[48];
    changed |= ImGui::Combo(T("Type", "类型"), &obj_type, g_lang ? OBJECTS_CN : OBJECTS, 4);
    if (obj_type != (int)st.params[48]) st.params[48] = (float)obj_type;
    H("Object primitive: sphere, cube, cylinder or diamond.", "物体几何体：球体、立方体、圆柱或钻石。");
    switch (obj_type) {
    case 0: // Sphere
        changed |= ImGui::SliderFloat(T("Sphere Radius", "球体半径"), &st.params[52], 0.1f, 4.0f);
        H("Radius of the sphere object.", "球体对象的半径。");
        break;
    case 1: // Cube
        changed |= ImGui::SliderFloat(T("Cube Size", "立方体尺寸"), &st.params[53], 0.1f, 4.0f);
        H("Edge length of the cube object.", "立方体对象的边长。");
        break;
    case 2: // Cylinder
        changed |= ImGui::SliderFloat(T("Cylinder Radius", "圆柱半径"), &st.params[54], 0.1f, 4.0f);
        H("Radius of the cylinder object.", "圆柱对象的半径。");
        changed |= ImGui::SliderFloat(T("Cylinder Height", "圆柱高度"), &st.params[55], 0.1f, 6.0f);
        H("Height of the cylinder object.", "圆柱对象的高度。");
        break;
    case 3: // Diamond: no size parameter
        break;
    }
    ImGui::Separator();

    // ---- material rendering module (peer of object, not nested) ----
    ImGui::TextUnformatted(T("Material Rendering", "材质渲染"));
    static int mat_preset = -1;
    if (ImGui::Combo(T("Material Template", "材质模板"), &mat_preset,
                     g_lang ? MATERIALS_CN : MATERIALS, 6)) {
        float obj[3] = {st.params[56], st.params[57], st.params[58]};
        apply_material_template(st, mat_preset, obj);
        changed = true;
    }
    H("Base material templates (plastic / metal / glass / mirror / emissive). Custom unlocks every parameter.", "基础材质模板（塑料 / 金属 / 玻璃 / 镜面 / 自发光）。自定义解锁全部参数。");

    // ---- per-template parameter visibility ----
    // 0 plastic, 1 metal, 2 glass, 3 mirror, 4 emissive, 5 custom
    bool show_diffuse = (mat_preset == 0 || mat_preset == 5);
    bool show_specular = (mat_preset == 0 || mat_preset == 5);
    bool show_roughness = (mat_preset == 0 || mat_preset == 1 || mat_preset == 3 || mat_preset == 5);
    bool show_reflectivity = (mat_preset == 3 || mat_preset == 5);
    bool show_transparency = (mat_preset == 2 || mat_preset == 5);
    bool show_ior = (mat_preset == 2 || mat_preset == 5);
    bool show_metalness = (mat_preset == 1);
    bool show_emission = (mat_preset == 4 || mat_preset == 5);
    bool show_fresnel = (mat_preset == 1 || mat_preset == 3 || mat_preset == 5);
    bool show_tint = (mat_preset == 2 || mat_preset == 5);

    if (show_diffuse) {
        changed |= ImGui::SliderFloat(T("Diffuse", "漫反射"), &st.params[60], 0.0f, 1.0f);
        H("Lambert diffuse strength. Controls the matte/body brightness.", "朗伯漫反射强度。控制物体本体亮度。");
    }
    if (show_specular) {
        changed |= ImGui::SliderFloat(T("Specular", "镜面高光"), &st.params[61], 0.0f, 1.0f);
        H("Specular highlight strength (Phong).", "镜面高光强度（Phong 光照）。");
    }
    if (show_roughness) {
        changed |= ImGui::SliderFloat(T("Roughness", "粗糙度"), &st.params[62], 0.0f, 1.0f);
        H("Surface roughness. 0 = mirror-sharp reflections.", "表面粗糙度。0 为镜面般清晰反射。");
    }
    if (show_reflectivity) {
        changed |= ImGui::SliderFloat(T("Reflectivity", "反射率"), &st.params[63], 0.0f, 1.0f);
        H("Shares energy into the reflection ray. Base reflectivity.", "将能量分配给反射光线。基础反射率。");
    }
    if (show_transparency) {
        float prev_transp = st.params[64];
        changed |= ImGui::SliderFloat(T("Transparency", "透明度"), &st.params[64], 0.0f, 1.0f);
        H("How much light refracts through the object. >0 turns glass on.", "光线折射穿过物体的比例。大于 0 时变为玻璃。");
        if (st.params[64] != prev_transp) {
            if (st.params[64] > 0.0f && st.params[75] < 0.5f) {
                st.params[72] = 1.0f;
                st.params[75] = 1.0f;
                sync_glass_absorption(st, true);
            }
        }
    }
    if (show_ior) {
        changed |= ImGui::SliderFloat(T("IOR", "折射率"), &st.params[65], 1.0f, 2.5f);
        H("Index of refraction. Bends refracted rays; higher focuses caustics.", "折射率。使折射光线弯曲；越高焦散越聚焦。");
    }
    if (show_metalness) {
        float prev_m = st.params[66];
        changed |= ImGui::SliderFloat(T("Metalness", "金属度"), &st.params[66], 0.0f, 1.0f);
        H("Metalness is a combined control: it raises reflectivity toward full reflection while killing diffuse as it grows.", "金属度是组合参数：增大时反射率逼近全反射，同时漫反射被压掉。");
        if (st.params[66] != prev_m && mat_preset == 1) {
            // Metal template: the metalness slider drives a material combo —            // reflectivity ramps up with metalness and diffuse fades out.
            float m = st.params[66];
            st.params[63] = 0.05f + 0.90f * m;
            st.params[60] = 0.5f * (1.0f - m);
        }
    }
    if (show_emission) {
        changed |= ImGui::SliderFloat(T("Emission", "自发光"), &st.params[67], 0.0f, 2.0f);
        H("Self-emission strength. Makes the object glow with its own color.", "自发光强度。物体按自身颜色发光。");
    }
    if (show_fresnel) {
        bool fresnel = st.params[72] > 0.5f;
        changed |= ImGui::Checkbox(T("Fresnel", "菲涅尔"), &fresnel);
        st.params[72] = fresnel ? 1.0f : 0.0f;
        H("Physical Fresnel: reflections strengthen at grazing angles.", "物理菲涅尔效应：掠射角时反射增强。");
    }
    if (show_tint) {
        float prev_scale = st.glassAbsorptionScale;
        changed |= ImGui::SliderFloat(T("Glass Tint Strength", "玻璃染色强度"), &st.glassAbsorptionScale, 0.0f, 2.0f);
        H("Scales glass absorption: how strongly the object color tints light passed through the glass.", "玻璃吸收强度：物体颜色对穿过玻璃的光线的染色程度。");
        if (st.glassAbsorptionScale != prev_scale && st.params[75] > 0.5f) {
            sync_glass_absorption(st, true);
        }
    }
    ImGui::Separator();

    if (ImGui::Button(T("Reset Params", "重置参数"))) {
        rtcore::reset_params(st);
        changed = true;
    }
    H("Restore all parameters to their defaults.", "将所有参数恢复为默认值。");

    ImGui::SameLine();
    if (ImGui::Button(T("Screenshot", "截图"))) {
        st.screenshotRequested = true;
    }
    H("Save the current view as a BMP file in the working directory.", "把当前画面保存为 BMP 文件（工作目录）。");

    ImGui::SameLine();
    if (ImGui::Button(T("View Mode", "观赏模式"))) {
        st.viewMode = true;
        st.needsRender = true;
    }
    H("Enter view mode: hide the UI, pre-render frames, rotate with WASD / drag, ESC to exit.", "进入观赏模式：隐藏界面、预渲染画面，WASD 或拖拽旋转视角，按 ESC 退出。");

    static float prev_light[3] = {5, 5, 0};
    static float prev_cam[3];
    static bool prev_cam_init = false;
    if (!prev_cam_init) { prev_cam[0]=st.camYaw; prev_cam[1]=st.camPitch; prev_cam[2]=st.camDist; prev_cam_init=true; }

    bool cam_changed = (st.camYaw != prev_cam[0] || st.camPitch != prev_cam[1] || st.camDist != prev_cam[2]);
    if (cam_changed) { prev_cam[0]=st.camYaw; prev_cam[1]=st.camPitch; prev_cam[2]=st.camDist; }

    bool light_changed = (st.lightX != prev_light[0] || st.lightY != prev_light[1] || st.lightZ != prev_light[2]);
    if (light_changed) { prev_light[0]=st.lightX; prev_light[1]=st.lightY; prev_light[2]=st.lightZ; }

    bool samples_changed = ((float)st.samples != prev_samples);
    bool depth_changed = ((float)st.depth != prev_depth);
    if (samples_changed) prev_samples = (float)st.samples;
    if (depth_changed) prev_depth = (float)st.depth;

    if (changed || cam_changed || light_changed || samples_changed || depth_changed) {
        st.needsRender = true;
    }

    ImGui::End();

    // ---- light position indicator (drawn above the 3D viewport) ----
    if (st.showLight) {
        float phi = st.camPitch;
        float theta = st.camYaw;
        float dist = st.camDist;
        float cx = dist * std::sin(phi) * std::cos(theta);
        float cy = dist * std::cos(phi);
        float cz = dist * std::sin(phi) * std::sin(theta);

        float fx = -cx, fy = -cy, fz = -cz;
        float fl = std::sqrt(fx * fx + fy * fy + fz * fz);
        float fxl = fx / fl, fyl = fy / fl, fzl = fz / fl;
        float ux = 0.0f, uy = 1.0f, uz = 0.0f;
        float rx = fyl * uz - fzl * uy;
        float ry = fzl * ux - fxl * uz;
        float rz = fxl * uy - fyl * ux;
        float rl = std::sqrt(rx * rx + ry * ry + rz * rz);
        rx /= rl; ry /= rl; rz /= rl;
        float tx = ry * fzl - rz * fyl;
        float ty = rz * fxl - rx * fzl;
        float tz = rx * fyl - ry * fxl;
        float tl = std::sqrt(tx * tx + ty * ty + tz * tz);
        tx /= tl; ty /= tl; tz /= tl;

        float lx = st.lightX, ly = st.lightY, lz = st.lightZ;
        float dx = lx - cx, dy = ly - cy, dz = lz - cz;
        float fwd_dot = dx * fxl + dy * fyl + dz * fzl;
        float right_dot = dx * rx + dy * ry + dz * rz;
        float up_dot = dx * tx + dy * ty + dz * tz;

        if (fwd_dot > 0.05f) {
            const float fov = 60.0f * 3.14159265f / 180.0f;
            float tan_half = std::tan(fov / 2.0f);
            float aspect = (float)st.rt_w / (float)st.rt_h;
            float ndc_x = right_dot / (fwd_dot * tan_half * aspect);
            float ndc_y = up_dot / (fwd_dot * tan_half);
            ImGuiIO &io = ImGui::GetIO();
            float sx = (ndc_x + 1.0f) * 0.5f * io.DisplaySize.x;
            float sy = (1.0f - ndc_y) * 0.5f * io.DisplaySize.y;
            if (sx >= 0.0f && sx <= io.DisplaySize.x && sy >= 0.0f && sy <= io.DisplaySize.y) {
                ImU32 col = IM_COL32((int)st.params[24], (int)st.params[25],
                                     (int)st.params[26], 255);
                ImDrawList *dl = ImGui::GetForegroundDrawList();
                dl->AddCircleFilled(ImVec2(sx, sy), 8.0f, col, 20);
                dl->AddCircle(ImVec2(sx, sy), 8.0f, IM_COL32(255, 255, 255, 200), 20, 2.0f);
                dl->AddText(ImVec2(sx + 12.0f, sy - 6.0f),
                            IM_COL32(255, 255, 255, 220), T("Light", "光源"));
            }
        }
    }

    // ---- semi-transparent FPS counter + GPU, top-right corner ----
    draw_fps_overlay(st);
}
