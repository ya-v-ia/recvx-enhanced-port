/* The GLSL of the GPU speed probe (gpu_probe.c), apart from it for the Switch 2 build (gs_shaders.h). */
#pragma once

static const char* probe_vs =
    "#version 330 core\n"
    "out vec2 v_uv;\n"
    "void main(){\n"
    "  vec2 c = vec2((gl_VertexID & 1) != 0 ? 1.0 : 0.0, (gl_VertexID & 2) != 0 ? 1.0 : 0.0);\n"
    "  v_uv = c;\n"
    "  gl_Position = vec4(c * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char* probe_fs =
    "#version 330 core\n"
    "uniform sampler2D u_tex;\n"
    "uniform float u_k;\n"
    "in vec2 v_uv;\n"
    "out vec4 o;\n"
    "void main(){\n"
    "  vec4 c = vec4(0.0);\n"
    "  for (int i = 0; i < 8; i++) {\n"
    "    vec2 d = vec2(float(i) * 0.0031 + u_k, float(7 - i) * 0.0017);\n"
    "    vec4 t = texture(u_tex, v_uv * 3.7 + d);\n"
    "    c += t * (0.4 + 0.1 * float(i)) + vec4(dot(t.rgb, vec3(0.299, 0.587, 0.114)) * 0.05);\n"
    "  }\n"
    "  o = c * 0.08;\n"
#ifdef __APPLE__   /* Apple's GPUs shade only the last of several opaque passes over a pixel (1024 passes took as long as
                      one): not with a discard in the shader, though it never happens */
    "  if (c.a < 0.0) discard;\n"
#endif
    "}\n";
