#include "rt_core.h"
#include <cstring>

namespace rtcore {

// Layout of params[] is documented in rt_render.comp.  This is a direct port
// of build_scene() in guangying3_taichi.py.  All colors 0..255 scale.
void reset_params(AppState &st) {
    st.camYaw = 0.78f;      // theta in the Python build (pi/4)
    st.camPitch = 0.80f;    // phi (pi/4)
    st.camDist = 8.0f;
    st.lightX = 5.0f; st.lightY = 5.0f; st.lightZ = 0.0f;
    st.exposure = 1.0f;
    st.samples = 4;
    st.depth = 8;

    float *p = st.params;
    std::memset(p, 0, sizeof(st.params));

    // light
    p[20] = st.lightX; p[21] = st.lightY; p[22] = st.lightZ;
    p[23] = 2.0f;                 // light_intensity
    p[24] = 255.0f; p[25] = 255.0f; p[26] = 255.0f;  // lightColor

    // ground quadrants (#6b6bff, #6bff6b, #ff6bff, #ffff6b)
    p[28] = 107.0f; p[29] = 107.0f; p[30] = 255.0f;
    p[32] = 107.0f; p[33] = 255.0f; p[34] = 107.0f;
    p[36] = 255.0f; p[37] = 107.0f; p[38] = 255.0f;
    p[40] = 255.0f; p[41] = 255.0f; p[42] = 107.0f;
    p[44] = 0.1f;                 // groundReflectivity

    p[48] = 0.0f;                 // objType: sphere
    p[52] = 1.5f;                 // sphere radius
    p[53] = 1.5f;                 // cube size
    p[54] = 1.0f;                 // cyl radius
    p[55] = 2.0f;                 // cyl height

    p[56] = 255.0f; p[57] = 107.0f; p[58] = 107.0f;  // mainColor (salmon)

    p[60] = 0.9f;                 // diffuse
    p[61] = 0.1f;                 // specular
    p[62] = 0.8f;                 // roughness
    p[63] = 0.05f;                // reflectivity
    p[64] = 0.0f;                 // transparency
    p[65] = 1.5f;                 // ior
    p[66] = 0.0f;                 // metalness
    p[67] = 0.0f;                 // emission
    p[68] = 0.0f; p[69] = 0.0f; p[70] = 0.0f;  // emissionColor
    p[72] = 0.0f;                 // fresnel
    p[73] = 0.0f;                 // hasReflColor
    p[74] = 0.0f;                 // hasUserColor
    p[75] = 0.0f;                 // hasAbsorption
    p[76] = 0.5f;                 // causticsGlobal (reference slider default)
    p[77] = 0.0f;                 // causticsMaterial
    p[80] = 0.0f; p[81] = 0.0f; p[82] = 0.0f;    // specularColor
    p[84] = 0.0f; p[85] = 0.0f; p[86] = 0.0f;    // reflectionColor
    p[88] = 0.0f; p[89] = 0.0f; p[90] = 0.0f;    // userColor
    p[92] = 0.0f; p[93] = 0.0f; p[94] = 0.0f;    // absorption

    p[96] = float(st.depth);
    p[97] = float(st.samples);
    p[98] = 0.0f;                 // algorithm: path tracing
    p[99] = st.exposure;
    p[103] = st.renderLight ? 1.0f : 0.0f;  // render light orb
    // p[100..103] set by update_camera
}

void update_camera(AppState &st, int rt_w, int rt_h, float seed) {
    // Rebuild params fully each call so panel edits to params[] that mirror
    // Python's Params.write_uniforms semantics are respected.
    float *p = st.params;

    float phi = st.camPitch;
    float theta = st.camYaw;
    float dist = st.camDist;
    float target[3] = {0.0f, 0.0f, 0.0f};

    float pos[3] = {
        target[0] + dist * std::sin(phi) * std::cos(theta),
        target[1] + dist * std::cos(phi),
        target[2] + dist * std::sin(phi) * std::sin(theta),
    };
    float fx = target[0] - pos[0];
    float fy = target[1] - pos[1];
    float fz = target[2] - pos[2];
    float fl = std::sqrt(fx * fx + fy * fy + fz * fz);
    float fwd[3] = {fx / fl, fy / fl, fz / fl};

    float up_vec[3] = {0.0f, 1.0f, 0.0f};
    float right[3] = {
        fwd[1] * up_vec[2] - fwd[2] * up_vec[1],
        fwd[2] * up_vec[0] - fwd[0] * up_vec[2],
        fwd[0] * up_vec[1] - fwd[1] * up_vec[0],
    };
    float rl = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
    right[0] /= rl; right[1] /= rl; right[2] /= rl;

    float up[3] = {
        right[1] * fwd[2] - right[2] * fwd[1],
        right[2] * fwd[0] - right[0] * fwd[2],
        right[0] * fwd[1] - right[1] * fwd[0],
    };

    const float fov = 60.0f * 3.14159265358979f / 180.0f;
    p[0] = pos[0]; p[1] = pos[1]; p[2] = pos[2];
    p[4] = fwd[0]; p[5] = fwd[1]; p[6] = fwd[2];
    p[8] = right[0]; p[9] = right[1]; p[10] = right[2];
    p[12] = up[0]; p[13] = up[1]; p[14] = up[2];
    p[16] = std::tan(fov / 2.0f);
    p[17] = float(rt_w) / float(rt_h);

    p[20] = st.lightX; p[21] = st.lightY; p[22] = st.lightZ;

    p[96] = float(st.depth);
    p[97] = float(st.samples);
    p[99] = st.exposure;
    p[100] = float(rt_w);
    p[101] = float(rt_h);
    p[102] = seed;
    p[103] = st.renderLight ? 1.0f : 0.0f;
}

} // namespace rtcore