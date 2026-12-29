/* gl_drako.c: the overlay's renderer (imgui_drako.cpp) draws between two of these */
#pragma once
/* what this renderer does not use of gl_drako.c's subset (gl_loader.h has the rest) */
#define GL_LINEAR_MIPMAP_LINEAR 0x2703
#define GL_TEXTURE_MAX_LEVEL 0x813D
#define GL_TEXTURE_MAX_ANISOTROPY 0x84FE
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#ifdef __cplusplus
extern "C" {
#endif
void gl_drako_save(void);      /* keep the GL state (bindings, enables, blending...) */
void gl_drako_elements(GLenum mode, GLsizei count, GLenum type, const void* indices, GLint basevertex);   /* glDrawElementsBaseVertex */
void gl_drako_restore(void);   /* put it back */
#ifdef __cplusplus
}
#endif
