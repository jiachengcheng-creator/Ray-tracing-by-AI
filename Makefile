# Makefile for rt_gui_cpp (MinGW-w64 UCRT64 + Vulkan + GLFW + Dear ImGui)
# Build with: mingw32-make (or make) in the MSYS2 UCRT64 shell.
#
# Default target ("make") builds a single portable exe:
#   build/rt_gui.exe   <- static GLFW + static GCC runtime + embedded shaders
#                          depends only on vulkan-1.dll (GPU driver) + system CRT
# "make dev" builds a dynamic exe that loads shaders from build/shaders/*.spv
# (useful while iterating on the .comp so you don't relink every change).

CXX      := g++
WINDRES  := windres
CXXFLAGS := -std=c++17 -O2 -Wall -Wextra -g -MMD -MP \
            -Ithird_party/imgui -Isrc

RES_OBJ  := build/rt_gui_res.o

IMGUI_SRC := third_party/imgui/imgui.cpp \
             third_party/imgui/imgui_draw.cpp \
             third_party/imgui/imgui_tables.cpp \
             third_party/imgui/imgui_widgets.cpp \
             third_party/imgui/imgui_impl_glfw.cpp \
             third_party/imgui/imgui_impl_vulkan.cpp

SRC := src/main.cpp src/vk_app.cpp src/rt_core.cpp src/imgui_panel.cpp

IMG_OBJ   := $(patsubst third_party/imgui/%.cpp, build/imgui/%.o, $(IMGUI_SRC))
SRC_OBJ   := $(patsubst src/%.cpp, build/%.o, $(SRC))
OBJ       := $(SRC_OBJ) $(IMG_OBJ)

SPV   := build/shaders
GLSLANG := glslangValidator
PY    := python
EMBED := tools/embed_shaders.py

# Auto header dependencies (-MMD -MP) so editing a header rebuilds dependents.
DEPS := $(OBJ:.o=.d)
-include $(DEPS)

.DEFAULT_GOAL := all

.PHONY: all dev clean shaders embed standalone

# ---------------------------------------------------------------------------
# Default: single portable exe.  Everything is static except the Vulkan loader
# (shipped with every GPU driver).  libwinpthread must be force-included with
# --whole-archive because the compiler driver appends its own -lpthread after
# our objects, which would otherwise resolve to the DLL import lib.
# ---------------------------------------------------------------------------
all: build/rt_gui.exe

build/rt_gui.exe: $(OBJ) $(RES_OBJ) | shaders src/shaders_embedded.h
	$(CXX) $(CXXFLAGS) -mwindows -s -static-libgcc -static-libstdc++ -o $@ $(OBJ) $(RES_OBJ) \
	  -Wl,-Bstatic -l:libglfw3.a \
	  -Wl,--whole-archive -l:libwinpthread.a -Wl,--no-whole-archive \
	  -Wl,-Bdynamic -lvulkan-1 -lgdi32 -luser32 -lshell32 -lwinmm

# Dynamic build for shader iteration: loads .spv from build/shaders at runtime.
# Kept as a console app so stderr ([vk] device ...) still shows when running
# from a shell.
dev: build/rt_gui_dev.exe

build/rt_gui_dev.exe: $(OBJ) | shaders
	$(CXX) $(CXXFLAGS) -o $@ $(OBJ) -lglfw3 -lvulkan-1 -lgdi32 -luser32 -lshell32 -lwinmm

build/%.o: src/%.cpp
	@if not exist build mkdir build
	$(CXX) $(CXXFLAGS) -c $< -o $@

build/imgui/%.o: third_party/imgui/%.cpp
	@if not exist build mkdir build
	@if not exist build\imgui mkdir build\imgui
	$(CXX) $(CXXFLAGS) -c $< -o $@

build/rt_gui_res.o: assets/rt_gui.rc assets/rt_gui.ico
	@if not exist build mkdir build
	$(WINDRES) $< -o $@

# ---- Shaders: .spv for the dev build + regenerated embedded header ----
shaders: $(SPV)/rt_render.comp.spv $(SPV)/rt_render_hw.comp.spv \
         $(SPV)/screen.vert.spv $(SPV)/screen.frag.spv

$(SPV)/rt_render.comp.spv: shaders/rt_render.comp
	@if not exist $(SPV) mkdir $(SPV)
	$(GLSLANG) -V $< -o $@

# Hardware ray tracing: same source, ray query intersection enabled by macro.
$(SPV)/rt_render_hw.comp.spv: shaders/rt_render.comp
	@if not exist $(SPV) mkdir $(SPV)
	$(GLSLANG) -V --target-env vulkan1.2 -DHW_RT=1 $< -o $@

$(SPV)/screen.vert.spv: shaders/screen.vert
	@if not exist $(SPV) mkdir $(SPV)
	$(GLSLANG) -V $< -o $@

$(SPV)/screen.frag.spv: shaders/screen.frag
	@if not exist $(SPV) mkdir $(SPV)
	$(GLSLANG) -V $< -o $@

# Re-bake the SPIR-V bytes into src/shaders_embedded.h whenever any shader
# source (or the script) is newer than the header.  The .spv files must be
# (re)built first so embed_shaders.py can read them.
src/shaders_embedded.h: $(SPV)/rt_render.comp.spv $(SPV)/rt_render_hw.comp.spv \
                         $(SPV)/screen.vert.spv $(SPV)/screen.frag.spv $(EMBED)
	$(PY) $(EMBED)

clean:
	-del /q build\*.o build\*.exe build\*.d 2>nul
	-rmdir /s /q build\imgui build\shaders 2>nul
