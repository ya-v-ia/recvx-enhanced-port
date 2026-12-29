// Switch 2: imgui_impl_opengl3's place, on the GL subset of gl_drako.c with a shader compiled ahead
// (imgui_drako_shaders.h): the same functions, so overlay.cpp stays as it is.
#include "imgui.h"
#include "imgui_impl_opengl3.h"
extern "C" {
#include "../src/render/gl_loader.h"
}
#include "gl_drako.h"
#include "imgui_drako_shaders.h"
#include <stddef.h>

static GLuint prog, vao, vbo, ibo;
static GLint u_xf, u_tex;
static void restore() { gl_drako_restore(); gl_state_forget(); }   // (gl_loader.c keeps what it set last)

bool ImGui_ImplOpenGL3_Init(const char*)
{
    ImGuiIO& io = ImGui::GetIO();
    const char* src[2] = { imgui_vs, imgui_fs };
    GLint ok;
    gl_drako_save();
    prog = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(s, 1, &src[i], nullptr);
        glAttachShader(prog, s);
    }
    glLinkProgram(prog);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) { restore(); return false; }
    u_xf = glGetUniformLocation(prog, "u_xf");
    u_tex = glGetUniformLocation(prog, "u_tex");
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ibo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(ImDrawVert), (void*)offsetof(ImDrawVert, pos));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(ImDrawVert), (void*)offsetof(ImDrawVert, uv));
    glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(ImDrawVert), (void*)offsetof(ImDrawVert, col));
    for (GLuint i = 0; i < 3; i++) glEnableVertexAttribArray(i);
    restore();
    io.BackendRendererName = "gl_drako";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures;
    return true;
}

void ImGui_ImplOpenGL3_Shutdown() {}   // at exit, with the device
void ImGui_ImplOpenGL3_NewFrame() {}
bool ImGui_ImplOpenGL3_CreateDeviceObjects() { return prog != 0; }
void ImGui_ImplOpenGL3_DestroyDeviceObjects() {}

void ImGui_ImplOpenGL3_UpdateTexture(ImTextureData* tex)
{
    GLuint id = (GLuint)(intptr_t)tex->TexID;
    if (tex->Status == ImTextureStatus_WantCreate) {
        IM_ASSERT(tex->Format == ImTextureFormat_RGBA32);
        glGenTextures(1, &id);
        glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tex->Width, tex->Height, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex->GetPixels());
        tex->SetTexID((ImTextureID)(intptr_t)id);
        tex->SetStatus(ImTextureStatus_OK);
    } else if (tex->Status == ImTextureStatus_WantUpdates) {
        glBindTexture(GL_TEXTURE_2D, id);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, tex->Width);
        for (const ImTextureRect& r : tex->Updates)
            glTexSubImage2D(GL_TEXTURE_2D, 0, r.x, r.y, r.w, r.h, GL_RGBA, GL_UNSIGNED_BYTE, tex->GetPixelsAt(r.x, r.y));
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        tex->SetStatus(ImTextureStatus_OK);
    } else if (tex->Status == ImTextureStatus_WantDestroy && tex->UnusedFrames > 0) {
        glDeleteTextures(1, &id);
        tex->SetTexID(ImTextureID_Invalid);
        tex->SetStatus(ImTextureStatus_Destroyed);
    }
}

void ImGui_ImplOpenGL3_RenderDrawData(ImDrawData* dd)
{
    const ImVec2 pos = dd->DisplayPos, size = dd->DisplaySize, scale = dd->FramebufferScale;
    const int w = (int)(size.x * scale.x), h = (int)(size.y * scale.y);
    if (w <= 0 || h <= 0) return;
    gl_drako_save();
    if (dd->Textures)
        for (ImTextureData* t : *dd->Textures) if (t->Status != ImTextureStatus_OK) ImGui_ImplOpenGL3_UpdateTexture(t);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisable(GL_CLIP_DISTANCE0);
    glDisable(GL_CLIP_DISTANCE1);
    glViewport(0, 0, w, h);
    glUseProgram(prog);
    glUniform1i(u_tex, 0);
    glUniform4f(u_xf, 2.0f / size.x, -2.0f / size.y, -1.0f - pos.x * 2.0f / size.x, 1.0f + pos.y * 2.0f / size.y);
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    for (const ImDrawList* dl : dd->CmdLists) {
        if (!dl->IdxBuffer.Size) continue;
        glBufferData(GL_ARRAY_BUFFER, dl->VtxBuffer.size_in_bytes(), dl->VtxBuffer.Data, GL_STREAM_DRAW);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, dl->IdxBuffer.size_in_bytes(), dl->IdxBuffer.Data, GL_STREAM_DRAW);
        for (const ImDrawCmd& c : dl->CmdBuffer) {
            if (c.UserCallback) { if (c.UserCallback != ImDrawCallback_ResetRenderState) c.UserCallback(dl, &c); continue; }
            const int x0 = (int)((c.ClipRect.x - pos.x) * scale.x), y0 = (int)((c.ClipRect.y - pos.y) * scale.y);
            const int x1 = (int)((c.ClipRect.z - pos.x) * scale.x), y1 = (int)((c.ClipRect.w - pos.y) * scale.y);
            if (x1 <= x0 || y1 <= y0) continue;
            glScissor(x0, h - y1, x1 - x0, y1 - y0);
            glBindTexture(GL_TEXTURE_2D, (GLuint)(intptr_t)c.GetTexID());
            gl_drako_elements(GL_TRIANGLES, (GLsizei)c.ElemCount, GL_UNSIGNED_SHORT, (void*)(c.IdxOffset * sizeof(ImDrawIdx)), (GLint)c.VtxOffset);
        }
    }
    restore();
}
static_assert(sizeof(ImDrawIdx) == 2, "gl_drako.c draws 16-bit indices");
