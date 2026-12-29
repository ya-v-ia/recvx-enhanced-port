/* The ImGui renderer's program (imgui_drako.cpp); pc/tools/dump_shaders.c compiles it ahead with the rest. */
#pragma once
static const char* imgui_vs =
    "#version 330 core\n"
    "layout(location=0) in vec2 a_pos; layout(location=1) in vec2 a_uv; layout(location=2) in vec4 a_col;\n"
    "uniform vec4 u_xf; out vec2 v_uv; out vec4 v_col;\n"   /* scale, offset: ImGui's coordinates to clip space */
    "void main(){ v_uv = a_uv; v_col = a_col; gl_Position = vec4(a_pos * u_xf.xy + u_xf.zw, 0.0, 1.0); }\n";
static const char* imgui_fs =
    "#version 330 core\n"
    "in vec2 v_uv; in vec4 v_col; uniform sampler2D u_tex; out vec4 o;\n"
    "void main(){ o = v_col * texture(u_tex, v_uv); }\n";
