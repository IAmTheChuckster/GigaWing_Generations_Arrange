# A new title for the Xbox 360, built with xsdk (AGENTS.md has the commands and the rules). Rename title below to the
# title's own name: the .xex and its log are named after the target.
cmake_minimum_required(VERSION 3.25)
project(gwg_engine C ASM)

add_executable(gwg_engine main.c vectors.c platform.c dxsup.c menu.c dshow.c d3d8.c d3dshader.c jit.S)
set_target_properties(gwg_engine PROPERTIES C_STANDARD 17 C_EXTENSIONS ON)
target_compile_options(gwg_engine PRIVATE -Wall -Wextra -Werror)
# GLSL and HLSL shaders go through xsdk_add_shaders(title shader.vert shader.frag shader_vs.hlsl shader_ps.hlsl), which
# writes title_shaders.h.
xsdk_add_xex(gwg_engine)
