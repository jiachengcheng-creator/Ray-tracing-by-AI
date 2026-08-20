#pragma once
// imgui_panel.h - Dear ImGui control panel.
#include "vk_app.h"

// Configures ImGui style + fonts (scalable font size to fix "small text").
void imgui_init_style(float font_size_px);

// Builds the panel UI; writes into st and sets st.needsRender when any param
// that requires a re-render changed.  Called inside the ImGui frame between
// ImGui::NewFrame() and ImGui::Render().
void imgui_panel(AppState &st);