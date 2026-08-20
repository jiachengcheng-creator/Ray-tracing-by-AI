#pragma once
// rt_core.h - scene/camera math ported from guangying3_taichi.py build_scene().
// Fills the 104-float uniform array used by the compute shader.

#include "vk_app.h"
#include <cmath>

namespace rtcore {

// Update u[0..17] camera block + u[100..103] size/seed from current cam state.
void update_camera(AppState &st, int rt_w, int rt_h, float seed);

// Default scene params matching build_scene() defaults (kept for panel reset).
void reset_params(AppState &st);

} // namespace rtcore