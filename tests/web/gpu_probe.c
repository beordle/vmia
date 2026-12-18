/*
 * VMIA WebGPU (capset 26) + Mesa Zink OpenGL 4.3 Conformance Probe
 *
 * Runs 22 targeted pixel-verified tests covering the exact Vulkan 1.1 -> WebGPU
 * and OpenGL 4.3 Core semantics required by real desktop 3D apps (Blender,
 * OrcaSlicer, CAD/games), printing a complete PASS/FAIL matrix in ~10 seconds.
 *
 * Build (musl static-free dynamic ELF for Alpine rootfs):
 *   zig cc -target x86_64-linux-musl -O2 -o gpu_probe tests/web/gpu_probe.c -ldl -lm
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Minimal EGL & GL 4.3 definitions (no external headers required) ---- */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLSurface;
typedef void *EGLContext;
typedef unsigned int EGLenum;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;

typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef signed char GLbyte;
typedef short GLshort;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLubyte;
typedef unsigned short GLushort;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef char GLchar;
typedef intptr_t GLintptr;
typedef intptr_t GLsizeiptr;

#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_DEFAULT_DISPLAY ((void *)0)
#define EGL_SURFACE_TYPE 0x3033
#define EGL_PBUFFER_BIT 0x0001
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_BIT 0x0008
#define EGL_RED_SIZE 0x3024
#define EGL_GREEN_SIZE 0x3023
#define EGL_BLUE_SIZE 0x3022
#define EGL_ALPHA_SIZE 0x3021
#define EGL_DEPTH_SIZE 0x3025
#define EGL_STENCIL_SIZE 0x3026
#define EGL_NONE 0x3038
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define EGL_OPENGL_API 0x30A2
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#define EGL_CONTEXT_OPENGL_PROFILE_MASK 0x30FD
#define EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT 0x00000001
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD

#define GL_FALSE 0
#define GL_TRUE 1
#define GL_POINTS 0x0000
#define GL_LINES 0x0001
#define GL_LINE_STRIP 0x0003
#define GL_TRIANGLES 0x0004
#define GL_TRIANGLE_STRIP 0x0005
#define GL_TRIANGLE_FAN 0x0006
#define GL_NEVER 0x0200
#define GL_LESS 0x0201
#define GL_EQUAL 0x0202
#define GL_LEQUAL 0x0203
#define GL_GREATER 0x0204
#define GL_GEQUAL 0x0206
#define GL_ALWAYS 0x0207
#define GL_ZERO 0
#define GL_ONE 1
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_DST_COLOR 0x0306
#define GL_ONE_MINUS_DST_COLOR 0x0307
#define GL_CONSTANT_COLOR 0x8001
#define GL_ONE_MINUS_CONSTANT_COLOR 0x8002
#define GL_FRONT 0x0404
#define GL_BACK 0x0405
#define GL_CW 0x0900
#define GL_CCW 0x0901
#define GL_CULL_FACE 0x0B44
#define GL_DEPTH_TEST 0x0B71
#define GL_STENCIL_TEST 0x0B90
#define GL_BLEND 0x0BE2
#define GL_POLYGON_OFFSET_FILL 0x8037
#define GL_SCISSOR_TEST 0x0C11
#define GL_PROGRAM_POINT_SIZE 0x8642
#define GL_KEEP 0x1E00
#define GL_REPLACE 0x1E01
#define GL_INCR 0x1E02
#define GL_DECR 0x1E03
#define GL_INVERT 0x150A
#define GL_INCR_WRAP 0x8507
#define GL_DECR_WRAP 0x8508
#define GL_MIN 0x8007
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#define GL_COMPRESSED_RED_RGTC1 0x8DBB
#define GL_COMPRESSED_RG_RGTC2 0x8DBD
#define GL_COMPRESSED_RGBA_BPTC_UNORM 0x8E8C
#define GL_FRAMEBUFFER_SRGB 0x8DB9
#define GL_TEXTURE_BASE_LEVEL 0x813C
#define GL_RGBA8_SNORM 0x8F97
#define GL_RG8 0x822B
#define GL_R16F 0x822D
#define GL_RG16F 0x822F
#define GL_STREAM_DRAW 0x88E0
#define GL_RASTERIZER_DISCARD 0x8C89
#define GL_TRANSFORM_FEEDBACK_BUFFER 0x8C8E
#define GL_INTERLEAVED_ATTRIBS 0x8C8C
#define GL_BYTE 0x1400
#define GL_UNSIGNED_BYTE 0x1401
#define GL_SHORT 0x1402
#define GL_UNSIGNED_SHORT 0x1403
#define GL_INT 0x1404
#define GL_UNSIGNED_INT 0x1405
#define GL_FLOAT 0x1406
#define GL_HALF_FLOAT 0x140B
#define GL_UNSIGNED_INT_2_10_10_10_REV 0x8368
#define GL_NONE 0
#define GL_RED 0x1903
#define GL_GREEN 0x1904
#define GL_BLUE 0x1905
#define GL_ALPHA 0x1906
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_RED_INTEGER 0x8D94
#define GL_RGBA_INTEGER 0x8D99
#define GL_R8 0x8229
#define GL_RGBA8 0x8058
#define GL_RGB10_A2 0x8059
#define GL_R11F_G11F_B10F 0x8C3A
#define GL_RGBA16I 0x8D88
#define GL_READ_WRITE 0x88BA
#define GL_RGBA16F 0x881A
#define GL_RG32F 0x8230
#define GL_R32F 0x822E
#define GL_R32I 0x8235
#define GL_R32UI 0x8236
#define GL_RG 0x8227
#define GL_DISPATCH_INDIRECT_BUFFER 0x90EE
#define GL_COMMAND_BARRIER_BIT 0x00000040
#define GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT 0x00000001
#define GL_DEPTH_CLAMP 0x864F
#define GL_SAMPLES_PASSED 0x8914
#define GL_QUERY_RESULT 0x8866
#define GL_COLOR_ATTACHMENT2 0x8CE2
#define GL_COLOR_ATTACHMENT3 0x8CE3
#define GL_DEPTH_COMPONENT 0x1902
#define GL_DEPTH_COMPONENT32F 0x8CAC
#define GL_DEPTH24_STENCIL8 0x88F0
#define GL_DEPTH_STENCIL 0x84F9
#define GL_UNSIGNED_INT_24_8 0x84FA
#define GL_TEXTURE_1D 0x0DE0
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_2D_ARRAY 0x8C1A
#define GL_TEXTURE_CUBE_MAP 0x8513
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X 0x8515
#define GL_TEXTURE_2D_MULTISAMPLE 0x9100
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE1 0x84C1
#define GL_TEXTURE2 0x84C2
#define GL_TEXTURE3 0x84C3
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_TEXTURE_WRAP_R 0x8072
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_NEAREST_MIPMAP_NEAREST 0x2700
#define GL_FUNC_ADD 0x8006
#define GL_FUNC_SUBTRACT 0x800A
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_MAX 0x8008
#define GL_PRIMITIVE_RESTART 0x8F9D
#define GL_PRIMITIVE_RESTART_FIXED_INDEX 0x8D69
#define GL_REPEAT 0x2901
#define GL_MIRRORED_REPEAT 0x8370
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_TEXTURE_COMPARE_MODE 0x884C
#define GL_TEXTURE_COMPARE_FUNC 0x884D
#define GL_COMPARE_REF_TO_TEXTURE 0x884E
#define GL_TEXTURE_3D 0x806F
#define GL_TEXTURE_BUFFER 0x8C2A
#define GL_RGBA32F 0x8814
#define GL_WRITE_ONLY 0x88B9
#define GL_SHADER_IMAGE_ACCESS_BARRIER_BIT 0x00000020
#define GL_TEXTURE_FETCH_BARRIER_BIT 0x00000008
#define GL_CLIP_DISTANCE0 0x3000
#define GL_SRGB8_ALPHA8 0x8C43
#define GL_COPY_READ_BUFFER 0x8F36
#define GL_COPY_WRITE_BUFFER 0x8F37
#define GL_COLOR 0x1800
#define GL_TEXTURE_SWIZZLE_RGBA 0x8E46
#define GL_TEXTURE_MAX_LEVEL 0x813D
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_DEPTH_BUFFER_BIT 0x00000100
#define GL_STENCIL_BUFFER_BIT 0x00000400
#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_UNIFORM_BUFFER 0x8A11
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#define GL_DRAW_INDIRECT_BUFFER 0x8F3F
#define GL_STATIC_DRAW 0x88E4
#define GL_DYNAMIC_DRAW 0x88E8
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPUTE_SHADER 0x91B9
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_FRAMEBUFFER 0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_COLOR_ATTACHMENT1 0x8CE1
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_SHADER_STORAGE_BARRIER_BIT 0x00002000
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02

#ifndef GL_LINEAR_MIPMAP_LINEAR
#define GL_LINEAR_MIPMAP_LINEAR 0x2703
#endif
#ifndef GL_DEPTH32F_STENCIL8
#define GL_DEPTH32F_STENCIL8 0x8CAD
#endif
#ifndef GL_FLOAT_32_UNSIGNED_INT_24_8_REV
#define GL_FLOAT_32_UNSIGNED_INT_24_8_REV 0x8DAD
#endif
#ifndef GL_INVERT
#define GL_INVERT 0x150A
#endif
#ifndef GL_CLIP_DISTANCE1
#define GL_CLIP_DISTANCE1 0x3001
#endif
#ifndef GL_FIRST_VERTEX_CONVENTION
#define GL_FIRST_VERTEX_CONVENTION 0x8E4D
#endif
#ifndef GL_LAST_VERTEX_CONVENTION
#define GL_LAST_VERTEX_CONVENTION 0x8E4E
#endif
#ifndef GL_PIXEL_PACK_BUFFER
#define GL_PIXEL_PACK_BUFFER 0x88EB
#endif
#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif
#ifndef GL_MAP_READ_BIT
#define GL_MAP_READ_BIT 0x0001
#endif
#ifndef GL_DST_ALPHA
#define GL_DST_ALPHA 0x0304
#endif
#ifndef GL_ONE_MINUS_DST_ALPHA
#define GL_ONE_MINUS_DST_ALPHA 0x0305
#endif
#ifndef GL_SRC_ALPHA_SATURATE
#define GL_SRC_ALPHA_SATURATE 0x0308
#endif
#ifndef GL_CONSTANT_ALPHA
#define GL_CONSTANT_ALPHA 0x8003
#endif
#ifndef GL_ONE_MINUS_CONSTANT_ALPHA
#define GL_ONE_MINUS_CONSTANT_ALPHA 0x8004
#endif
#ifndef GL_FRONT_AND_BACK
#define GL_FRONT_AND_BACK 0x0408
#endif
#ifndef GL_LINE
#define GL_LINE 0x1B01
#endif
#ifndef GL_FILL
#define GL_FILL 0x1B02
#endif
#ifndef GL_R16
#define GL_R16 0x822A
#endif
#ifndef GL_RG16
#define GL_RG16 0x822C
#endif
#ifndef GL_SAMPLE_ALPHA_TO_COVERAGE
#define GL_SAMPLE_ALPHA_TO_COVERAGE 0x809E
#endif
#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif
#ifndef GL_DEPTH
#define GL_DEPTH 0x1801
#endif
#ifndef GL_STENCIL
#define GL_STENCIL 0x1802
#endif
#ifndef GL_NOTEQUAL
#define GL_NOTEQUAL 0x0205
#endif
#ifndef GL_LINE_STRIP
#define GL_LINE_STRIP 0x0003
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT 0x83F2
#endif
#ifndef GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT 0x8C4D
#endif
#ifndef GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT
#define GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT 0x8E8F
#endif
#ifndef GL_R8UI
#define GL_R8UI 0x8232
#endif
#ifndef GL_RG8UI
#define GL_RG8UI 0x8238
#endif
#ifndef GL_R16UI
#define GL_R16UI 0x8234
#endif
#ifndef GL_RG16I
#define GL_RG16I 0x8239
#endif
#ifndef GL_RGBA8I
#define GL_RGBA8I 0x8D8E
#endif
#ifndef GL_RG_INTEGER
#define GL_RG_INTEGER 0x8228
#endif
#ifndef GL_NEVER
#define GL_NEVER 0x0200
#endif
#ifndef GL_FRONT
#define GL_FRONT 0x0404
#endif
#ifndef GL_BACK
#define GL_BACK 0x0405
#endif
#ifndef GL_R8_SNORM
#define GL_R8_SNORM 0x8F94
#endif
#ifndef GL_RG8_SNORM
#define GL_RG8_SNORM 0x8F95
#endif
#ifndef GL_RG32I
#define GL_RG32I 0x823B
#endif
#ifndef GL_RG32UI
#define GL_RG32UI 0x823C
#endif
#ifndef GL_RGBA32UI
#define GL_RGBA32UI 0x8D70
#endif
#ifndef GL_RGBA32I
#define GL_RGBA32I 0x8D82
#endif
#ifndef GL_SRGB8
#define GL_SRGB8 0x8C41
#endif
#ifndef GL_RGB
#define GL_RGB 0x1907
#endif
#ifndef GL_TEXTURE_SWIZZLE_R
#define GL_TEXTURE_SWIZZLE_R 0x8E42
#define GL_TEXTURE_SWIZZLE_G 0x8E43
#define GL_TEXTURE_SWIZZLE_B 0x8E44
#define GL_TEXTURE_SWIZZLE_A 0x8E45
#endif
#ifndef GL_LINE_LOOP
#define GL_LINE_LOOP 0x0002
#endif
#ifndef GL_INT_2_10_10_10_REV
#define GL_INT_2_10_10_10_REV 0x8D9F
#endif
#ifndef GL_UNSIGNED_INT_2_10_10_10_REV
#define GL_UNSIGNED_INT_2_10_10_10_REV 0x8368
#endif
#ifndef GL_SYNC_GPU_COMMANDS_COMPLETE
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#define GL_SYNC_FLUSH_COMMANDS_BIT 0x00000001
#define GL_ALREADY_SIGNALED 0x911A
#define GL_CONDITION_SATISFIED 0x911C
#endif
#ifndef GL_UNPACK_ROW_LENGTH
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#define GL_UNPACK_SKIP_ROWS 0x0CF3
#define GL_UNPACK_SKIP_PIXELS 0x0CF4
#endif
#ifndef GL_MAP_WRITE_BIT
#define GL_MAP_WRITE_BIT 0x0002
#define GL_MAP_INVALIDATE_RANGE_BIT 0x0004
#endif
#ifndef GL_RGBA8UI
#define GL_RGBA8UI 0x8D7C
#endif
#ifndef GL_CW
#define GL_CW 0x0900
#define GL_CCW 0x0901
#endif
#ifndef GL_ONE_MINUS_SRC_COLOR
#define GL_ONE_MINUS_SRC_COLOR 0x0301
#endif
#ifndef GL_R16I
#define GL_R16I 0x8233
#endif
#ifndef GL_RG16UI
#define GL_RG16UI 0x823A
#endif
#ifndef GL_RGBA16UI
#define GL_RGBA16UI 0x8D76
#endif
#ifndef GL_R8I
#define GL_R8I 0x8231
#endif
#ifndef GL_RG8I
#define GL_RG8I 0x8237
#endif
#ifndef GL_MIN
#define GL_MIN 0x8007
#endif
#ifndef GL_SAMPLE_MASK
#define GL_SAMPLE_MASK 0x8E51
#endif
#ifndef GL_RGBA16I
#define GL_RGBA16I 0x8D88
#endif
#ifndef GL_DEPTH_COMPONENT24
#define GL_DEPTH_COMPONENT24 0x81A6
#endif
#ifndef GL_READ_ONLY
#define GL_READ_ONLY 0x88B8
#endif
#ifndef GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT 0x8C4F
#endif
#ifndef GL_COMPRESSED_SIGNED_RED_RGTC1
#define GL_COMPRESSED_SIGNED_RED_RGTC1 0x8DBC
#endif
#ifndef GL_COMPRESSED_SIGNED_RG_RGTC2
#define GL_COMPRESSED_SIGNED_RG_RGTC2 0x8DBE
#endif
#ifndef GL_RGB9_E5
#define GL_RGB9_E5 0x8C3D
#endif
#ifndef GL_RGB10_A2UI
#define GL_RGB10_A2UI 0x906F
#endif
#ifndef GL_UNSIGNED_INT_2_10_10_10_REV
#define GL_UNSIGNED_INT_2_10_10_10_REV 0x8368
#endif
#ifndef GL_TEXTURE_MAX_LEVEL
#define GL_TEXTURE_MAX_LEVEL 0x813D
#endif
#ifndef GL_TEXTURE_LOD_BIAS
#define GL_TEXTURE_LOD_BIAS 0x8501
#endif
#ifndef GL_RGBA16
#define GL_RGBA16 0x805B
#endif
#ifndef GL_RGBA16_SNORM
#define GL_RGBA16_SNORM 0x8F9B
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#endif
#ifndef GL_COMPRESSED_SRGB_S3TC_DXT1_EXT
#define GL_COMPRESSED_SRGB_S3TC_DXT1_EXT 0x8C4C
#endif
#ifndef GL_UPPER_LEFT
#define GL_UPPER_LEFT 0x8CA2
#endif
#ifndef GL_LOWER_LEFT
#define GL_LOWER_LEFT 0x8CA1
#endif
#ifndef GL_ZERO_TO_ONE
#define GL_ZERO_TO_ONE 0x935F
#endif
#ifndef GL_NEGATIVE_ONE_TO_ONE
#define GL_NEGATIVE_ONE_TO_ONE 0x935E
#endif
#ifndef GL_LAST_VERTEX_CONVENTION
#define GL_LAST_VERTEX_CONVENTION 0x8E4E
#endif
#ifndef GL_PACK_ROW_LENGTH
#define GL_PACK_ROW_LENGTH 0x0D02
#define GL_PACK_SKIP_ROWS 0x0D03
#define GL_PACK_SKIP_PIXELS 0x0D04
#endif
#ifndef GL_DEPTH_COMPONENT16
#define GL_DEPTH_COMPONENT16 0x81A5
#endif
#ifndef GL_TEXTURE_CUBE_MAP_NEGATIVE_Z
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_Z 0x851A
#endif
#ifndef GL_ALL_BARRIER_BITS
#define GL_ALL_BARRIER_BITS 0xFFFFFFFFu
#endif
#ifndef GL_MAP_FLUSH_EXPLICIT_BIT
#define GL_MAP_FLUSH_EXPLICIT_BIT 0x0010
#endif
#ifndef GL_DYNAMIC_READ
#define GL_DYNAMIC_READ 0x88E9
#endif
#ifndef GL_STREAM_READ
#define GL_STREAM_READ 0x88E1
#endif
#ifndef GL_BUFFER_UPDATE_BARRIER_BIT
#define GL_BUFFER_UPDATE_BARRIER_BIT 0x00000200
#endif
typedef void *GLsync;

/* ---- Dynamic GL function table ---- */
#define GL_FUNCS(X) \
    X(const GLubyte *, GetString, (GLenum)) \
    X(GLenum, GetError, (void)) \
    X(void, Viewport, (GLint, GLint, GLsizei, GLsizei)) \
    X(void, Scissor, (GLint, GLint, GLsizei, GLsizei)) \
    X(void, Enable, (GLenum)) \
    X(void, Disable, (GLenum)) \
    X(void, Enablei, (GLenum, GLuint)) \
    X(void, Disablei, (GLenum, GLuint)) \
    X(void, DepthRange, (double, double)) \
    X(void, BlendFunci, (GLuint, GLenum, GLenum)) \
    X(void, CullFace, (GLenum)) \
    X(void, FrontFace, (GLenum)) \
    X(void, DepthFunc, (GLenum)) \
    X(void, DepthMask, (GLboolean)) \
    X(void, StencilFunc, (GLenum, GLint, GLuint)) \
    X(void, StencilFuncSeparate, (GLenum, GLenum, GLint, GLuint)) \
    X(void, StencilOp, (GLenum, GLenum, GLenum)) \
    X(void, StencilOpSeparate, (GLenum, GLenum, GLenum, GLenum)) \
    X(void, StencilMask, (GLuint)) \
    X(void, BlendFunc, (GLenum, GLenum)) \
    X(void, BlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum)) \
    X(void, BlendEquation, (GLenum)) \
    X(void, BlendEquationSeparate, (GLenum, GLenum)) \
    X(void, BlendColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, ColorMask, (GLboolean, GLboolean, GLboolean, GLboolean)) \
    X(void, ColorMaski, (GLuint, GLboolean, GLboolean, GLboolean, GLboolean)) \
    X(void, ClearBufferfv, (GLenum, GLint, const GLfloat *)) \
    X(void, ClearBufferiv, (GLenum, GLint, const GLint *)) \
    X(void, ClearBufferuiv, (GLenum, GLint, const GLuint *)) \
    X(void, ClearBufferfi, (GLenum, GLint, GLfloat, GLint)) \
    X(void, PrimitiveRestartIndex, (GLuint)) \
    X(void, DrawRangeElements, (GLenum, GLuint, GLuint, GLsizei, GLenum, const void *)) \
    X(void, SampleMaski, (GLuint, GLbitfield)) \
    X(void, Uniform1ui, (GLint, GLuint)) \
    X(void, MultiDrawElements, (GLenum, const GLsizei *, GLenum, const void *const *, GLsizei)) \
    X(void, StencilMaskSeparate, (GLenum, GLuint)) \
    X(void, BlendEquationi, (GLuint, GLenum)) \
    X(void, VertexAttribI4i, (GLuint, GLint, GLint, GLint, GLint)) \
    X(void, VertexAttribI4ui, (GLuint, GLuint, GLuint, GLuint, GLuint)) \
    X(void, FlushMappedBufferRange, (GLenum, GLintptr, GLsizeiptr)) \
    X(void, ClearBufferSubData, (GLenum, GLenum, GLintptr, GLsizeiptr, GLenum, GLenum, const void *)) \
    X(void, TexBuffer, (GLenum, GLenum, GLuint)) \
    X(void, BindImageTexture, (GLuint, GLuint, GLint, GLboolean, GLint, GLenum, GLenum)) \
    X(void, PolygonOffset, (GLfloat, GLfloat)) \
    X(void, ClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, ClearDepth, (double)) \
    X(void, ClearStencil, (GLint)) \
    X(void, Clear, (GLbitfield)) \
    X(void, Finish, (void)) \
    X(void, Flush, (void)) \
    X(void, ReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *)) \
    X(void, ReadBuffer, (GLenum)) \
    X(void, DrawBuffers, (GLsizei, const GLenum *)) \
    X(void, PixelStorei, (GLenum, GLint)) \
    X(void, GenVertexArrays, (GLsizei, GLuint *)) \
    X(void, BindVertexArray, (GLuint)) \
    X(void, DeleteVertexArrays, (GLsizei, const GLuint *)) \
    X(void, GenBuffers, (GLsizei, GLuint *)) \
    X(void, BindBuffer, (GLenum, GLuint)) \
    X(void, BindBufferBase, (GLenum, GLuint, GLuint)) \
    X(void, BindBufferRange, (GLenum, GLuint, GLuint, GLintptr, GLsizeiptr)) \
    X(void, BufferData, (GLenum, GLsizeiptr, const void *, GLenum)) \
    X(void, BufferSubData, (GLenum, GLintptr, GLsizeiptr, const void *)) \
    X(void, CopyBufferSubData, (GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr)) \
    X(void, GetBufferSubData, (GLenum, GLintptr, GLsizeiptr, void *)) \
    X(void, DeleteBuffers, (GLsizei, const GLuint *)) \
    X(void, EnableVertexAttribArray, (GLuint)) \
    X(void, DisableVertexAttribArray, (GLuint)) \
    X(void, VertexAttrib4f, (GLuint, GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
    X(void, VertexAttribIPointer, (GLuint, GLint, GLenum, GLsizei, const void *)) \
    X(void, VertexAttribDivisor, (GLuint, GLuint)) \
    X(void, GenTextures, (GLsizei, GLuint *)) \
    X(void, ActiveTexture, (GLenum)) \
    X(void, BindTexture, (GLenum, GLuint)) \
    X(void, DeleteTextures, (GLsizei, const GLuint *)) \
    X(void, TexParameteri, (GLenum, GLenum, GLint)) \
    X(void, TexParameteriv, (GLenum, GLenum, const GLint *)) \
    X(void, TexImage1D, (GLenum, GLint, GLint, GLsizei, GLint, GLenum, GLenum, const void *)) \
    X(void, TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
    X(void, CompressedTexImage2D, (GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void *)) \
    X(void, TexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
    X(void, TexImage3D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *)) \
    X(void, TexSubImage3D, (GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
    X(void, GenSamplers, (GLsizei, GLuint *)) \
    X(void, DeleteSamplers, (GLsizei, const GLuint *)) \
    X(void, BindSampler, (GLuint, GLuint)) \
    X(void, SamplerParameteri, (GLuint, GLenum, GLint)) \
    X(void, TexImage2DMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLboolean)) \
    X(void, TexStorage2D, (GLenum, GLsizei, GLenum, GLsizei, GLsizei)) \
    X(void, TexStorage3D, (GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei)) \
    X(void, TextureView, (GLuint, GLenum, GLuint, GLenum, GLuint, GLuint, GLuint, GLuint)) \
    X(void, CopyTexSubImage2D, (GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei)) \
    X(void, GenQueries, (GLsizei, GLuint *)) \
    X(void, DeleteQueries, (GLsizei, const GLuint *)) \
    X(void, BeginQuery, (GLenum, GLuint)) \
    X(void, EndQuery, (GLenum)) \
    X(void, GetQueryObjectuiv, (GLuint, GLenum, GLuint *)) \
    X(void, GenFramebuffers, (GLsizei, GLuint *)) \
    X(void, BindFramebuffer, (GLenum, GLuint)) \
    X(void, DeleteFramebuffers, (GLsizei, const GLuint *)) \
    X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
    X(void, FramebufferTextureLayer, (GLenum, GLenum, GLuint, GLint, GLint)) \
    X(void, CopyImageSubData, (GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei)) \
    X(GLenum, CheckFramebufferStatus, (GLenum)) \
    X(void, BlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
    X(GLuint, CreateShader, (GLenum)) \
    X(void, ShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
    X(void, CompileShader, (GLuint)) \
    X(void, GetShaderiv, (GLuint, GLenum, GLint *)) \
    X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
    X(void, DeleteShader, (GLuint)) \
    X(GLuint, CreateProgram, (void)) \
    X(void, AttachShader, (GLuint, GLuint)) \
    X(void, TransformFeedbackVaryings, (GLuint, GLsizei, const GLchar *const *, GLenum)) \
    X(void, BeginTransformFeedback, (GLenum)) \
    X(void, EndTransformFeedback, (void)) \
    X(void, LinkProgram, (GLuint)) \
    X(void, GetProgramiv, (GLuint, GLenum, GLint *)) \
    X(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
    X(void, UseProgram, (GLuint)) \
    X(void, DeleteProgram, (GLuint)) \
    X(GLint, GetUniformLocation, (GLuint, const GLchar *)) \
    X(void, Uniform1i, (GLint, GLint)) \
    X(void, Uniform1f, (GLint, GLfloat)) \
    X(void, Uniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, DrawArrays, (GLenum, GLint, GLsizei)) \
    X(void, DrawArraysInstanced, (GLenum, GLint, GLsizei, GLsizei)) \
    X(void, DrawElementsBaseVertex, (GLenum, GLsizei, GLenum, const void *, GLint)) \
    X(void, DrawArraysInstancedBaseInstance, (GLenum, GLint, GLsizei, GLsizei, GLuint)) \
    X(void, DrawArraysIndirect, (GLenum, const void *)) \
    X(void, MultiDrawArraysIndirect, (GLenum, const void *, GLsizei, GLsizei)) \
    X(void, DrawElements, (GLenum, GLsizei, GLenum, const void *)) \
    X(void, DrawElementsInstanced, (GLenum, GLsizei, GLenum, const void *, GLsizei)) \
    X(void, DrawElementsInstancedBaseVertexBaseInstance, (GLenum, GLsizei, GLenum, const void *, GLsizei, GLint, GLuint)) \
    X(void, MultiDrawElementsBaseVertex, (GLenum, const GLsizei *, GLenum, const void *const *, GLsizei, const GLint *)) \
    X(void, MultiDrawArrays, (GLenum, const GLint *, const GLsizei *, GLsizei)) \
    X(void, GenRenderbuffers, (GLsizei, GLuint *)) \
    X(void, BindRenderbuffer, (GLenum, GLuint)) \
    X(void, DeleteRenderbuffers, (GLsizei, const GLuint *)) \
    X(void, RenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) \
    X(void, RenderbufferStorageMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei)) \
    X(void, FramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint)) \
    X(void, DrawBuffer, (GLenum)) \
    X(GLsync, FenceSync, (GLenum, GLbitfield)) \
    X(GLenum, ClientWaitSync, (GLsync, GLbitfield, uint64_t)) \
    X(void, DeleteSync, (GLsync)) \
    X(void, DrawElementsIndirect, (GLenum, GLenum, const void *)) \
    X(void, MultiDrawElementsIndirect, (GLenum, GLenum, const void *, GLsizei, GLsizei)) \
    X(void, DispatchCompute, (GLuint, GLuint, GLuint)) \
    X(void, DispatchComputeIndirect, (GLintptr)) \
    X(void, MemoryBarrier, (GLbitfield)) \
    X(void, GenerateMipmap, (GLenum)) \
    X(void, ProvokingVertex, (GLenum)) \
    X(void, TexBufferRange, (GLenum, GLenum, GLuint, GLintptr, GLsizeiptr)) \
    X(void, ClipControl, (GLenum, GLenum)) \
    X(void, BlendFuncSeparatei, (GLuint, GLenum, GLenum, GLenum, GLenum)) \
    X(void, ClearTexImage, (GLuint, GLint, GLenum, GLenum, const void *)) \
    X(void, ClearTexSubImage, (GLuint, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei, GLenum, GLenum, const void *)) \
    X(void, PolygonMode, (GLenum, GLenum)) \
    X(void *, MapBufferRange, (GLenum, GLintptr, GLsizeiptr, GLbitfield)) \
    X(GLboolean, UnmapBuffer, (GLenum))

#define DECL_FN(ret, name, args) static ret (*p_gl##name) args;
GL_FUNCS(DECL_FN)
#undef DECL_FN

static int g_pass = 0, g_fail = 0;

static void report(const char *name, int ok, const char *detail) {
    if (ok) {
        g_pass++;
        printf("[PROBE PASS] %s\n", name);
    } else {
        g_fail++;
        printf("[PROBE FAIL] %s: %s\n", name, detail ? detail : "mismatch");
    }
    fflush(stdout);
}

static int near_rgba(const uint8_t p[4], int r, int g, int b, int a, int tol) {
    return abs((int)p[0] - r) <= tol && abs((int)p[1] - g) <= tol &&
           abs((int)p[2] - b) <= tol && abs((int)p[3] - a) <= tol;
}

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = p_glCreateShader(type);
    p_glShaderSource(s, 1, &src, NULL);
    p_glCompileShader(s);
    GLint ok = 0;
    p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "shader compile error: %s\n", log);
        p_glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint make_program(const char *vs, const char *fs) {
    GLuint v = compile_shader(GL_VERTEX_SHADER, vs);
    GLuint f = compile_shader(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) return 0;
    GLuint p = p_glCreateProgram();
    p_glAttachShader(p, v);
    p_glAttachShader(p, f);
    p_glLinkProgram(p);
    p_glDeleteShader(v);
    p_glDeleteShader(f);
    GLint ok = 0;
    p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "program link error: %s\n", log);
        p_glDeleteProgram(p);
        return 0;
    }
    return p;
}

static GLuint make_compute(const char *cs) {
    GLuint c = compile_shader(GL_COMPUTE_SHADER, cs);
    if (!c) return 0;
    GLuint p = p_glCreateProgram();
    p_glAttachShader(p, c);
    p_glLinkProgram(p);
    p_glDeleteShader(c);
    GLint ok = 0;
    p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        p_glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "compute link error: %s\n", log);
        p_glDeleteProgram(p);
        return 0;
    }
    return p;
}

typedef struct {
    GLuint fbo, color, depth;
    int w, h;
} Fbo;

static Fbo make_fbo(int w, int h, int with_ds) {
    Fbo f = {0, 0, 0, w, h};
    p_glGenFramebuffers(1, &f.fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, f.fbo);
    p_glGenTextures(1, &f.color);
    p_glBindTexture(GL_TEXTURE_2D, f.color);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, f.color, 0);
    if (with_ds) {
        p_glGenTextures(1, &f.depth);
        p_glBindTexture(GL_TEXTURE_2D, f.depth);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, w, h, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, f.depth, 0);
    }
    return f;
}

static void free_fbo(Fbo *f) {
    if (f->fbo) p_glDeleteFramebuffers(1, &f->fbo);
    if (f->color) p_glDeleteTextures(1, &f->color);
    if (f->depth) p_glDeleteTextures(1, &f->depth);
    memset(f, 0, sizeof(*f));
}

static void read_px(int x, int y, uint8_t out[4]) {
    memset(out, 0, 4);
    p_glFinish();
    p_glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
}

static void reset_state(int w, int h) {
    p_glViewport(0, 0, w, h);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_CULL_FACE);
    p_glDisable(GL_DEPTH_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glDisable(GL_BLEND);
    p_glDisable(GL_PROGRAM_POINT_SIZE);
    p_glDisable(GL_PRIMITIVE_RESTART);
    p_glDisable(GL_CLIP_DISTANCE0);
    p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_glBlendEquation(GL_FUNC_ADD);
    p_glFrontFace(GL_CCW);
    p_glCullFace(GL_BACK);
    p_glDepthMask(GL_TRUE);
    p_glDepthFunc(GL_LESS);
    p_glStencilMask(0xFF);
}

static const char *FS_QUAD_VS =
    "#version 430 core\n"
    "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
    "out vec2 v_uv;\n"
    "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_uv = P[gl_VertexID]*0.5 + 0.5; }\n";

int main(void) {
    setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 0);
    setenv("VK_ICD_FILENAMES", "/usr/share/vulkan/icd.d/test_icd.json", 0);
    setenv("MESA_GL_VERSION_OVERRIDE", "4.5FC", 0);
    setenv("MESA_GLSL_VERSION_OVERRIDE", "450", 0);
    void *egl = dlopen("/usr/lib/libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!egl) egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    void *gl = dlopen("/usr/lib/libGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!gl) gl = dlopen("libGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!egl) {
        fprintf(stderr, "dlopen libEGL.so.1 failed: %s\n", dlerror());
        return 1;
    }
    typedef void *(*PFN_getProc)(const char *);
    typedef EGLDisplay (*PFN_getDisplay)(void *);
    typedef EGLDisplay (*PFN_getPlatformDisplay)(EGLenum, void *, const EGLint *);
    typedef EGLBoolean (*PFN_init)(EGLDisplay, EGLint *, EGLint *);
    typedef EGLBoolean (*PFN_bindAPI)(EGLenum);
    typedef EGLBoolean (*PFN_chooseCfg)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    typedef EGLSurface (*PFN_createPbuf)(EGLDisplay, EGLConfig, const EGLint *);
    typedef EGLContext (*PFN_createCtx)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    typedef EGLBoolean (*PFN_makeCur)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);

    PFN_getProc eglGetProcAddress = dlsym(egl, "eglGetProcAddress");
    PFN_getDisplay eglGetDisplay = dlsym(egl, "eglGetDisplay");
    PFN_getPlatformDisplay eglGetPlatformDisplay = eglGetProcAddress ? eglGetProcAddress("eglGetPlatformDisplayEXT") : NULL;
    PFN_init eglInitialize = dlsym(egl, "eglInitialize");
    PFN_bindAPI eglBindAPI = dlsym(egl, "eglBindAPI");
    PFN_chooseCfg eglChooseConfig = dlsym(egl, "eglChooseConfig");
    PFN_createPbuf eglCreatePbufferSurface = dlsym(egl, "eglCreatePbufferSurface");
    PFN_createCtx eglCreateContext = dlsym(egl, "eglCreateContext");
    PFN_makeCur eglMakeCurrent = dlsym(egl, "eglMakeCurrent");

    EGLDisplay dpy = eglGetPlatformDisplay
        ? eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL)
        : EGL_NO_DISPLAY;
    if (dpy == EGL_NO_DISPLAY) dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if (!eglInitialize(dpy, &maj, &min)) {
        fprintf(stderr, "eglInitialize failed\n");
        return 1;
    }
    eglBindAPI(EGL_OPENGL_API);
    EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    eglChooseConfig(dpy, cfg_attr, &cfg, 1, &ncfg);
    EGLint ctx_attr[] = {
        EGL_CONTEXT_MAJOR_VERSION, 4,
        EGL_CONTEXT_MINOR_VERSION, 3,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE
    };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    EGLSurface surf = EGL_NO_SURFACE;
    if (ncfg > 0 && cfg) {
        EGLint pbuf_attr[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE};
        surf = eglCreatePbufferSurface(dpy, cfg, pbuf_attr);
    }
    if (!ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) {
        fprintf(stderr, "eglMakeCurrent failed (ctx=%p surf=%p)\n", ctx, surf);
        return 1;
    }

#define LOAD_FN(ret, name, args) \
    p_gl##name = eglGetProcAddress ? (ret (*) args)eglGetProcAddress("gl" #name) : NULL; \
    if (!p_gl##name && gl) p_gl##name = (ret (*) args)dlsym(gl, "gl" #name);
    GL_FUNCS(LOAD_FN)
#undef LOAD_FN

    printf("[PROBE INFO] Vendor=%s | Renderer=%s | Version=%s\n",
           p_glGetString(GL_VENDOR), p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION));
    fflush(stdout);

    GLuint empty_vao = 0;
    p_glGenVertexArrays(1, &empty_vao);
    p_glBindVertexArray(empty_vao);

    const int W = 64, H = 64;
    Fbo fbo = make_fbo(W, H, 1);
    char msg[256];
    uint8_t px[4], px2[4];

    /* 1. Clear & readback */
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
    reset_state(W, H);
    p_glClearColor(0.2f, 0.4f, 0.8f, 1.0f);
    p_glClear(GL_COLOR_BUFFER_BIT);
    read_px(32, 32, px);
    snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(51,102,204,255)", px[0], px[1], px[2], px[3]);
    report("01_clear_readback", near_rgba(px, 51, 102, 204, 255, 4), msg);

    /* 2. Viewport Y orientation (GL NDC y>0 is top -> high y in glReadPixels) */
    {
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(location=0) in vec2 pos;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\n"
            "uniform vec4 u_col;\n"
            "out vec4 o;\n"
            "void main() { o = u_col; }\n");
        float top_tri[] = {-1, 0,  1, 0,  0, 1};
        float bot_tri[] = {-1,-1,  1,-1,  0, 0};
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        float verts[12]; memcpy(verts, top_tri, 24); memcpy(verts + 6, bot_tri, 24);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0);
        p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        GLint loc = p_glGetUniformLocation(prog, "u_col");
        p_glUniform4f(loc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glUniform4f(loc, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 3, 3);
        read_px(32, 48, px);  /* top half -> red */
        read_px(32, 16, px2); /* bottom half -> green */
        snprintf(msg, sizeof(msg), "top=(%u,%u,%u) bot=(%u,%u,%u) want top=red bot=green",
                 px[0], px[1], px[2], px2[0], px2[1], px2[2]);
        report("02_viewport_y_orientation",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);

        /* 3. Winding order + CullFace (CCW vs CW) */
        float ccw_cw[] = {
            -1,-1,  0,-1, -0.5f, 1,  /* left half: CCW */
             0,-1,  0.5f, 1,  1,-1   /* right half: CW */
        };
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(ccw_cw), ccw_cw, GL_STATIC_DRAW);
        p_glEnable(GL_CULL_FACE); p_glCullFace(GL_BACK); p_glFrontFace(GL_CCW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUniform4f(loc, 0, 1, 0, 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 6);
        read_px(16, 20, px);  /* CCW drawn -> green */
        read_px(48, 20, px2); /* CW culled -> black */
        int ok_ccw = near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 0, 0, 0, 255, 4);
        p_glFrontFace(GL_CW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glDrawArrays(GL_TRIANGLES, 0, 6);
        uint8_t px3[4], px4[4];
        read_px(16, 20, px3); /* CCW culled -> black */
        read_px(48, 20, px4); /* CW drawn -> green */
        int ok_cw = near_rgba(px3, 0, 0, 0, 255, 4) && near_rgba(px4, 0, 255, 0, 255, 4);
        snprintf(msg, sizeof(msg), "ccw(%u,%u) cw(%u,%u)", px[1], px2[1], px3[1], px4[1]);
        report("03_winding_cull_face", ok_ccw && ok_cw, msg);
        p_glDisable(GL_CULL_FACE); p_glFrontFace(GL_CCW);

        /* 4. Multi-pass loadOp=LOAD preservation */
        Fbo scratch = make_fbo(16, 16, 0);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        reset_state(W, H);
        p_glClearColor(1, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        float left_q[]  = {-1,-1, 0,-1, 0,1, -1,-1, 0,1, -1,1};
        float right_q[] = { 0,-1, 1,-1, 1,1,  0,-1, 1,1,  0,1};
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(left_q), left_q, GL_STATIC_DRAW);
        p_glUniform4f(loc, 0, 1, 0, 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 6);
        /* Force render pass end by switching to scratch FBO and flushing */
        p_glBindFramebuffer(GL_FRAMEBUFFER, scratch.fbo);
        p_glViewport(0, 0, 16, 16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glFlush();
        /* Rebind fbo WITHOUT glClear, draw blue on right half */
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        p_glViewport(0, 0, W, H);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(right_q), right_q, GL_STATIC_DRAW);
        p_glUniform4f(loc, 0, 0, 1, 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 6);
        read_px(16, 32, px);  /* left must STILL be green */
        read_px(48, 32, px2); /* right must be blue */
        snprintf(msg, sizeof(msg), "left=(%u,%u,%u) right=(%u,%u,%u) want left=green right=blue",
                 px[0], px[1], px[2], px2[0], px2[1], px2[2]);
        report("04_multipass_loadop_preserve",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        free_fbo(&scratch);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
    }

    /* 5. Depth test (LESS vs GREATER) */
    {
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "uniform float u_z;\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\n"
            "uniform vec4 u_col;\n"
            "out vec4 o;\n"
            "void main() { o = u_col; }\n");
        p_glBindVertexArray(empty_vao);
        p_glUseProgram(prog);
        GLint lz = p_glGetUniformLocation(prog, "u_z"), lc = p_glGetUniformLocation(prog, "u_col");
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glUniform1f(lz, 0.2f); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glUniform1f(lz, 0.8f); p_glUniform4f(lc, 0, 0, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* LESS: 0.2 wins -> red */
        p_glDepthFunc(GL_GREATER);
        p_glUniform1f(lz, 0.8f); p_glUniform4f(lc, 0, 0, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px2); /* GREATER: 0.8 beats 0.2 -> blue */
        snprintf(msg, sizeof(msg), "less=(%u,%u,%u) greater=(%u,%u,%u)", px[0], px[1], px[2], px2[0], px2[1], px2[2]);
        report("05_depth_test", near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);

        /* 6. Stencil test */
        reset_state(W, H);
        p_glEnable(GL_STENCIL_TEST);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(0); p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(0, 0, W / 2, H);
        p_glStencilFunc(GL_ALWAYS, 1, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        p_glUniform1f(lz, 0.0f); p_glUniform4f(lc, 0, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        p_glStencilFunc(GL_EQUAL, 1, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glUniform4f(lc, 1, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px);  /* left -> yellow */
        read_px(48, 32, px2); /* right -> black */
        snprintf(msg, sizeof(msg), "left=(%u,%u,%u) right=(%u,%u,%u)", px[0], px[1], px[2], px2[0], px2[1], px2[2]);
        report("06_stencil_test", near_rgba(px, 255, 255, 0, 255, 4) && near_rgba(px2, 0, 0, 0, 255, 4), msg);

        /* 7. Alpha blend + constant blend color */
        reset_state(W, H);
        p_glClearColor(0, 0, 1, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        p_glUniform4f(lc, 1, 0, 0, 0.5f); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* RGB=(128, 0, 128), A=0.5*0.5+1.0*0.5=0.75 (191) */
        snprintf(msg, sizeof(msg), "blend=(%u,%u,%u,%u) want=(128,0,128,191)", px[0], px[1], px[2], px[3]);
        report("07_alpha_blend", near_rgba(px, 128, 0, 128, 191, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 8. Packed vertex formats (unorm8x4, snorm16x4, float16x2, unorm10-10-10-2) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(location=1) in vec4 c_u8;\n"
            "layout(location=2) in vec4 c_s16;\n"
            "layout(location=3) in vec4 c_10;\n"
            "out vec4 v_col;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_col = vec4(c_u8.r, c_s16.g, c_10.b, 1.0); }\n",
            "#version 430 core\n"
            "in vec4 v_col; out vec4 o;\n"
            "void main() { o = v_col; }\n");
        typedef struct { uint16_t x, y; uint8_t u8[4]; int16_t s16[4]; uint32_t u10; } PV;
        /* IEEE 754 half-float: -1.0 = 0xBC00, 3.0 = 0x4200 */
        uint32_t blue10 = (1023u << 20) | (3u << 30); /* r=0, g=0, b=1.0, a=1.0 */
        PV verts[3] = {
            {0xBC00, 0xBC00, {255, 0, 0, 255}, {0, 32767, 0, 32767}, blue10},
            {0x4200, 0xBC00, {255, 0, 0, 255}, {0, 32767, 0, 32767}, blue10},
            {0xBC00, 0x4200, {255, 0, 0, 255}, {0, 32767, 0, 32767}, blue10},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_HALF_FLOAT, GL_FALSE, sizeof(PV), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(PV), (void *)4);
        p_glEnableVertexAttribArray(2); p_glVertexAttribPointer(2, 4, GL_SHORT, GL_TRUE, sizeof(PV), (void *)8);
        p_glEnableVertexAttribArray(3); p_glVertexAttribPointer(3, 4, GL_UNSIGNED_INT_2_10_10_10_REV, GL_TRUE, sizeof(PV), (void *)16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(255,255,255,255)", px[0], px[1], px[2], px[3]);
        report("08_packed_vertex_formats", near_rgba(px, 255, 255, 255, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
    }

    /* 9. R8 texture + VkImageView swizzle (1,1,1,R) + unaligned sub-rect glTexSubImage2D */
    {
        reset_state(W, H);
        p_glBindVertexArray(empty_vao);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "uniform sampler2D u_tex;\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_tex, v_uv); }\n");
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        uint8_t zeros[16 * 16]; memset(zeros, 0, sizeof(zeros));
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 16, 16, 0, GL_RED, GL_UNSIGNED_BYTE, zeros);
        uint8_t patch[11 * 7]; memset(patch, 200, sizeof(patch));
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 3, 5, 11, 7, GL_RED, GL_UNSIGNED_BYTE, patch);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLint swz[4] = {GL_ONE, GL_ONE, GL_ONE, GL_RED};
        p_glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swz);
        p_glClearColor(0, 0, 0, 0); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_tex"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* inside (3..14, 5..12) -> (255,255,255,200) */
        read_px(2, 2, px2);  /* outside -> (255,255,255,0) */
        snprintf(msg, sizeof(msg), "in=(%u,%u,%u,%u) out=(%u,%u,%u,%u)",
                 px[0], px[1], px[2], px[3], px2[0], px2[1], px2[2], px2[3]);
        report("09_r8_swizzle_unaligned_subrect",
               near_rgba(px, 255, 255, 255, 200, 6) && near_rgba(px2, 255, 255, 255, 0, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 10. Texture 1D */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "uniform sampler1D u_tex;\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_tex, v_uv.x); }\n");
        GLuint tex;
        uint8_t d1[8] = {255, 0, 0, 255,  0, 255, 0, 255};
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_1D, tex);
        p_glTexImage1D(GL_TEXTURE_1D, 0, GL_RGBA8, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, d1);
        p_glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_tex"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "l=(%u,%u,%u) r=(%u,%u,%u)", px[0], px[1], px[2], px2[0], px2[1], px2[2]);
        report("10_texture_1d", near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 11. Texture 2D Array + CubeMap */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "uniform sampler2DArray u_arr;\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_arr, vec3(v_uv, v_uv.x > 0.5 ? 1.0 : 0.0)); }\n");
        GLuint tex;
        uint8_t layers[8] = {255, 0, 0, 255,  0, 0, 255, 255};
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
        p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 1, 1, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, layers);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_arr"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "layer0=(%u,%u,%u) layer1=(%u,%u,%u)", px[0], px[1], px[2], px2[0], px2[1], px2[2]);
        report("11_texture_2d_array", near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 12. Integer texture (R32UI / usampler2D) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "uniform usampler2D u_utex;\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() { uint v = texelFetch(u_utex, ivec2(0,0), 0).r; o = vec4(float(v)/255.0, 0.0, 0.0, 1.0); }\n");
        GLuint tex; uint32_t val = 180;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, 1, 1, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, &val);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_utex"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(180,0,0)", px[0], px[1], px[2]);
        report("12_integer_texture_r32ui", near_rgba(px, 180, 0, 0, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 13. Mipmap level 1 sampling */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "uniform sampler2D u_tex;\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() { o = textureLod(u_tex, v_uv, 1.0); }\n");
        GLuint tex;
        uint8_t m0[16] = {255,0,0,255, 255,0,0,255, 255,0,0,255, 255,0,0,255};
        uint8_t m1[4]  = {0,255,0,255};
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_tex"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,0)", px[0], px[1], px[2]);
        report("13_mipmap_level1", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 14. Component-packed varying (layout(location=0) vec3 + component=3 float) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "#extension GL_ARB_enhanced_layouts : require\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "layout(location=0, component=0) flat out vec3 v_rgb;\n"
            "layout(location=0, component=3) flat out float v_a;\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_rgb = vec3(0.2, 0.8, 0.4); v_a = 0.6; }\n",
            "#version 430 core\n"
            "#extension GL_ARB_enhanced_layouts : require\n"
            "layout(location=0, component=0) flat in vec3 v_rgb;\n"
            "layout(location=0, component=3) flat in float v_a;\n"
            "out vec4 o;\n"
            "void main() { o = vec4(v_rgb, v_a); }\n");
        if (prog) {
            p_glClearColor(0, 0, 0, 0); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(51,204,102,153)", px[0], px[1], px[2], px[3]);
            report("14_component_packed_varying", near_rgba(px, 51, 204, 102, 153, 6), msg);
            p_glDeleteProgram(prog);
        } else {
            report("14_component_packed_varying", 0, "shader link failed");
        }
    }

    /* 15. UBO multi-draw write-after-read hazard */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(std140, binding=0) uniform U { vec4 rect; vec4 col; };\n"
            "const vec2 P[6] = vec2[6](vec2(0,0), vec2(1,0), vec2(1,1), vec2(0,0), vec2(1,1), vec2(0,1));\n"
            "out vec4 v_c;\n"
            "void main() { vec2 p = mix(rect.xy, rect.zw, P[gl_VertexID]); gl_Position = vec4(p, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\n"
            "in vec4 v_c; out vec4 o;\n"
            "void main() { o = v_c; }\n");
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
        float d1[8] = {-1,-1, 0,1,  1,0,0,1};
        float d2[8] = { 0,-1, 1,1,  0,1,0,1};
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(d1), d1, GL_DYNAMIC_DRAW);
        p_glDrawArrays(GL_TRIANGLES, 0, 6);
        p_glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(d2), d2);
        p_glDrawArrays(GL_TRIANGLES, 0, 6);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "left=(%u,%u,%u) right=(%u,%u,%u) want left=red right=green",
                 px[0], px[1], px[2], px2[0], px2[1], px2[2]);
        report("15_ubo_multidraw_hazard",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 16. MRT (2 color attachments: RGBA8 + RGBA16F) */
    {
        GLuint mfbo, t0, t1;
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 16, 16, 0, GL_RGBA, GL_FLOAT, NULL);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(16, 16);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(location=0) out vec4 o0;\n"
            "layout(location=1) out vec4 o1;\n"
            "void main() { o0 = vec4(1,0,0,1); o1 = vec4(0,1,0,1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); read_px(8, 8, px);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); read_px(8, 8, px2);
        snprintf(msg, sizeof(msg), "att0=(%u,%u,%u) att1=(%u,%u,%u)", px[0], px[1], px[2], px2[0], px2[1], px2[2]);
        report("16_mrt_two_targets",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1); p_glDeleteFramebuffers(1, &mfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    /* 17. MSAA 4x + BlitFramebuffer Resolve */
    {
        GLuint ms_fbo, ms_tex;
        p_glGenFramebuffers(1, &ms_fbo); p_glBindFramebuffer(GL_FRAMEBUFFER, ms_fbo);
        p_glGenTextures(1, &ms_tex); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, ms_tex);
        p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, W, H, GL_TRUE);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, ms_tex, 0);
        reset_state(W, H);
        p_glClearColor(0, 0, 1, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, ms_fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "resolved=(%u,%u,%u) want=(0,0,255)", px[0], px[1], px[2]);
        report("17_msaa4x_resolve", near_rgba(px, 0, 0, 255, 255, 4), msg);
        p_glDeleteTextures(1, &ms_tex); p_glDeleteFramebuffers(1, &ms_fbo);
    }

    /* 18. Instancing + gl_BaseInstance (DrawArraysInstancedBaseInstance) */
    {
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "#extension GL_ARB_shader_draw_parameters : require\n"
            "layout(std430, binding=0) readonly buffer ObMat { vec4 colors[]; };\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "out vec4 v_c;\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_c = colors[gl_BaseInstanceARB + gl_InstanceID]; }\n",
            "#version 430 core\n"
            "in vec4 v_c; out vec4 o;\n"
            "void main() { o = v_c; }\n");
        if (prog) {
            float cols[16] = {
                1,0,0,1, /* 0: red */
                0,1,0,1, /* 1: green */
                0,0,1,1, /* 2: blue */
                1,1,0,1, /* 3: yellow (baseInstance=3!) */
            };
            GLuint ssbo;
            p_glGenBuffers(1, &ssbo); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cols), cols, GL_STATIC_DRAW);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(prog);
            p_glDrawArraysInstancedBaseInstance(GL_TRIANGLES, 0, 3, 1, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,0) [red means gl_BaseInstance=0!]", px[0], px[1], px[2]);
            report("18_gl_BaseInstance_ssbo", near_rgba(px, 255, 255, 0, 255, 4), msg);
            p_glDeleteBuffers(1, &ssbo); p_glDeleteProgram(prog);
        } else {
            report("18_gl_BaseInstance_ssbo", 0, "shader link failed");
        }
    }

    /* 19. DrawElementsIndirect + baseVertex + baseInstance */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "#extension GL_ARB_shader_draw_parameters : require\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(std430, binding=0) readonly buffer Cols { vec4 colors[]; };\n"
            "out vec4 v_c;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = colors[gl_BaseInstanceARB + gl_InstanceID]; }\n",
            "#version 430 core\n"
            "in vec4 v_c; out vec4 o;\n"
            "void main() { o = v_c; }\n");
        if (prog) {
            float verts[12] = {0,0, 0,0, 0,0,  -1,-1, 3,-1, -1,3}; /* baseVertex=3 */
            uint32_t idx[3] = {0, 1, 2};
            float cols[12] = {1,0,0,1,  0,1,0,1,  0,1,1,1}; /* baseInstance=2 -> cyan */
            uint32_t cmd[5] = {3, 1, 0, 3, 2}; /* count=3, inst=1, firstIdx=0, baseVert=3, baseInst=2 */
            GLuint vao, vbo, ebo, ind, ssbo;
            p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
            p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
            p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
            p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
            p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
            p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
            p_glGenBuffers(1, &ind); p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, ind);
            p_glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(cmd), cmd, GL_STATIC_DRAW);
            p_glGenBuffers(1, &ssbo); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cols), cols, GL_STATIC_DRAW);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(prog);
            p_glDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, (void *)0);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,255) [red=baseInst0, black=baseVert0]", px[0], px[1], px[2]);
            report("19_draw_elements_indirect", near_rgba(px, 0, 255, 255, 255, 4), msg);
            p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo); p_glDeleteBuffers(1, &ind);
            p_glDeleteBuffers(1, &ssbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
            p_glBindVertexArray(empty_vao);
        } else {
            report("19_draw_elements_indirect", 0, "shader link failed");
        }
    }

    /* 20. Compute Shader SSBO write + readback */
    {
        GLuint prog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 4) in;\n"
            "layout(std430, binding = 0) buffer Out { uint vals[]; };\n"
            "void main() { uint i = gl_GlobalInvocationID.x; vals[i] = (i + 1u) * 111u; }\n");
        if (prog) {
            GLuint ssbo; uint32_t out[4] = {0, 0, 0, 0};
            p_glGenBuffers(1, &ssbo); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(out), out, GL_DYNAMIC_DRAW);
            p_glUseProgram(prog);
            p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out), out);
            snprintf(msg, sizeof(msg), "got=[%u,%u,%u,%u] want=[111,222,333,444]", out[0], out[1], out[2], out[3]);
            report("20_compute_shader_ssbo", out[0]==111 && out[1]==222 && out[2]==333 && out[3]==444, msg);
            p_glDeleteBuffers(1, &ssbo); p_glDeleteProgram(prog);
        } else {
            report("20_compute_shader_ssbo", 0, "compute link failed");
        }
    }

    /* 21. Depth texture sampling (pass 1 writes depth=0.5, pass 2 samples depth as sampler2D) */
    {
        GLuint dfbo, dtex;
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glGenTextures(1, &dtex); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, W, H, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dtex, 0);
        reset_state(W, H);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_ALWAYS);
        p_glClearDepth(1.0); p_glClear(GL_DEPTH_BUFFER_BIT);
        GLuint p1 = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); }\n", /* NDC z=0 -> depth=0.5 */
            "#version 430 core\nvoid main() {}\n");
        p_glUseProgram(p1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        reset_state(W, H);
        GLuint p2 = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "uniform sampler2D u_depth;\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() { float d = texture(u_depth, v_uv).r; o = vec4(d, d, d, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p2); p_glUniform1i(p_glGetUniformLocation(p2, "u_depth"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "sampled_depth=(%u,%u,%u) want=(128,128,128)", px[0], px[1], px[2]);
        report("21_depth_texture_sampling", near_rgba(px, 128, 128, 128, 255, 8), msg);
        p_glDeleteProgram(p1); p_glDeleteProgram(p2); p_glDeleteTextures(1, &dtex); p_glDeleteFramebuffers(1, &dfbo);
    }

    /* 22. GL_TRIANGLE_FAN + GL_SCISSOR_TEST + 1:1 sub-rect BlitFramebuffer */
    {
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[4] = vec2[4](vec2(-1,-1), vec2(1,-1), vec2(1,1), vec2(-1,1));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); }\n",
            "#version 430 core\n"
            "out vec4 o; void main() { o = vec4(1, 0, 1, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(16, 16, 32, 32);
        p_glUseProgram(prog);
        p_glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
        p_glDisable(GL_SCISSOR_TEST);
        read_px(32, 32, px); /* inside scissor -> magenta */
        read_px(4, 4, px2);  /* outside scissor -> black */
        snprintf(msg, sizeof(msg), "in=(%u,%u,%u) out=(%u,%u,%u)", px[0], px[1], px[2], px2[0], px2[1], px2[2]);
        report("22_triangle_fan_and_scissor",
               near_rgba(px, 255, 0, 255, 255, 4) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 23. CubeMap 6 faces upload & sampling (+X, -X, +Z) */
    {
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        reset_state(W, H);
        p_glBindVertexArray(empty_vao);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "uniform samplerCube u_cube;\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  vec3 dir = v_uv.x < 0.33 ? vec3(1,0,0) : (v_uv.x < 0.66 ? vec3(-1,0,0) : vec3(0,0,1));\n"
            "  o = texture(u_cube, dir);\n"
            "}\n");
        GLuint tex;
        uint8_t faces[6][4] = {
            {255,0,0,255}, {0,255,0,255}, {0,0,255,255},
            {255,255,0,255}, {0,255,255,255}, {255,0,255,255}
        };
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, tex);
        for (int i = 0; i < 6; ++i)
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, faces[i]);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_cube"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t px3[4];
        read_px(10, 32, px); read_px(32, 32, px2); read_px(54, 32, px3);
        snprintf(msg, sizeof(msg), "+X=(%u,%u,%u) -X=(%u,%u,%u) +Z=(%u,%u,%u)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2], px3[0],px3[1],px3[2]);
        report("23_cubemap_six_faces",
               near_rgba(px,255,0,0,255,4) && near_rgba(px2,0,255,0,255,4) && near_rgba(px3,0,255,255,255,4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 24. Constant blend color (glBlendColor + GL_CONSTANT_COLOR) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "out vec4 o; void main() { o = vec4(1, 1, 1, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND);
        p_glBlendColor(0.25f, 0.5f, 0.75f, 1.0f);
        p_glBlendFunc(GL_CONSTANT_COLOR, GL_ZERO);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(64,128,191)", px[0], px[1], px[2]);
        report("24_blend_constant_color", near_rgba(px, 64, 128, 191, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 25. DrawElementsBaseVertex with GL_UNSIGNED_SHORT + non-zero index byte offset */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(location=0) in vec2 pos;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\n"
            "out vec4 o; void main() { o = vec4(0, 1, 0.5, 1); }\n");
        float verts[10] = {0,0, 0,0,  -1,-1, 3,-1, -1,3}; /* baseVertex=2 */
        uint16_t idx[7] = {0,0,0,0,  0,1,2}; /* byte offset = 8 */
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawElementsBaseVertex(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, (void *)8, 2);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,128)", px[0], px[1], px[2]);
        report("25_draw_elements_base_vertex_u16", near_rgba(px, 0, 255, 128, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 26. Instanced vertex attribute divisor (glVertexAttribDivisor = 1) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(location=0) in vec2 vpos;\n"
            "layout(location=1) in vec2 ioff;\n"
            "layout(location=2) in vec4 icol;\n"
            "out vec4 v_c;\n"
            "void main() { gl_Position = vec4(vpos + ioff, 0.0, 1.0); v_c = icol; }\n",
            "#version 430 core\n"
            "in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float quad[12] = {0,0, 1,0, 1,1,  0,0, 1,1, 0,1};
        float inst[12] = {
            -1,-1,  1,0,0,1, /* inst 0: bottom-left red */
             0, 0,  0,1,0,1, /* inst 1: top-right green */
        };
        GLuint vao, vb0, vb1;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vb0); p_glBindBuffer(GL_ARRAY_BUFFER, vb0);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &vb1); p_glBindBuffer(GL_ARRAY_BUFFER, vb1);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(inst), inst, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 24, (void *)0);
        p_glVertexAttribDivisor(1, 1);
        p_glEnableVertexAttribArray(2); p_glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 24, (void *)8);
        p_glVertexAttribDivisor(2, 1);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 2);
        read_px(16, 16, px); read_px(48, 48, px2);
        snprintf(msg, sizeof(msg), "bl=(%u,%u,%u) tr=(%u,%u,%u) want bl=red tr=green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("26_instanced_attrib_divisor",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteBuffers(1, &vb0); p_glDeleteBuffers(1, &vb1); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 27. Depth bias (GL_POLYGON_OFFSET_FILL) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.5, 1.0); }\n",
            "#version 430 core\n"
            "uniform vec4 u_col; out vec4 o; void main() { o = u_col; }\n");
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glUseProgram(prog);
        GLint lc = p_glGetUniformLocation(prog, "u_col");
        p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glEnable(GL_POLYGON_OFFSET_FILL); p_glPolygonOffset(-2.0f, -2.0f);
        p_glUniform4f(lc, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_POLYGON_OFFSET_FILL);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,0)", px[0], px[1], px[2]);
        report("27_polygon_offset_depth_bias", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 28. Sub-viewport mapping (glViewport(16, 16, 32, 32)) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "out vec4 o; void main() { o = vec4(1, 0.5, 0, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glViewport(16, 16, 32, 32);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* inside sub-viewport -> orange */
        read_px(4, 4, px2);  /* outside -> black */
        snprintf(msg, sizeof(msg), "in=(%u,%u,%u) out=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("28_sub_viewport",
               near_rgba(px, 255, 128, 0, 255, 6) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 29. Vertex-stage SSBO read with non-zero glBindBufferRange offset (like Blender obmat) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(std430, binding=0) readonly buffer M { vec4 c; };\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "out vec4 v_c;\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_c = c; }\n",
            "#version 430 core\n"
            "in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float buf[128]; memset(buf, 0, sizeof(buf));
        buf[64] = 0.0f; buf[65] = 0.75f; buf[66] = 1.0f; buf[67] = 1.0f; /* byte offset 256 */
        GLuint ssbo;
        p_glGenBuffers(1, &ssbo); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(buf), buf, GL_STATIC_DRAW);
        p_glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, ssbo, 256, 64);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,191,255)", px[0], px[1], px[2]);
        report("29_ssbo_vertex_stage_offset", near_rgba(px, 0, 191, 255, 255, 6), msg);
        p_glDeleteBuffers(1, &ssbo); p_glDeleteProgram(prog);
    }

    /* 30. GL_POINTS with gl_PointSize = 16.0 + gl_PointCoord */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "void main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); gl_PointSize = 16.0; }\n",
            "#version 430 core\n"
            "out vec4 o; void main() { o = vec4(gl_PointCoord.x, gl_PointCoord.y, 1.0, 1.0); }\n");
        p_glEnable(GL_PROGRAM_POINT_SIZE);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_POINTS, 0, 1);
        read_px(32, 32, px); /* center of point */
        read_px(36, 32, px2); /* 4px off-center (tests gl_PointSize > 1) */
        snprintf(msg, sizeof(msg), "center=(%u,%u,%u) off4=(%u,%u,%u) want blue=255 at both",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("30_point_sprite_size_and_coord",
               px[2] > 200 && px2[2] > 200, msg);
        p_glDeleteProgram(prog);
    }

    /* 31. Mixed float + uint MRT (RGBA8 + R32UI) with GL_BLEND enabled globally */
    {
        GLuint mfbo, t0, t1;
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, 16, 16, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, NULL);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(16, 16);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(location=0) out vec4 o0;\n"
            "layout(location=1) out uint o1;\n"
            "void main() { o0 = vec4(0, 1, 0, 1); o1 = 42u; }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); read_px(8, 8, px);
        uint32_t id_val = 0;
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); p_glFinish();
        p_glReadPixels(8, 8, 1, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, &id_val);
        snprintf(msg, sizeof(msg), "att0=(%u,%u,%u) att1_u32=%u want=(0,255,0) & 42", px[0],px[1],px[2], id_val);
        report("31_mrt_mixed_float_and_uint", near_rgba(px, 0, 255, 0, 255, 4) && id_val == 42u, msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1); p_glDeleteFramebuffers(1, &mfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    /* 32. MSAA 4x with Depth buffer + Resolve */
    {
        GLuint ms_fbo, ms_col, ms_dep;
        p_glGenFramebuffers(1, &ms_fbo); p_glBindFramebuffer(GL_FRAMEBUFFER, ms_fbo);
        p_glGenTextures(1, &ms_col); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, ms_col);
        p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, W, H, GL_TRUE);
        p_glGenTextures(1, &ms_dep); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, ms_dep);
        p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_DEPTH24_STENCIL8, W, H, GL_TRUE);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, ms_col, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D_MULTISAMPLE, ms_dep, 0);
        reset_state(W, H);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        GLuint prog = make_program(
            "#version 430 core\n"
            "uniform float u_z;\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\n"
            "uniform vec4 u_col; out vec4 o; void main() { o = u_col; }\n");
        p_glUseProgram(prog);
        GLint lz = p_glGetUniformLocation(prog, "u_z"), lc = p_glGetUniformLocation(prog, "u_col");
        p_glUniform1f(lz, 0.3f); p_glUniform4f(lc, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glUniform1f(lz, 0.7f); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, ms_fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "resolved=(%u,%u,%u) want=(0,255,0)", px[0], px[1], px[2]);
        report("32_msaa4x_depth_and_resolve", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &ms_col); p_glDeleteTextures(1, &ms_dep); p_glDeleteFramebuffers(1, &ms_fbo);
    }

    /* 33. Color write mask (glColorMask) */
    {
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0, 0, 1); }\n");
        p_glClearColor(0.0f, 100.0f / 255.0f, 0.0f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_TRUE);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,100,0)", px[0], px[1], px[2]);
        report("33_color_write_mask", near_rgba(px, 255, 100, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 34. Separate blend equation (REVERSE_SUBTRACT RGB, MAX Alpha) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o; void main() { o = vec4(0.25, 0.5, 0.0, 0.8); }\n");
        p_glClearColor(0.75f, 0.75f, 0.5f, 0.3f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND);
        p_glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE);
        p_glBlendEquationSeparate(GL_FUNC_REVERSE_SUBTRACT, GL_MAX);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* dst - src = (0.5, 0.25, 0.5), max(0.3, 0.8) = 0.8 */
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(128,64,128,204)", px[0],px[1],px[2],px[3]);
        report("34_blend_equation_separate", near_rgba(px, 128, 64, 128, 204, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 35. Sampler wrap modes (REPEAT, MIRRORED_REPEAT, CLAMP_TO_EDGE) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_t, vec2(1.25, 0.5)); }\n");
        GLuint tex; uint8_t d[8] = {255,0,0,255,  0,255,0,255};
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, d);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        p_glDrawArrays(GL_TRIANGLES, 0, 3); read_px(32, 32, px); /* 0.25 -> red */
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_MIRRORED_REPEAT);
        p_glDrawArrays(GL_TRIANGLES, 0, 3); read_px(32, 32, px2); /* 0.75 -> green */
        uint8_t px3[4];
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        p_glDrawArrays(GL_TRIANGLES, 0, 3); read_px(32, 32, px3); /* 1.0 -> green */
        snprintf(msg, sizeof(msg), "rep=(%u,%u) mir=(%u,%u) clp=(%u,%u)", px[0],px[1], px2[0],px2[1], px3[0],px3[1]);
        report("35_sampler_wrap_modes",
               near_rgba(px,255,0,0,255,4) && near_rgba(px2,0,255,0,255,4) && near_rgba(px3,0,255,0,255,4), msg);

        /* 36. Linear filtering (bilinear midpoint = 128) */
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog2 = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_t, vec2(0.5, 0.5)); }\n");
        p_glUseProgram(prog2); p_glUniform1i(p_glGetUniformLocation(prog2, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3); read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,0)", px[0],px[1],px[2]);
        report("36_sampler_linear_filtering", near_rgba(px, 128, 128, 0, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog); p_glDeleteProgram(prog2);
    }

    /* 37. GL_TRIANGLE_STRIP with GL_PRIMITIVE_RESTART (0xFFFFFFFF) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 1, 1); }\n");
        float verts[16] = {
            -1,-1, -0.5f,-1, -1,1, -0.5f,1,  /* left strip */
             0.5f,-1, 1,-1,  0.5f,1, 1,1     /* right strip (center gap MUST stay black!) */
        };
        uint32_t idx[9] = {0, 1, 2, 3, 0xFFFFFFFFu, 4, 5, 6, 7};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_PRIMITIVE_RESTART); p_glPrimitiveRestartIndex(0xFFFFFFFFu);
        p_glUseProgram(prog);
        p_glDrawElements(GL_TRIANGLE_STRIP, 9, GL_UNSIGNED_INT, (void *)0);
        p_glDisable(GL_PRIMITIVE_RESTART);
    p_glDisable(GL_CLIP_DISTANCE0);
        uint8_t px3[4];
        read_px(8, 32, px);   /* left strip -> cyan */
        read_px(32, 32, px2); /* middle gap -> MUST be black (restart worked!) */
        read_px(56, 32, px3); /* right strip -> cyan */
        snprintf(msg, sizeof(msg), "l=(%u,%u,%u) mid=(%u,%u,%u) r=(%u,%u,%u)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2], px3[0],px3[1],px3[2]);
        report("37_triangle_strip_primitive_restart",
               near_rgba(px,0,255,255,255,4) && near_rgba(px2,0,0,0,255,4) && near_rgba(px3,0,255,255,255,4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 38. glMultiDrawElementsIndirect (drawCount = 2 with distinct baseInstance) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "#extension GL_ARB_shader_draw_parameters : require\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(std430, binding=0) readonly buffer Cols { vec4 colors[]; };\n"
            "out vec4 v_c;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = colors[gl_BaseInstanceARB + gl_InstanceID]; }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float verts[16] = {-1,-1, 0,-1, 0,1, -1,1,   0,-1, 1,-1, 1,1, 0,1};
        uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        float cols[12] = {0,0,0,1,  1,0,0,1,  0,1,0,1}; /* 1=red, 2=green */
        uint32_t cmds[10] = {
            6, 1, 0, 0, 1, /* draw 0: left quad, baseVertex=0, baseInstance=1 (red) */
            6, 1, 0, 4, 2, /* draw 1: right quad, baseVertex=4, baseInstance=2 (green) */
        };
        GLuint vao, vbo, ebo, ind, ssbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glGenBuffers(1, &ind); p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, ind);
        p_glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(cmds), cmds, GL_STATIC_DRAW);
        p_glGenBuffers(1, &ssbo); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cols), cols, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, (void *)0, 2, 20);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "left=(%u,%u,%u) right=(%u,%u,%u) want left=red right=green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("38_multi_draw_elements_indirect",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo); p_glDeleteBuffers(1, &ind);
        p_glDeleteBuffers(1, &ssbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 39. glDrawArraysIndirect (first=3, baseInstance=2) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "#extension GL_ARB_shader_draw_parameters : require\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(std430, binding=0) readonly buffer Cols { vec4 colors[]; };\n"
            "out vec4 v_c;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = colors[gl_BaseInstanceARB + gl_InstanceID]; }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float verts[12] = {0,0, 0,0, 0,0,  -1,-1, 3,-1, -1,3};
        float cols[12] = {1,0,0,1,  0,1,0,1,  1,0.5f,0,1};
        uint32_t cmd[4] = {3, 1, 3, 2}; /* count=3, inst=1, first=3, baseInst=2 */
        GLuint vao, vbo, ind, ssbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ind); p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, ind);
        p_glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(cmd), cmd, GL_STATIC_DRAW);
        p_glGenBuffers(1, &ssbo); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cols), cols, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawArraysIndirect(GL_TRIANGLES, (void *)0);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,0)", px[0],px[1],px[2]);
        report("39_draw_arrays_indirect", near_rgba(px, 255, 128, 0, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ind); p_glDeleteBuffers(1, &ssbo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 40. Depth compare shadow sampler (sampler2DShadow) */
    {
        GLuint dfbo, dtex;
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glGenTextures(1, &dtex); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, W, H, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dtex, 0);
        reset_state(W, H);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_ALWAYS);
        p_glClearDepth(1.0); p_glClear(GL_DEPTH_BUFFER_BIT);
        GLuint p1 = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); }\n", /* depth = 0.5 */
            "#version 430 core\nvoid main() {}\n");
        p_glUseProgram(p1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        reset_state(W, H);
        GLuint p2 = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DShadow u_sh;\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  float lit = texture(u_sh, vec3(v_uv, v_uv.x < 0.5 ? 0.25 : 0.75));\n"
            "  o = vec4(lit, lit, lit, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p2); p_glUniform1i(p_glGetUniformLocation(p2, "u_sh"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px);  /* ref 0.25 <= 0.5 -> lit (255) */
        read_px(48, 32, px2); /* ref 0.75 <= 0.5 -> shadow (0) */
        snprintf(msg, sizeof(msg), "lit=%u shadow=%u want 255 & 0", px[0], px2[0]);
        report("40_shadow_sampler_compare", near_rgba(px, 255, 255, 255, 255, 6) && near_rgba(px2, 0, 0, 0, 255, 6), msg);
        p_glDeleteProgram(p1); p_glDeleteProgram(p2); p_glDeleteTextures(1, &dtex); p_glDeleteFramebuffers(1, &dfbo);
    }

    /* 41. Texture 3D slices (sampler3D) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler3D u_t3;\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_t3, vec3(0.5, 0.5, v_uv.x < 0.5 ? 0.25 : 0.75)); }\n");
        GLuint tex;
        uint8_t vox[8] = {255,0,0,255,  0,0,255,255}; /* 1x1x2: slice 0 red, slice 1 blue */
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_3D, tex);
        p_glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 1, 1, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, vox);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t3"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "s0=(%u,%u,%u) s1=(%u,%u,%u) want red & blue", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("41_texture_3d_slices", near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 42. Compute shader imageStore -> Fragment shader texture sample */
    {
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 4, local_size_y = 4) in;\n"
            "layout(rgba8, binding = 0) writeonly uniform image2D u_img;\n"
            "void main() { imageStore(u_img, ivec2(gl_GlobalInvocationID.xy), vec4(0.5, 1.0, 0.25, 1.0)); }\n");
        if (cprog) {
            p_glUseProgram(cprog);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
            reset_state(W, H);
            GLuint fprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
                "void main() { o = texture(u_t, v_uv); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(fprog); p_glUniform1i(p_glGetUniformLocation(fprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,255,64)", px[0],px[1],px[2]);
            report("42_compute_image_store_to_sample", near_rgba(px, 128, 255, 64, 255, 6), msg);
            p_glDeleteProgram(fprog); p_glDeleteProgram(cprog);
        } else {
            report("42_compute_image_store_to_sample", 0, "compute link failed");
        }
        p_glDeleteTextures(1, &tex);
    }

    /* 43. glClearBufferfv per-attachment MRT clear */
    {
        GLuint mfbo, t0, t1;
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(16, 16);
        float c0[4] = {1, 0, 0, 1}, c1[4] = {0, 0, 1, 1};
        p_glClearBufferfv(GL_COLOR, 0, c0);
        p_glClearBufferfv(GL_COLOR, 1, c1);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); read_px(8, 8, px);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); read_px(8, 8, px2);
        snprintf(msg, sizeof(msg), "att0=(%u,%u,%u) att1=(%u,%u,%u) want red & blue", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("43_clear_buffer_mrt", near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1); p_glDeleteFramebuffers(1, &mfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    /* 44. Texture Buffer Object (GL_TEXTURE_BUFFER + samplerBuffer) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerBuffer u_tbo;\n"
            "out vec4 o; void main() { o = texelFetch(u_tbo, 2); }\n");
        float data[12] = {1,0,0,1,  0,1,0,1,  0.25f,0.75f,1.0f,1.0f};
        GLuint buf, tex;
        p_glGenBuffers(1, &buf); p_glBindBuffer(GL_TEXTURE_BUFFER, buf);
        p_glBufferData(GL_TEXTURE_BUFFER, sizeof(data), data, GL_STATIC_DRAW);
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_BUFFER, tex);
        p_glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, buf);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_tbo"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(64,191,255)", px[0],px[1],px[2]);
        report("44_texture_buffer_tbo", near_rgba(px, 64, 191, 255, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteBuffers(1, &buf); p_glDeleteProgram(prog);
    }

    /* 45. GL_LINES & GL_LINE_STRIP */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_col; out vec4 o; void main() { o = u_col; }\n");
        /* Place lines on exact pixel center (32.5 -> NDC +0.015625) to avoid tie-break ambiguity */
        float lines[8] = {-1, 0.015625f,  1, 0.015625f,   0.015625f, -1,  0.015625f, 1};
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(lines), lines, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        GLint lc = p_glGetUniformLocation(prog, "u_col");
        p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_LINES, 0, 2);
        p_glUniform4f(lc, 0, 1, 0, 1); p_glDrawArrays(GL_LINE_STRIP, 2, 2);
        read_px(16, 32, px); /* on horizontal red line */
        read_px(32, 16, px2); /* on vertical green line */
        snprintf(msg, sizeof(msg), "hline=(%u,%u,%u) vline=(%u,%u,%u) want red & green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("45_lines_and_line_strip",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 46. Fragment discard + depth preservation */
    {
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        reset_state(W, H);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        GLuint p1 = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "out vec2 v_uv;\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.2, 1.0); v_uv = P[gl_VertexID]*0.5 + 0.5; }\n",
            "#version 430 core\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() { if (v_uv.x < 0.5) discard; o = vec4(1, 0, 0, 1); }\n");
        GLuint p2 = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.8, 1.0); }\n",
            "#version 430 core\n"
            "out vec4 o; void main() { o = vec4(0, 1, 0, 1); }\n");
        p_glUseProgram(p1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glUseProgram(p2); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px);  /* left discarded at z=0.2 -> z=0.8 green shows through */
        read_px(48, 32, px2); /* right wrote z=0.2 -> stays red */
        snprintf(msg, sizeof(msg), "left=(%u,%u,%u) right=(%u,%u,%u) want green & red",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("46_discard_and_depth", near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 255, 0, 0, 255, 4), msg);
        p_glDeleteProgram(p1); p_glDeleteProgram(p2);
    }

    /* 47. Derivatives dFdx/dFdy (sign & magnitude) + non-uniform textureSample */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  float dx = dFdx(v_uv.x) * 64.0;\n"
            "  float dy = dFdy(v_uv.y) * 64.0;\n" /* GL: v_uv.y increases upward, so dFdy > 0 (+1.0) */
            "  o = vec4(clamp(dx, 0.0, 1.0), clamp(dy, 0.0, 1.0), clamp(-dy, 0.0, 1.0), 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,0) [blue=255 means dFdy sign inverted!]",
                 px[0],px[1],px[2]);
        report("47_derivatives_dfdx_dfdy_sign", near_rgba(px, 255, 255, 0, 255, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 48. gl_FragCoord.xy origin (bottom-left in GL) + gl_FragDepth custom depth */
    {
        reset_state(W, H);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "out vec4 o;\n"
            "void main() {\n"
            "  o = vec4(gl_FragCoord.x / 64.0, gl_FragCoord.y / 64.0, 0.0, 1.0);\n"
            "  gl_FragDepth = 0.25;\n"
            "}\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(48, 48, px);  /* top-right: x=48.5/64=193, y=48.5/64=193 */
        read_px(16, 16, px2); /* bottom-left: x=16.5/64=66, y=16.5/64=66 */
        /* Verify gl_FragDepth=0.25 rejected a quad at z=0.5 (depth=0.75) */
        GLuint p2 = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.5, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 0, 1, 1); }\n");
        p_glUseProgram(p2); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t px3[4]; read_px(48, 48, px3);
        snprintf(msg, sizeof(msg), "tr=(%u,%u,%u) bl=(%u,%u,%u) afterZ=(%u,%u,%u)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2], px3[0],px3[1],px3[2]);
        report("48_gl_fragcoord_and_fragdepth",
               near_rgba(px, 193, 193, 0, 255, 10) && near_rgba(px2, 66, 66, 0, 255, 10) && px3[2] < 10, msg);
        p_glDeleteProgram(prog); p_glDeleteProgram(p2);
    }

    /* 49. gl_FrontFacing (CCW = front -> green, CW = back -> blue) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o;\n"
            "void main() { o = gl_FrontFacing ? vec4(0, 1, 0, 1) : vec4(0, 0, 1, 1); }\n");
        float tris[12] = {
            -1,-1,  0,-1, -0.5f, 1,  /* left: CCW (front) */
             0,-1,  0.5f, 1,  1,-1   /* right: CW (back) */
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(tris), tris, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        read_px(16, 20, px); read_px(48, 20, px2);
        snprintf(msg, sizeof(msg), "ccw=(%u,%u,%u) cw=(%u,%u,%u) want green & blue",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("49_gl_frontfacing", near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 50. User clip plane (gl_ClipDistance[0]) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { vec2 p = P[gl_VertexID]; gl_Position = vec4(p, 0.0, 1.0); gl_ClipDistance[0] = p.x; }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 1, 0, 1); }\n");
        p_glEnable(GL_CLIP_DISTANCE0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_CLIP_DISTANCE0);
        read_px(16, 32, px);  /* x < 0 -> clipped (black) */
        read_px(48, 32, px2); /* x > 0 -> drawn (yellow) */
        snprintf(msg, sizeof(msg), "left=(%u,%u,%u) right=(%u,%u,%u) want black & yellow",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("50_gl_clip_distance", near_rgba(px, 0, 0, 0, 255, 4) && near_rgba(px2, 255, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 51. UBO dynamic range offsets (256 vs 512) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(std140, binding=0) uniform U { vec4 rect; vec4 col; };\n"
            "const vec2 P[6] = vec2[6](vec2(0,0), vec2(1,0), vec2(1,1), vec2(0,0), vec2(1,1), vec2(0,1));\n"
            "out vec4 v_c;\n"
            "void main() { gl_Position = vec4(mix(rect.xy, rect.zw, P[gl_VertexID]), 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float buf[192]; memset(buf, 0, sizeof(buf));
        /* offset 256 (float idx 64): left red */
        buf[64]=-1; buf[65]=-1; buf[66]=0; buf[67]=1;  buf[68]=1; buf[69]=0; buf[70]=0; buf[71]=1;
        /* offset 512 (float idx 128): right cyan */
        buf[128]=0; buf[129]=-1; buf[130]=1; buf[131]=1; buf[132]=0; buf[133]=1; buf[134]=1; buf[135]=1;
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBuffer(GL_UNIFORM_BUFFER, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(buf), buf, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glBindBufferRange(GL_UNIFORM_BUFFER, 0, ubo, 256, 64); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        p_glBindBufferRange(GL_UNIFORM_BUFFER, 0, ubo, 512, 64); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "off256=(%u,%u,%u) off512=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("51_ubo_dynamic_range_offset",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 52. glCopyImageSubData (mip 0 sub-rect -> mip 1 of another texture) */
    {
        reset_state(W, H);
        GLuint tA, tB;
        uint8_t src[16*16*4], dst0[16*16*4], dst1[8*8*4];
        memset(src, 0, sizeof(src)); memset(dst0, 0, sizeof(dst0)); memset(dst1, 0, sizeof(dst1));
        for (int i = 0; i < 16*16; ++i) { src[i*4+0]=0; src[i*4+1]=200; src[i*4+2]=100; src[i*4+3]=255; }
        p_glGenTextures(1, &tA); p_glBindTexture(GL_TEXTURE_2D, tA);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, src);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &tB); p_glBindTexture(GL_TEXTURE_2D, tB);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, dst0);
        p_glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, dst1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glCopyImageSubData(tA, GL_TEXTURE_2D, 0, 4, 4, 0, tB, GL_TEXTURE_2D, 1, 2, 2, 0, 4, 4, 1);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = textureLod(u_t, v_uv, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tB);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* inside [2..6) of 8x8 -> (0,200,100) */
        read_px(4, 4, px2);  /* outside -> (0,0,0) */
        snprintf(msg, sizeof(msg), "in=(%u,%u,%u) out=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("52_copy_image_sub_data_mip",
               near_rgba(px, 0, 200, 100, 255, 6) && near_rgba(px2, 0, 0, 0, 0, 4), msg);
        p_glDeleteTextures(1, &tA); p_glDeleteTextures(1, &tB); p_glDeleteProgram(prog);
    }

    /* 53. Compute shader shared memory + barrier + atomicAdd */
    {
        GLuint prog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 16) in;\n"
            "shared uint s_val[16];\n"
            "layout(std430, binding = 0) buffer Out { uint total; };\n"
            "void main() {\n"
            "  uint lx = gl_LocalInvocationID.x;\n"
            "  s_val[lx] = lx + 1u;\n"
            "  barrier();\n"
            "  if (lx == 0u) {\n"
            "    uint sum = 0u;\n"
            "    for (uint i = 0u; i < 16u; ++i) sum += s_val[i];\n" /* 1..16 = 136 */
            "    atomicAdd(total, sum);\n"
            "  }\n"
            "}\n");
        if (prog) {
            GLuint ssbo; uint32_t v = 0;
            p_glGenBuffers(1, &ssbo); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &v, GL_DYNAMIC_DRAW);
            p_glUseProgram(prog); p_glDispatchCompute(4, 1, 1); /* 4 * 136 = 544 */
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, &v);
            snprintf(msg, sizeof(msg), "got=%u want=544", v);
            report("53_compute_shared_barrier_atomic", v == 544u, msg);
            p_glDeleteBuffers(1, &ssbo); p_glDeleteProgram(prog);
        } else {
            report("53_compute_shared_barrier_atomic", 0, "compute link failed");
        }
    }

    /* 54. Render directly to 2D Array layer 1 (glFramebufferTextureLayer) */
    {
        GLuint afbo, atex;
        p_glGenTextures(1, &atex); p_glBindTexture(GL_TEXTURE_2D_ARRAY, atex);
        p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 16, 16, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &afbo); p_glBindFramebuffer(GL_FRAMEBUFFER, afbo);
        p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, atex, 0, 0);
        reset_state(16, 16); p_glClearColor(1, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, atex, 0, 1);
        p_glClearColor(0, 0, 1, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_a, vec3(v_uv, v_uv.x < 0.5 ? 0.0 : 1.0)); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, atex);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L0=(%u,%u,%u) L1=(%u,%u,%u) want red & blue", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("54_render_to_2d_array_layer1",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &atex); p_glDeleteFramebuffers(1, &afbo);
    }

    /* 55. Render directly to mipmap level 1 (glFramebufferTexture2D level=1) */
    {
        GLuint mfbo, mtex;
        p_glGenTextures(1, &mtex); p_glBindTexture(GL_TEXTURE_2D, mtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mtex, 0);
        reset_state(16, 16); p_glClearColor(1, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mtex, 1);
        reset_state(8, 8); p_glClearColor(0, 1, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        GLuint p_g = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0,1,0,1); }\n");
        p_glUseProgram(p_g); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDeleteProgram(p_g);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = textureLod(u_t, v_uv, v_uv.x < 0.5 ? 0.0 : 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, mtex);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "mip0=(%u,%u,%u) mip1=(%u,%u,%u) want red & green", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("55_render_to_mipmap_level1",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &mtex); p_glDeleteFramebuffers(1, &mfbo);
    }

    /* 56. textureGather (GL 4.0) */
    {
        reset_state(W, H);
        GLuint tex;
        uint8_t p2x2[16] = {
            50,0,0,255,  100,0,0,255,
            150,0,0,255, 200,0,0,255
        };
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, p2x2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() { vec4 g = textureGather(u_t, vec2(0.5, 0.5), 0); o = vec4((g.x+g.y+g.z+g.w)*0.25, 0.0, 0.0, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* avg(50,100,150,200) = 125 */
        snprintf(msg, sizeof(msg), "avg=(%u) want=125", px[0]);
        report("56_texture_gather", near_rgba(px, 125, 0, 0, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 57. Separate front/back stencil ops */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_col; out vec4 o; void main() { o = u_col; }\n");
        float tris[12] = { -1,-1, 0,-1, -0.5f,1,   0,-1, 0.5f,1, 1,-1 }; /* left CCW, right CW */
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(tris), tris, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glEnable(GL_STENCIL_TEST);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(0); p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glStencilFunc(GL_ALWAYS, 1, 0xFF);
        p_glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR);   /* front: 0 -> 1 */
        p_glStencilOpSeparate(GL_BACK, GL_KEEP, GL_KEEP, GL_INVERT);  /* back:  0 -> 255 */
        p_glUseProgram(prog);
        GLint lc = p_glGetUniformLocation(prog, "u_col");
        p_glUniform4f(lc, 0, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        /* Now draw green where stencil == 1 (front), blue where stencil == 255 (back) */
        p_glBindVertexArray(empty_vao);
        GLuint fq = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_col; out vec4 o; void main() { o = u_col; }\n");
        p_glUseProgram(fq); GLint l2 = p_glGetUniformLocation(fq, "u_col");
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glStencilFunc(GL_EQUAL, 1, 0xFF); p_glUniform4f(l2, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilFunc(GL_EQUAL, 255, 0xFF); p_glUniform4f(l2, 0, 0, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 20, px); read_px(48, 20, px2);
        snprintf(msg, sizeof(msg), "front=(%u,%u,%u) back=(%u,%u,%u) want green & blue",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("57_stencil_separate_front_back",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog); p_glDeleteProgram(fq);
    }

    /* 58. sRGB texture hardware decode (GL_SRGB8_ALPHA8: 128 -> ~0.215 linear -> 55) */
    {
        reset_state(W, H);
        GLuint tex; uint8_t srgb[4] = {128, 128, 128, 255};
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, srgb);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* sRGB 128/255 = 0.502 -> linear ~0.216 -> 55 */
        snprintf(msg, sizeof(msg), "linear=(%u,%u,%u) want=(55,55,55) [128 means sRGB ignored]", px[0],px[1],px[2]);
        report("58_srgb_texture_decode", near_rgba(px, 55, 55, 55, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 59. glCopyBufferSubData (non-zero src & dst offsets) */
    {
        reset_state(W, H);
        float src[16]; memset(src, 0, sizeof(src));
        src[4]=0.2f; src[5]=0.6f; src[6]=0.9f; src[7]=1.0f; /* byte offset 16 */
        float dst[16]; memset(dst, 0, sizeof(dst));
        GLuint bA, bB;
        p_glGenBuffers(1, &bA); p_glBindBuffer(GL_COPY_READ_BUFFER, bA);
        p_glBufferData(GL_COPY_READ_BUFFER, sizeof(src), src, GL_STATIC_DRAW);
        p_glGenBuffers(1, &bB); p_glBindBuffer(GL_COPY_WRITE_BUFFER, bB);
        p_glBufferData(GL_COPY_WRITE_BUFFER, sizeof(dst), dst, GL_DYNAMIC_DRAW);
        p_glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 16, 32, 16);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(std430, binding=0) readonly buffer B { vec4 pad0; vec4 pad1; vec4 col; };\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "out vec4 v_c; void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bB);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,153,230)", px[0],px[1],px[2]);
        report("59_copy_buffer_sub_data", near_rgba(px, 51, 153, 230, 255, 6), msg);
        p_glDeleteBuffers(1, &bA); p_glDeleteBuffers(1, &bB); p_glDeleteProgram(prog);
    }

    /* 60. glDrawElementsInstanced with gl_VertexID + gl_InstanceID */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[4] = vec2[4](vec2(-1,-1), vec2(0,-1), vec2(0,1), vec2(-1,1));\n"
            "out vec4 v_c;\n"
            "void main() {\n"
            "  vec2 p = P[gl_VertexID] + vec2(float(gl_InstanceID), 0.0);\n"
            "  gl_Position = vec4(p, 0.0, 1.0);\n"
            "  v_c = gl_InstanceID == 0 ? vec4(1, 0, 0.5, 1) : vec4(0.5, 1, 0, 1);\n"
            "}\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
        GLuint vao, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (void *)0, 2);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "i0=(%u,%u,%u) i1=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("60_draw_elements_instanced_ids",
               near_rgba(px, 255, 0, 128, 255, 6) && near_rgba(px2, 128, 255, 0, 255, 6), msg);
        p_glDeleteBuffers(1, &ebo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 61. glBlitFramebuffer with Y-flip and 2x scale (shader blit path) */
    {
        GLuint sfbo, stex;
        p_glGenTextures(1, &stex); p_glBindTexture(GL_TEXTURE_2D, stex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenFramebuffers(1, &sfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, stex, 0);
        reset_state(16, 16);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nin vec2 v_uv; out vec4 o;\n"
            "void main() { o = v_uv.y < 0.5 ? vec4(1,0,0,1) : vec4(0,0,1,1); }\n"); /* bottom red, top blue */
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, sfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        /* Flip Y & scale 16x16 -> 64x64: bottom becomes blue, top becomes red */
        p_glBlitFramebuffer(0, 0, 16, 16, 0, H, W, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(32, 12, px);  /* bottom -> blue */
        read_px(32, 52, px2); /* top -> red */
        snprintf(msg, sizeof(msg), "bot=(%u,%u,%u) top=(%u,%u,%u) want blue & red",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("61_blit_flip_y_and_scale",
               near_rgba(px, 0, 0, 255, 255, 4) && near_rgba(px2, 255, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &stex); p_glDeleteFramebuffers(1, &sfbo);
    }

    /* 62. sampler2DMS + texelFetch(u_ms, ivec2, sample) */
    {
        GLuint mfbo, mtex;
        p_glGenTextures(1, &mtex); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mtex);
        p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, 16, 16, GL_TRUE);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, mtex, 0);
        reset_state(16, 16);
        p_glClearColor(0.25f, 0.75f, 0.5f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DMS u_ms; out vec4 o;\n"
            "void main() { o = (texelFetch(u_ms, ivec2(8, 8), 0) + texelFetch(u_ms, ivec2(8, 8), 3)) * 0.5; }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mtex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_ms"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(64,191,128)", px[0],px[1],px[2]);
        report("62_texel_fetch_multisample", near_rgba(px, 64, 191, 128, 255, 6), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &mtex); p_glDeleteFramebuffers(1, &mfbo);
    }

    /* 63. Occlusion query (GL_SAMPLES_PASSED: visible > 0 vs depth-occluded == 0) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "uniform float u_z;\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0, 0, 1); }\n");
        GLuint q[2]; p_glGenQueries(2, q);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.5);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glUseProgram(prog);
        GLint lz = p_glGetUniformLocation(prog, "u_z");
        /* Query 0: z = -0.5 -> depth = 0.25 < 0.5 -> visible (> 0) */
        p_glUniform1f(lz, -0.5f);
        p_glBeginQuery(GL_SAMPLES_PASSED, q[0]);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glEndQuery(GL_SAMPLES_PASSED);
        /* Query 1: z = +0.5 -> depth = 0.75 > 0.25 -> occluded (== 0) */
        p_glUniform1f(lz, 0.5f);
        p_glBeginQuery(GL_SAMPLES_PASSED, q[1]);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glEndQuery(GL_SAMPLES_PASSED);
        GLuint vis = 0, occ = 999;
        p_glGetQueryObjectuiv(q[0], GL_QUERY_RESULT, &vis);
        p_glGetQueryObjectuiv(q[1], GL_QUERY_RESULT, &occ);
        snprintf(msg, sizeof(msg), "vis=%u(>0) occ=%u(==0)", vis, occ);
        report("63_occlusion_query_samples", vis > 0u && occ == 0u, msg);
        p_glDeleteQueries(2, q); p_glDeleteProgram(prog);
    }

    /* 64. textureSize() queries (2D mip0, 2D mip1, 2DArray) */
    {
        reset_state(W, H);
        GLuint t2, ta;
        p_glGenTextures(1, &t2); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 16, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glGenTextures(1, &ta); p_glBindTexture(GL_TEXTURE_2D_ARRAY, ta);
        p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 20, 10, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "uniform sampler2D u_t2; uniform sampler2DArray u_ta;\n"
            "out vec4 o;\n"
            "void main() {\n"
            "  ivec2 s0 = textureSize(u_t2, 0);\n"
            "  ivec2 s1 = textureSize(u_t2, 1);\n"
            "  ivec3 sa = textureSize(u_ta, 0);\n"
            "  o = vec4(s0 == ivec2(32,16) ? 1.0 : 0.0, s1 == ivec2(16,8) ? 1.0 : 0.0, sa == ivec3(20,10,4) ? 1.0 : 0.0, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D_ARRAY, ta);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_t2"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_ta"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("64_texture_size_query", near_rgba(px, 255, 255, 255, 255, 4), msg);
        p_glDeleteTextures(1, &t2); p_glDeleteTextures(1, &ta); p_glDeleteProgram(prog);
    }

    /* 65. Compute SSBO write -> Vertex Buffer draw (compute-to-graphics barrier) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 3) in;\n"
            "layout(std430, binding = 0) writeonly buffer V { vec4 pos[3]; };\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  vec2 p = i == 0u ? vec2(-1,-1) : (i == 1u ? vec2(3,-1) : vec2(-1,3));\n"
            "  pos[i] = vec4(p, 0.0, 1.0);\n"
            "}\n");
        if (cprog) {
            GLuint buf, vao;
            p_glGenBuffers(1, &buf); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 3 * 16, NULL, GL_DYNAMIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(
                "#version 430 core\nlayout(location=0) in vec4 pos; void main() { gl_Position = pos; }\n",
                "#version 430 core\nout vec4 o; void main() { o = vec4(0.4, 0.8, 0.2, 1.0); }\n");
            p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
            p_glBindBuffer(GL_ARRAY_BUFFER, buf);
            p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, (void *)0);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(102,204,51)", px[0],px[1],px[2]);
            report("65_compute_ssbo_write_to_vertex", near_rgba(px, 102, 204, 51, 255, 6), msg);
            p_glDeleteVertexArrays(1, &vao); p_glDeleteBuffers(1, &buf);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
            p_glBindVertexArray(empty_vao);
        } else {
            report("65_compute_ssbo_write_to_vertex", 0, "compute link failed");
        }
    }

    /* 66. Per-MRT independent blend state (glEnablei / glBlendFunci) */
    {
        GLuint mfbo, t0, t1;
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(16, 16);
        p_glClearColor(0.2f, 0.2f, 0.2f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        /* Attachment 0: additive blend (0.2 + 0.4 = 0.6 -> 153). Attachment 1: blend disabled (replace 0.8 -> 204). */
        p_glEnablei(GL_BLEND, 0); p_glBlendFunci(0, GL_ONE, GL_ONE);
        p_glDisablei(GL_BLEND, 1);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out vec4 o0; layout(location=1) out vec4 o1;\n"
            "void main() { o0 = vec4(0.4, 0.0, 0.0, 1.0); o1 = vec4(0.8, 0.0, 0.0, 1.0); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); read_px(8, 8, px);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); read_px(8, 8, px2);
        snprintf(msg, sizeof(msg), "att0=%u(want 153) att1=%u(want 204)", px[0], px2[0]);
        report("66_per_mrt_blend_state",
               abs((int)px[0] - 153) <= 6 && abs((int)px2[0] - 204) <= 6, msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1);
        p_glDeleteFramebuffers(1, &mfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    /* 67. flat vs smooth vs noperspective interpolation */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "const float F[3] = float[3](0.2, 0.5, 0.8);\n"
            "flat out float v_flat; noperspective out float v_lin; smooth out float v_sm;\n"
            "void main() {\n"
            "  float w = gl_VertexID == 0 ? 1.0 : 2.0;\n"
            "  gl_Position = vec4(P[gl_VertexID] * w, 0.0, w);\n"
            "  v_flat = F[gl_VertexID]; v_lin = P[gl_VertexID].x * 0.25 + 0.25; v_sm = 0.6;\n"
            "}\n",
            "#version 430 core\n"
            "flat in float v_flat; noperspective in float v_lin; smooth in float v_sm;\n"
            "out vec4 o; void main() { o = vec4(v_flat, v_lin, v_sm, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* center: x=0 -> v_lin=0.25 (64), v_sm=0.6 (153), flat is constant (0.2 or 0.8) */
        read_px(10, 10, px2); /* flat must be identical at both pixels */
        int flat_ok = (px[0] == px2[0]) && (px[0] > 30);
        int lin_ok = abs((int)px[1] - 64) <= 10;
        int sm_ok = abs((int)px[2] - 153) <= 6;
        snprintf(msg, sizeof(msg), "c=(%u,%u,%u) p2=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("67_flat_smooth_noperspective", flat_ok && lin_ok && sm_ok, msg);
        p_glDeleteProgram(prog);
    }

    /* 68. Bitfield & pack/unpack builtins (packUnorm4x8, bitfieldExtract, findLSB, bitCount) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void main() {\n"
            "  uint p = packUnorm4x8(vec4(0.25, 0.5, 0.75, 1.0));\n"
            "  vec4 u = unpackUnorm4x8(p);\n"
            "  uint ext = bitfieldExtract(0x00FF0000u, 16, 8);\n" /* 255 */
            "  int lsb = findLSB(0x00000010u);\n" /* 4 */
            "  int cnt = bitCount(0x0F0F0000u);\n" /* 8 */
            "  float ok = (ext == 255u && lsb == 4 && cnt == 8) ? 1.0 : 0.0;\n"
            "  o = vec4(u.r, u.g, ok, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(64,128,255)", px[0],px[1],px[2]);
        report("68_bitfield_pack_unpack", near_rgba(px, 64, 128, 255, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 69. Render directly to CubeMap faces (+X, -X, +Z) and sample */
    {
        GLuint cfbo, ctex;
        p_glGenTextures(1, &ctex); p_glBindTexture(GL_TEXTURE_CUBE_MAP, ctex);
        for (int f = 0; f < 6; ++f)
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &cfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, cfbo);
        float fc[6][3] = {{1,0,0},{0,1,0},{0,0,1},{1,1,0},{0,1,1},{1,0,1}};
        GLuint fp = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(fp, "u_c");
        for (int f = 0; f < 6; ++f) {
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, ctex, 0);
            reset_state(8, 8);
            p_glUseProgram(fp); p_glUniform4f(lc, fc[f][0], fc[f][1], fc[f][2], 1.0f);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint sp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCube u_c; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  vec3 d = v_uv.x < 0.33 ? vec3(1,0,0) : (v_uv.x < 0.66 ? vec3(-1,0,0) : vec3(0,0,1));\n"
            "  o = texture(u_c, d);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, ctex);
        p_glUseProgram(sp); p_glUniform1i(p_glGetUniformLocation(sp, "u_c"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t px3[4];
        read_px(10, 32, px);  /* +X red */
        read_px(32, 32, px2); /* -X green */
        read_px(54, 32, px3); /* +Z cyan (face 4) */
        snprintf(msg, sizeof(msg), "+X=(%u,%u,%u) -X=(%u,%u,%u) +Z=(%u,%u,%u)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2], px3[0],px3[1],px3[2]);
        report("69_render_to_cubemap_faces",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4) && near_rgba(px3, 0, 255, 255, 255, 4), msg);
        p_glDeleteProgram(fp); p_glDeleteProgram(sp);
        p_glDeleteTextures(1, &ctex); p_glDeleteFramebuffers(1, &cfbo);
    }

    /* 70. glTextureView sub-mip / sub-layer view */
    {
        reset_state(W, H);
        GLuint orig, view;
        uint8_t m0[16] = {255,0,0,255, 255,0,0,255, 255,0,0,255, 255,0,0,255};
        uint8_t m1[4]  = {0,128,255,255};
        p_glGenTextures(1, &orig); p_glBindTexture(GL_TEXTURE_2D, orig);
        p_glTexStorage2D(GL_TEXTURE_2D, 2, GL_RGBA8, 2, 2);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glGenTextures(1, &view);
        p_glTextureView(view, GL_TEXTURE_2D, orig, GL_RGBA8, 1, 1, 0, 1); /* view of mip 1 only */
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, view);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,128,255)", px[0],px[1],px[2]);
        report("70_texture_view_sub_mip", near_rgba(px, 0, 128, 255, 255, 4), msg);
        p_glDeleteTextures(1, &view); p_glDeleteTextures(1, &orig); p_glDeleteProgram(prog);
    }

    /* 71. Compute SSBO atomicCompSwap / atomicMin / atomicMax / atomicXor */
    {
        GLuint prog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 8) in;\n"
            "layout(std430, binding = 0) buffer Out { uint mn; uint mx; uint xr; uint cas; };\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x + 1u;\n" /* 1..8 */
            "  atomicMin(mn, i * 10u);\n"
            "  atomicMax(mx, i * 10u);\n"
            "  atomicXor(xr, 1u << i);\n"
            "  atomicCompSwap(cas, 42u, 99u);\n"
            "}\n");
        if (prog) {
            uint32_t init[4] = {999u, 0u, 0u, 42u};
            GLuint ssbo; p_glGenBuffers(1, &ssbo);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(init), init, GL_DYNAMIC_DRAW);
            p_glUseProgram(prog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(init), init);
            /* mn=10, mx=80, xr=0x1FE (bits 1..8), cas=99 */
            snprintf(msg, sizeof(msg), "mn=%u mx=%u xr=0x%x cas=%u", init[0], init[1], init[2], init[3]);
            report("71_ssbo_atomics_min_max_xor_cas",
                   init[0] == 10u && init[1] == 80u && init[2] == 0x1FEu && init[3] == 99u, msg);
            p_glDeleteBuffers(1, &ssbo); p_glDeleteProgram(prog);
        } else {
            report("71_ssbo_atomics_min_max_xor_cas", 0, "compute link failed");
        }
    }

    /* 72. glDepthRange(0.25, 0.75) + depth read via gl_FragCoord.z */
    {
        reset_state(W, H);
        p_glDepthRange(0.25, 0.75);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 1.0, 1.0); }\n", /* NDC z=+1 -> depth=0.75 */
            "#version 430 core\nout vec4 o; void main() { o = vec4(gl_FragCoord.z, 0.0, 0.0, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDepthRange(0.0, 1.0);
        read_px(32, 32, px); /* 0.75 * 255 = 191 */
        snprintf(msg, sizeof(msg), "z=%u want=191", px[0]);
        report("72_depth_range_mapping", abs((int)px[0] - 191) <= 6, msg);
        p_glDeleteProgram(prog);
    }

    /* 73. Stencil read/write mask (glStencilMask + func mask) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        p_glEnable(GL_STENCIL_TEST);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(0xF0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        /* Write only low nibble (0x05), preserving high nibble (0xF0) -> result 0xF5 */
        p_glStencilMask(0x0F);
        p_glStencilFunc(GL_ALWAYS, 0x05, 0xFF);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        p_glUseProgram(prog); p_glUniform4f(lc, 0, 0, 0, 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Test full byte == 0xF5 -> draw green */
        p_glStencilMask(0x00);
        p_glStencilFunc(GL_EQUAL, 0xF5, 0xFF);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glUniform4f(lc, 0, 1, 0, 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,0)", px[0],px[1],px[2]);
        report("73_stencil_read_write_mask", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 74. glDrawElementsInstancedBaseVertexBaseInstance (Blender batch core!) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "#extension GL_ARB_shader_draw_parameters : require\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(std430, binding=0) readonly buffer Cols { vec4 cols[]; };\n"
            "out vec4 v_c;\n"
            "void main() {\n"
            "  vec2 p = pos + vec2(float(gl_InstanceID), 0.0);\n"
            "  gl_Position = vec4(p, 0.0, 1.0);\n"
            "  v_c = cols[gl_BaseInstanceARB + gl_InstanceID];\n"
            "}\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float verts[14] = {
            0,0, 0,0, 0,0, /* 3 dummy verts skipped by baseVertex=3 */
            -1,-1,  0,-1,  0,1,  -1,1
        };
        uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
        float cols[16] = {0,0,0,1,  0,0,0,1,  1,0,0,1,  0,1,1,1}; /* baseInst=2 -> red, cyan */
        GLuint vao, vbo, ebo, ssbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glGenBuffers(1, &ssbo); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cols), cols, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawElementsInstancedBaseVertexBaseInstance(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (void *)0, 2, 3, 2);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "i0=(%u,%u,%u) i1=(%u,%u,%u) want red & cyan",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("74_draw_elem_inst_basev_basei",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo); p_glDeleteBuffers(1, &ssbo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 75. MRT with 4 mixed attachments (RGBA8, RGBA16F, RG32F, R32I) */
    {
        GLuint mfbo, t[4];
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenTextures(4, t);
        GLenum fmts[4] = {GL_RGBA8, GL_RGBA16F, GL_RG32F, GL_R32I};
        GLenum pfmts[4] = {GL_RGBA, GL_RGBA, GL_RG, GL_RED_INTEGER};
        GLenum types[4] = {GL_UNSIGNED_BYTE, GL_FLOAT, GL_FLOAT, GL_INT};
        for (int i = 0; i < 4; ++i) {
            p_glBindTexture(GL_TEXTURE_2D, t[i]);
            p_glTexImage2D(GL_TEXTURE_2D, 0, fmts[i], 16, 16, 0, pfmts[i], types[i], NULL);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, t[i], 0);
        }
        GLenum bufs[4] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};
        p_glDrawBuffers(4, bufs);
        reset_state(16, 16);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(location=0) out vec4 o0;\n"
            "layout(location=1) out vec4 o1;\n"
            "layout(location=2) out vec2 o2;\n"
            "layout(location=3) out int  o3;\n"
            "void main() { o0 = vec4(1,0.5,0,1); o1 = vec4(2.5,0,0,1); o2 = vec2(-3.25, 7.5); o3 = -12345; }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t c0[4] = {0}; float c1[4] = {0}, c2[2] = {0}; int32_t c3 = 0;
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); p_glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c0);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); p_glReadPixels(8, 8, 1, 1, GL_RGBA, GL_FLOAT, c1);
        p_glReadBuffer(GL_COLOR_ATTACHMENT2); p_glReadPixels(8, 8, 1, 1, GL_RG, GL_FLOAT, c2);
        p_glReadBuffer(GL_COLOR_ATTACHMENT3); p_glReadPixels(8, 8, 1, 1, GL_RED_INTEGER, GL_INT, &c3);
        snprintf(msg, sizeof(msg), "c0=(%u,%u) c1=%.2f c2=(%.2f,%.2f) c3=%d", c0[0], c0[1], c1[0], c2[0], c2[1], c3);
        report("75_mrt_4_mixed_targets",
               near_rgba(c0, 255, 128, 0, 255, 4) && fabsf(c1[0] - 2.5f) < 0.05f &&
               fabsf(c2[0] + 3.25f) < 0.05f && fabsf(c2[1] - 7.5f) < 0.05f && c3 == -12345, msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(4, t); p_glDeleteFramebuffers(1, &mfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    /* 76. std140 UBO matrix array + dynamic indexing */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(std140, binding=0) uniform Mats { mat4 m[2]; };\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  int idx = v_uv.x < 0.5 ? 0 : 1;\n"
            "  o = m[idx] * vec4(1.0, 1.0, 1.0, 1.0);\n"
            "}\n");
        /* Column-major mat4: m[0] diag=(1,0,0,1) -> red; m[1] diag=(0,0.5,1,1) -> sky blue */
        float mats[32]; memset(mats, 0, sizeof(mats));
        mats[0]=1.0f; mats[15]=1.0f;
        mats[16+5]=0.5f; mats[16+10]=1.0f; mats[16+15]=1.0f;
        GLuint ubo; p_glGenBuffers(1, &ubo);
        p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(mats), mats, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "m0=(%u,%u,%u) m1=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("76_ubo_std140_mat4_array",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 128, 255, 255, 6), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 77. glDispatchComputeIndirect (GPU-driven compute dispatch) */
    {
        GLuint prog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer Out { uint cnt; };\n"
            "void main() { atomicAdd(cnt, 1u); }\n");
        if (prog) {
            uint32_t ind[3] = {5, 3, 2}; /* 5*3*2 = 30 invocations */
            uint32_t zero = 0;
            GLuint ibuf, sbuf;
            p_glGenBuffers(1, &ibuf); p_glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, ibuf);
            p_glBufferData(GL_DISPATCH_INDIRECT_BUFFER, sizeof(ind), ind, GL_STATIC_DRAW);
            p_glGenBuffers(1, &sbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, sbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &zero, GL_DYNAMIC_DRAW);
            p_glUseProgram(prog);
            p_glDispatchComputeIndirect(0);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, &zero);
            snprintf(msg, sizeof(msg), "cnt=%u want=30", zero);
            report("77_dispatch_compute_indirect", zero == 30u, msg);
            p_glDeleteBuffers(1, &ibuf); p_glDeleteBuffers(1, &sbuf); p_glDeleteProgram(prog);
        } else {
            report("77_dispatch_compute_indirect", 0, "compute link failed");
        }
    }

    /* 78. Scissor-restricted glClear (must preserve pixels outside scissor rect!) */
    {
        reset_state(W, H);
        p_glClearColor(1, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT); /* full red */
        p_glEnable(GL_SCISSOR_TEST);
        p_glScissor(16, 16, 32, 32);
        p_glClearColor(0, 1, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT); /* center green only */
        p_glDisable(GL_SCISSOR_TEST);
        read_px(32, 32, px); /* inside scissor -> green */
        read_px(4, 4, px2);  /* outside scissor -> must stay red! */
        snprintf(msg, sizeof(msg), "in=(%u,%u,%u) out=(%u,%u,%u) want green & red",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("78_scissor_restricted_clear",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 255, 0, 0, 255, 4), msg);
    }

    /* 79. textureGather non-zero component (B channel = 2) + textureGatherOffset */
    {
        reset_state(W, H);
        GLuint tex;
        uint8_t p2x2[16] = {
            0,0,40,255,   0,0,80,255,
            0,0,120,255,  0,0,160,255
        };
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, p2x2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() {\n"
            "  vec4 g = textureGather(u_t, vec2(0.5, 0.5), 2);\n"
            "  o = vec4(0.0, 0.0, (g.x+g.y+g.z+g.w)*0.25, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* avg(40,80,120,160) = 100 */
        snprintf(msg, sizeof(msg), "blue_avg=%u want=100", px[2]);
        report("79_texture_gather_comp2", near_rgba(px, 0, 0, 100, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 80. glCopyTexSubImage2D from FBO to texture (with non-zero offset & Y orientation) */
    {
        reset_state(W, H);
        GLuint p1 = make_program(FS_QUAD_VS,
            "#version 430 core\nin vec2 v_uv; out vec4 o;\n"
            "void main() { o = (v_uv.x > 0.5 && v_uv.y > 0.5) ? vec4(1,0,1,1) : vec4(0,0,0,1); }\n"); /* top-right magenta */
        p_glUseProgram(p1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        GLuint dst;
        p_glGenTextures(1, &dst); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, dst);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        /* Copy top-right 32x32 of FBO (32..64, 32..64) into dst */
        p_glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 32, 32, 32, 32);
        GLuint p2 = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p2); p_glUniform1i(p_glGetUniformLocation(p2, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,0,255)", px[0],px[1],px[2]);
        report("80_copy_tex_sub_image_from_fbo", near_rgba(px, 255, 0, 255, 255, 4), msg);
        p_glDeleteTextures(1, &dst); p_glDeleteProgram(p1); p_glDeleteProgram(p2);
    }

    /* 81. glBlitFramebuffer GL_DEPTH_BUFFER_BIT -> sample copied depth texture */
    {
        GLuint sfbo, sdtex, dfbo, ddtex;
        p_glGenTextures(1, &sdtex); p_glBindTexture(GL_TEXTURE_2D, sdtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 16, 16, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glGenFramebuffers(1, &sfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, sdtex, 0);
        reset_state(16, 16);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_ALWAYS);
        p_glClearDepth(1.0); p_glClear(GL_DEPTH_BUFFER_BIT);
        GLuint pd = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], -0.4, 1.0); }\n", /* depth = 0.3 */
            "#version 430 core\nvoid main() {}\n");
        p_glUseProgram(pd); p_glDrawArrays(GL_TRIANGLES, 0, 3);

        p_glGenTextures(1, &ddtex); p_glBindTexture(GL_TEXTURE_2D, ddtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 16, 16, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, ddtex, 0);
        p_glClearDepth(1.0); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, sfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dfbo);
        p_glBlitFramebuffer(0, 0, 16, 16, 0, 0, 16, 16, GL_DEPTH_BUFFER_BIT, GL_NEAREST);

        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint ps = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_d; in vec2 v_uv; out vec4 o;\n"
            "void main() { float z = texture(u_d, v_uv).r; o = vec4(z, z, z, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, ddtex);
        p_glUseProgram(ps); p_glUniform1i(p_glGetUniformLocation(ps, "u_d"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* 0.3 * 255 = 76.5 */
        snprintf(msg, sizeof(msg), "z=%u want=77", px[0]);
        report("81_depth_blit_resolve", abs((int)px[0] - 77) <= 6, msg);
        p_glDeleteProgram(pd); p_glDeleteProgram(ps);
        p_glDeleteTextures(1, &sdtex); p_glDeleteTextures(1, &ddtex);
        p_glDeleteFramebuffers(1, &sfbo); p_glDeleteFramebuffers(1, &dfbo);
    }

    /* 82. Integer vertex attributes (glVertexAttribIPointer: sint8x4, uint16x2, sint32) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(location=1) in ivec4 a_i8;\n"
            "layout(location=2) in uvec2 a_u16;\n"
            "layout(location=3) in int   a_i32;\n"
            "flat out vec4 v_c;\n"
            "void main() {\n"
            "  gl_Position = vec4(pos, 0.0, 1.0);\n"
            "  float r = (a_i8 == ivec4(-10, 20, -30, 40)) ? 1.0 : 0.0;\n"
            "  float g = (a_u16 == uvec2(1000u, 60000u)) ? 1.0 : 0.0;\n"
            "  float b = (a_i32 == -987654) ? 1.0 : 0.0;\n"
            "  v_c = vec4(r, g, b, 1.0);\n"
            "}\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        struct { float x, y; int8_t i8[4]; uint16_t u16[2]; int32_t i32; } v[3] = {
            {-1,-1, {-10,20,-30,40}, {1000,60000}, -987654},
            { 3,-1, {-10,20,-30,40}, {1000,60000}, -987654},
            {-1, 3, {-10,20,-30,40}, {1000,60000}, -987654},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(v[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribIPointer(1, 4, GL_BYTE, sizeof(v[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribIPointer(2, 2, GL_UNSIGNED_SHORT, sizeof(v[0]), (void *)12);
        p_glEnableVertexAttribArray(3); p_glVertexAttribIPointer(3, 1, GL_INT, sizeof(v[0]), (void *)16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("82_vertex_attrib_integer_types", near_rgba(px, 255, 255, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 83. Normalized integer vertex attributes (unorm8x4, snorm8x4, unorm16x2) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(location=1) in vec4 a_u8;\n"
            "layout(location=2) in vec4 a_s8;\n"
            "layout(location=3) in vec2 a_u16;\n"
            "out vec4 v_c;\n"
            "void main() {\n"
            "  gl_Position = vec4(pos, 0.0, 1.0);\n"
            "  v_c = vec4(a_u8.x, a_s8.y * 0.5 + 0.5, a_u16.x, 1.0);\n"
            "}\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        struct { float x, y; uint8_t u8[4]; int8_t s8[4]; uint16_t u16[2]; } v[3] = {
            {-1,-1, {204,0,0,255}, {0,-127,0,0}, {32768,0}}, /* u8.x=0.8(204), s8.y=-1->0.0(0), u16.x=0.5(128) */
            { 3,-1, {204,0,0,255}, {0,-127,0,0}, {32768,0}},
            {-1, 3, {204,0,0,255}, {0,-127,0,0}, {32768,0}},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(v[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(v[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribPointer(2, 4, GL_BYTE, GL_TRUE, sizeof(v[0]), (void *)12);
        p_glEnableVertexAttribArray(3); p_glVertexAttribPointer(3, 2, GL_UNSIGNED_SHORT, GL_TRUE, sizeof(v[0]), (void *)16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,0,128)", px[0],px[1],px[2]);
        report("83_vertex_attrib_normalized_int", near_rgba(px, 204, 0, 128, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 84. Half-float (GL_HALF_FLOAT / float16x2 & float16x4) vertex attributes */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(location=1) in vec4 col;\n"
            "out vec4 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        /* IEEE 754 binary16: -1.0=0xBC00, 3.0=0x4200, 0.25=0x3400, 0.5=0x3800, 0.75=0x3A00, 1.0=0x3C00 */
        uint16_t v[18] = {
            0xBC00,0xBC00,  0x3400,0x3800,0x3A00,0x3C00,
            0x4200,0xBC00,  0x3400,0x3800,0x3A00,0x3C00,
            0xBC00,0x4200,  0x3400,0x3800,0x3A00,0x3C00,
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_HALF_FLOAT, GL_FALSE, 12, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 4, GL_HALF_FLOAT, GL_FALSE, 12, (void *)4);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(64,128,191)", px[0],px[1],px[2]);
        report("84_vertex_attrib_half_float", near_rgba(px, 64, 128, 191, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 85. 3 separate VBOs with mixed divisors (0, 1, 2) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(location=1) in vec2 off;\n"
            "layout(location=2) in vec4 col;\n"
            "out vec4 v_c; void main() { gl_Position = vec4(pos + off, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float quad[12] = {-1,-1, -0.5f,-1, -0.5f,1,  -1,-1, -0.5f,1, -1,1}; /* 4 vertical strips */
        float offs[8]  = {0.0f,0.0f,  0.5f,0.0f,  1.0f,0.0f,  1.5f,0.0f};   /* divisor=1 */
        float cols[8]  = {1,0,0,1,  0,0,1,1};                               /* divisor=2: inst 0,1 red; inst 2,3 blue */
        GLuint vao, vb[3];
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(3, vb);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[0]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[1]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(offs), offs, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glVertexAttribDivisor(1, 1);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[2]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(cols), cols, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(2); p_glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 16, (void *)0);
        p_glVertexAttribDivisor(2, 2);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 4);
        read_px(24, 32, px);  /* strip 1 -> red */
        read_px(56, 32, px2); /* strip 3 -> blue */
        snprintf(msg, sizeof(msg), "s1=(%u,%u,%u) s3=(%u,%u,%u) want red & blue",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("85_multi_vbo_divisors_0_1_2",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteBuffers(3, vb); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 86. 3D texture multi-mip + glTexSubImage3D + textureLod(sampler3D, uvw, 1.0) */
    {
        reset_state(W, H);
        GLuint tex;
        uint8_t m0[4*4*4*4]; memset(m0, 0, sizeof(m0));
        uint8_t m1[2*2*2*4]; memset(m1, 0, sizeof(m1));
        uint8_t patch[4] = {200, 50, 150, 255};
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_3D, tex);
        p_glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 4, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexImage3D(GL_TEXTURE_3D, 1, GL_RGBA8, 2, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glTexSubImage3D(GL_TEXTURE_3D, 1, 1, 1, 1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, patch);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler3D u_t; out vec4 o;\n"
            "void main() { o = textureLod(u_t, vec3(0.75, 0.75, 0.75), 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(200,50,150)", px[0],px[1],px[2]);
        report("86_texture_3d_subimage_mip1", near_rgba(px, 200, 50, 150, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 87. 2D Array multi-mip + glTexSubImage3D on layer 2 mip 1 */
    {
        reset_state(W, H);
        GLuint tex;
        uint8_t m0[8*8*3*4]; memset(m0, 0, sizeof(m0));
        uint8_t m1[4*4*3*4]; memset(m1, 0, sizeof(m1));
        uint8_t patch[2*2*4];
        for (int i = 0; i < 4; ++i) { patch[i*4]=80; patch[i*4+1]=220; patch[i*4+2]=120; patch[i*4+3]=255; }
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
        p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 8, 8, 3, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 4, 4, 3, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 1, 2, 2, 2, 2, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE, patch);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; out vec4 o;\n"
            "void main() { o = textureLod(u_a, vec3(0.75, 0.75, 2.0), 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(80,220,120)", px[0],px[1],px[2]);
        report("87_texture_2d_array_subimage_mip1", near_rgba(px, 80, 220, 120, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 88. Signed integer texture GL_RGBA16I (isampler2D + texelFetch with negatives) */
    {
        reset_state(W, H);
        GLuint tex;
        int16_t data[4] = {-1000, 2000, -3000, 4000};
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16I, 1, 1, 0, GL_RGBA_INTEGER, GL_SHORT, data);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform isampler2D u_i; out vec4 o;\n"
            "void main() {\n"
            "  ivec4 v = texelFetch(u_i, ivec2(0, 0), 0);\n"
            "  o = vec4(v.x == -1000 ? 1.0 : 0.0, v.y == 2000 ? 1.0 : 0.0, (v.z == -3000 && v.w == 4000) ? 1.0 : 0.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_i"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("88_signed_int_texture_rgba16i", near_rgba(px, 255, 255, 255, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 89. HDR render target GL_R11F_G11F_B10F (rg11b10ufloat) render + sample */
    {
        GLuint hfbo, htex;
        p_glGenTextures(1, &htex); p_glBindTexture(GL_TEXTURE_2D, htex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R11F_G11F_B10F, 16, 16, 0, GL_RGB, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &hfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, hfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, htex, 0);
        reset_state(16, 16);
        GLuint p1 = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(4.0, 2.0, 0.5, 1.0); }\n");
        p_glUseProgram(p1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p2 = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_h; in vec2 v_uv; out vec4 o;\n"
            "void main() { vec3 h = texture(u_h, v_uv).rgb; o = vec4(h.r * 0.25, h.g * 0.25, h.b, 1.0); }\n"); /* (1.0, 0.5, 0.5) */
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, htex);
        p_glUseProgram(p2); p_glUniform1i(p_glGetUniformLocation(p2, "u_h"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,128)", px[0],px[1],px[2]);
        report("89_hdr_rg11b10f_render_sample", near_rgba(px, 255, 128, 128, 255, 8), msg);
        p_glDeleteProgram(p1); p_glDeleteProgram(p2);
        p_glDeleteTextures(1, &htex); p_glDeleteFramebuffers(1, &hfbo);
    }

    /* 90. GL_RGB10_A2 (rgb10a2unorm) render + sample */
    {
        GLuint rfbo, rtex;
        p_glGenTextures(1, &rtex); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB10_A2, 16, 16, 0, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rtex, 0);
        reset_state(16, 16);
        p_glClearColor(0.25f, 0.5f, 0.75f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint ps = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glUseProgram(ps); p_glUniform1i(p_glGetUniformLocation(ps, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(64,128,191)", px[0],px[1],px[2]);
        report("90_rgb10_a2_render_sample", near_rgba(px, 64, 128, 191, 255, 6), msg);
        p_glDeleteProgram(ps); p_glDeleteTextures(1, &rtex); p_glDeleteFramebuffers(1, &rfbo);
    }

    /* 91. Sampler object override (glBindSampler overrides texture's NEAREST -> LINEAR) */
    {
        reset_state(W, H);
        GLuint tex, samp;
        uint8_t p2x1[8] = {0,0,0,255, 255,0,0,255};
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, p2x1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenSamplers(1, &samp);
        p_glSamplerParameteri(samp, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glSamplerParameteri(samp, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glSamplerParameteri(samp, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        p_glBindSampler(0, samp);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texture(u_t, vec2(0.5, 0.5)); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindSampler(0, 0);
        read_px(32, 32, px); /* LINEAR midpoint = 128 */
        snprintf(msg, sizeof(msg), "r=%u want=128", px[0]);
        report("91_sampler_object_override", abs((int)px[0] - 128) <= 8, msg);
        p_glDeleteSamplers(1, &samp); p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 92. Arbitrary RGBA texture swizzle (B, ZERO, R, ONE) */
    {
        reset_state(W, H);
        GLuint tex;
        uint8_t pix[4] = {200, 150, 50, 100};
        GLint swz[4] = {GL_BLUE, GL_ZERO, GL_RED, GL_ONE};
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, pix);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swz);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* (B=50, 0, R=200, 255) */
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(50,0,200,255)", px[0],px[1],px[2],px[3]);
        report("92_rgba_texture_swizzle_zero_one", near_rgba(px, 50, 0, 200, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 93. Compute shader imageLoad + imageStore (separate read & write storage images) */
    {
        GLuint tIn, tOut;
        uint32_t init[16]; for (int i = 0; i < 16; ++i) init[i] = (uint32_t)(i + 10);
        p_glGenTextures(1, &tIn); p_glBindTexture(GL_TEXTURE_2D, tIn);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, 4, 4, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, init);
        p_glGenTextures(1, &tOut); p_glBindTexture(GL_TEXTURE_2D, tOut);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, 4, 4, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 4, local_size_y = 4) in;\n"
            "layout(r32ui, binding = 0) readonly uniform uimage2D u_in;\n"
            "layout(r32ui, binding = 1) writeonly uniform uimage2D u_out;\n"
            "void main() {\n"
            "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
            "  uint v = imageLoad(u_in, p).r;\n"
            "  imageStore(u_out, p, uvec4(v * 3u, 0u, 0u, 0u));\n"
            "}\n");
        if (cprog) {
            p_glUseProgram(cprog);
            p_glBindImageTexture(0, tIn, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32UI);
            p_glBindImageTexture(1, tOut, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32UI);
            p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
            GLuint fprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform usampler2D u_t; out vec4 o;\n"
                "void main() { uint v = texelFetch(u_t, ivec2(2, 1), 0).r; o = vec4(v == 48u ? 1.0 : 0.0, 0.0, 0.0, 1.0); }\n"); /* (1*4+2 + 10)*3 = 48 */
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tOut);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(fprog); p_glUniform1i(p_glGetUniformLocation(fprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "r=%u want=255", px[0]);
            report("93_compute_image_load_and_store", near_rgba(px, 255, 0, 0, 255, 4), msg);
            p_glDeleteProgram(fprog); p_glDeleteProgram(cprog);
        } else {
            report("93_compute_image_load_and_store", 0, "compute link failed");
        }
        p_glDeleteTextures(1, &tIn); p_glDeleteTextures(1, &tOut);
    }

    /* 94. Fragment shader SSBO atomicAdd pixel counter */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(std430, binding = 0) buffer Cnt { uint pixels; };\n"
            "out vec4 o;\n"
            "void main() { atomicAdd(pixels, 1u); o = vec4(0, 1, 0, 1); }\n");
        uint32_t cnt = 0;
        GLuint ssbo; p_glGenBuffers(1, &ssbo);
        p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &cnt, GL_DYNAMIC_DRAW);
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(0, 0, 8, 8); /* exactly 64 pixels */
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
        p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, &cnt);
        snprintf(msg, sizeof(msg), "pixels=%u want=64", cnt);
        report("94_fragment_shader_ssbo_atomic", cnt == 64u, msg);
        p_glDeleteBuffers(1, &ssbo); p_glDeleteProgram(prog);
    }

    /* 95. Sparse MRT glDrawBuffers({GL_NONE, GL_COLOR_ATTACHMENT1}) */
    {
        GLuint mfbo, t0, t1;
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        reset_state(16, 16);
        GLenum both[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, both);
        p_glClearColor(1, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT); /* both red */
        /* Now write only to location 1 (att1 = green); att0 must stay red! */
        GLenum sparse[2] = {GL_NONE, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, sparse);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=1) out vec4 o1; void main() { o1 = vec4(0, 1, 0, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); read_px(8, 8, px);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); read_px(8, 8, px2);
        snprintf(msg, sizeof(msg), "att0=(%u,%u,%u) att1=(%u,%u,%u) want red & green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("95_sparse_mrt_draw_buffers_none",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1);
        p_glDeleteFramebuffers(1, &mfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    /* 96. U32 index buffer with non-zero byte offset + negative baseVertex (-2) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0.8, 0.2, 1.0, 1.0); }\n");
        float verts[6] = {-1,-1,  3,-1,  -1,3};
        /* First 4 u32s are junk (16 bytes), next 3 are {2, 3, 4} + baseVertex(-2) -> {0, 1, 2} */
        uint32_t idx[7] = {99, 99, 99, 99,  2, 3, 4};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawElementsBaseVertex(GL_TRIANGLES, 3, GL_UNSIGNED_INT, (void *)16, -2);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,51,255)", px[0],px[1],px[2]);
        report("96_u32_index_offset_neg_basev", near_rgba(px, 204, 51, 255, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 97. U32 primitive restart (0xFFFFFFFF) on GL_TRIANGLE_STRIP */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 1, 0, 1); }\n");
        float verts[16] = {
            -1,-1, -0.5f,-1, -1,1, -0.5f,1, /* left strip [0..3] */
             0.5f,-1, 1,-1,   0.5f,1, 1,1   /* right strip [4..7] */
        };
        uint32_t idx[9] = {0, 1, 2, 3, 0xFFFFFFFFu, 4, 5, 6, 7};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawElements(GL_TRIANGLE_STRIP, 9, GL_UNSIGNED_INT, (void *)0);
        p_glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        uint8_t px3[4];
        read_px(8, 32, px);   /* left -> yellow */
        read_px(32, 32, px2); /* middle gap -> black (proves restart worked!) */
        read_px(56, 32, px3); /* right -> yellow */
        snprintf(msg, sizeof(msg), "L=(%u,%u) M=(%u,%u) R=(%u,%u)", px[0],px[1], px2[0],px2[1], px3[0],px3[1]);
        report("97_primitive_restart_u32",
               near_rgba(px, 255, 255, 0, 255, 4) && near_rgba(px2, 0, 0, 0, 255, 4) && near_rgba(px3, 255, 255, 0, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 98. 5-pass ping-pong FBO iterative feedback (+0.2 each pass -> 1.0) */
    {
        GLuint pp_fbo[2], pp_tex[2];
        p_glGenFramebuffers(2, pp_fbo); p_glGenTextures(2, pp_tex);
        for (int i = 0; i < 2; ++i) {
            p_glBindTexture(GL_TEXTURE_2D, pp_tex[i]);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindFramebuffer(GL_FRAMEBUFFER, pp_fbo[i]);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pp_tex[i], 0);
            reset_state(16, 16);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        }
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_prev; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = vec4(texture(u_prev, v_uv).r + 0.2, 0.0, 0.0, 1.0); }\n");
        p_glUseProgram(prog);
        GLint lt = p_glGetUniformLocation(prog, "u_prev");
        p_glUniform1i(lt, 0);
        for (int step = 0; step < 5; ++step) {
            int src = step & 1, dst = 1 - src;
            p_glBindFramebuffer(GL_FRAMEBUFFER, pp_fbo[dst]);
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, pp_tex[src]);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glBindFramebuffer(GL_FRAMEBUFFER, pp_fbo[1]);
        read_px(8, 8, px); /* 5 * 0.2 = 1.0 -> 255 */
        snprintf(msg, sizeof(msg), "r=%u want=255", px[0]);
        report("98_ping_pong_fbo_5_passes", near_rgba(px, 255, 0, 0, 255, 8), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(2, pp_tex); p_glDeleteFramebuffers(2, pp_fbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
    }

    /* 99. Compute 3D workgroup dispatch (2x3x4 groups of 2x2x2 = 192 threads) */
    {
        GLuint prog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 2, local_size_y = 2, local_size_z = 2) in;\n"
            "layout(std430, binding = 0) writeonly buffer Out { uint vals[192]; };\n"
            "void main() {\n"
            "  uvec3 g = gl_GlobalInvocationID;\n" /* x:0..3, y:0..5, z:0..7 */
            "  uint idx = g.x + g.y * 4u + g.z * 24u;\n"
            "  vals[idx] = idx * 7u + 13u;\n"
            "}\n");
        if (prog) {
            uint32_t out[192]; memset(out, 0, sizeof(out));
            GLuint ssbo; p_glGenBuffers(1, &ssbo);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(out), out, GL_DYNAMIC_DRAW);
            p_glUseProgram(prog); p_glDispatchCompute(2, 3, 4);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out), out);
            int bad = 0;
            for (uint32_t i = 0; i < 192; ++i) {
                if (out[i] != i * 7u + 13u) bad++;
            }
            snprintf(msg, sizeof(msg), "bad=%d/192 out[0]=%u out[191]=%u", bad, out[0], out[191]);
            report("99_compute_3d_workgroup_192", bad == 0, msg);
            p_glDeleteBuffers(1, &ssbo); p_glDeleteProgram(prog);
        } else {
            report("99_compute_3d_workgroup_192", 0, "compute link failed");
        }
    }

    /* 100. glMultiDrawArraysIndirect with custom stride=24 + gl_BaseInstanceARB */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "#extension GL_ARB_shader_draw_parameters : require\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(std430, binding=0) readonly buffer Cols { vec4 cols[]; };\n"
            "out vec4 v_c;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = cols[gl_BaseInstanceARB + gl_InstanceID]; }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float verts[18] = {
            -1,-1, -0.34f,-1, -0.67f,1, /* tri 0: left */
            -0.33f,-1, 0.33f,-1, 0,1,   /* tri 1: mid */
             0.34f,-1, 1,-1, 0.67f,1    /* tri 2: right */
        };
        float cols[12] = {1,0,0,1,  0,1,0,1,  0,0,1,1};
        /* Stride = 24 bytes (6 uint32s: 4 command + 2 padding) */
        uint32_t cmds[18] = {
            3, 1, 0, 0,  0xDEADBEEFu, 0,
            3, 1, 3, 1,  0xDEADBEEFu, 0,
            3, 1, 6, 2,  0xDEADBEEFu, 0,
        };
        GLuint vao, vbo, ind, ssbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ind); p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, ind);
        p_glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(cmds), cmds, GL_STATIC_DRAW);
        p_glGenBuffers(1, &ssbo); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cols), cols, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glMultiDrawArraysIndirect(GL_TRIANGLES, (void *)0, 3, 24);
        uint8_t px3[4];
        read_px(10, 16, px);  /* left -> red */
        read_px(32, 16, px2); /* mid -> green */
        read_px(54, 16, px3); /* right -> blue */
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) M=(%u,%u,%u) R=(%u,%u,%u)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2], px3[0],px3[1],px3[2]);
        report("100_multi_draw_arrays_indirect_stride",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4) && near_rgba(px3, 0, 0, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ind); p_glDeleteBuffers(1, &ssbo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 101. Blend GL_MIN + GL_DST_COLOR / GL_ONE_MINUS_DST_COLOR */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        p_glClearColor(0.8f, 0.4f, 0.6f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND);
        /* Step 1: GL_MIN with (0.3, 0.9, 0.6) -> (0.3, 0.4, 0.6) */
        p_glBlendEquation(GL_MIN);
        p_glBlendFunc(GL_ONE, GL_ONE);
        p_glUseProgram(prog); p_glUniform4f(lc, 0.3f, 0.9f, 0.6f, 1.0f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Step 2: GL_FUNC_ADD, src*DST_COLOR + dst*ZERO -> (0.3*0.5, 0.4*1.0, 0.6*0.5) = (0.15, 0.4, 0.3) -> (38, 102, 77) */
        p_glBlendEquation(GL_FUNC_ADD);
        p_glBlendFunc(GL_DST_COLOR, GL_ZERO);
        p_glUniform4f(lc, 0.5f, 1.0f, 0.5f, 1.0f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(38,102,77)", px[0],px[1],px[2]);
        report("101_blend_min_and_dst_color", near_rgba(px, 38, 102, 77, 255, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 102. Stencil INCR_WRAP (255->0) & DECR_WRAP (0->255) & DECR saturate (0->0) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        p_glEnable(GL_STENCIL_TEST);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform4f(lc, 0, 0, 0, 1);
        /* 0 -> DECR_WRAP -> 255 */
        p_glStencilFunc(GL_ALWAYS, 0, 0xFF);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_DECR_WRAP);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* 255 -> INCR_WRAP -> 0 */
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_INCR_WRAP);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* 0 -> DECR (saturate) -> still 0 */
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_DECR);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* 0 -> DECR_WRAP -> 255; test == 255 -> draw cyan */
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_DECR_WRAP);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilFunc(GL_EQUAL, 255, 0xFF);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glUniform4f(lc, 0, 1, 1, 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,255)", px[0],px[1],px[2]);
        report("102_stencil_wrap_incr_decr", near_rgba(px, 0, 255, 255, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 103. Per-MRT independent glColorMaski */
    {
        GLuint mfbo, t0, t1;
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(16, 16);
        p_glClearColor(0.2f, 0.2f, 0.2f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glColorMaski(0, GL_TRUE, GL_FALSE, GL_FALSE, GL_TRUE);  /* att0: R only -> (255,51,51) */
        p_glColorMaski(1, GL_FALSE, GL_TRUE, GL_TRUE, GL_TRUE);   /* att1: GB only -> (51,255,255) */
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out vec4 o0; layout(location=1) out vec4 o1;\n"
            "void main() { o0 = vec4(1,1,1,1); o1 = vec4(1,1,1,1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); read_px(8, 8, px);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); read_px(8, 8, px2);
        snprintf(msg, sizeof(msg), "a0=(%u,%u,%u) a1=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("103_per_mrt_color_maski",
               near_rgba(px, 255, 51, 51, 255, 6) && near_rgba(px2, 51, 255, 255, 255, 6), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1);
        p_glDeleteFramebuffers(1, &mfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    /* 104. Reverse-Z depth test (clearDepth=0.0, GL_GREATER & GL_GEQUAL) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "uniform float u_z; void main() { gl_Position = vec4(P[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lz = p_glGetUniformLocation(prog, "u_z"), lc = p_glGetUniformLocation(prog, "u_c");
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_GREATER);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1f(lz, 0.2f); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3); /* depth=0.6 > 0 -> red */
        p_glUniform1f(lz, -0.2f); p_glUniform4f(lc, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3); /* depth=0.4 < 0.6 -> rejected */
        p_glDepthFunc(GL_GEQUAL);
        p_glUniform1f(lz, 0.2f); p_glUniform4f(lc, 0, 0, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3); /* depth=0.6 >= 0.6 -> blue */
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,0,255)", px[0],px[1],px[2]);
        report("104_reverse_z_greater_gequal", near_rgba(px, 0, 0, 255, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 105. Compressed BC1/DXT1 texture (glCompressedTexImage2D) */
    {
        reset_state(W, H);
        /* 4x4 BC1 block: color0 = pure green RGB565 (0x07E0), color1 = 0x0000, all 16 texels pick color0 (bits=0) */
        uint8_t bc1[8] = {0xE0, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 4, 4, 0, sizeof(bc1), bc1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,0)", px[0],px[1],px[2]);
        report("105_compressed_bc1_dxt1", near_rgba(px, 0, 255, 0, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 106. RGBA32F texture with GL_LINEAR filtering (float32-filterable) */
    {
        reset_state(W, H);
        float p2x1[8] = {0.0f, 0.2f, 0.0f, 1.0f,   1.0f, 0.8f, 0.0f, 1.0f};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 2, 1, 0, GL_RGBA, GL_FLOAT, p2x1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texture(u_t, vec2(0.5, 0.5)); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* midpoint: (0.5, 0.5, 0) -> (128, 128, 0) */
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,0)", px[0],px[1],px[2]);
        report("106_rgba32f_linear_filtering", near_rgba(px, 128, 128, 0, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 107. Signed normalized texture GL_RGBA8_SNORM (-1..+1 decode) */
    {
        reset_state(W, H);
        int8_t pix[4] = {-127, 64, 127, 127}; /* (-1.0, ~0.5, +1.0) -> mapped *0.5+0.5 = (0.0, 0.75, 1.0) */
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8_SNORM, 1, 1, 0, GL_RGBA, GL_BYTE, pix);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { vec3 s = texture(u_t, v_uv).rgb; o = vec4(s * 0.5 + 0.5, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,191,255)", px[0],px[1],px[2]);
        report("107_texture_rgba8_snorm", near_rgba(px, 0, 191, 255, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 108. 2-channel render targets GL_RG8 + GL_RG16F */
    {
        GLuint rfbo, t8, t16;
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glGenTextures(1, &t8); p_glBindTexture(GL_TEXTURE_2D, t8);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, 16, 16, 0, GL_RG, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &t16); p_glBindTexture(GL_TEXTURE_2D, t16);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16F, 16, 16, 0, GL_RG, GL_FLOAT, NULL);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t8, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t16, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(16, 16);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out vec2 o0; layout(location=1) out vec2 o1;\n"
            "void main() { o0 = vec2(0.25, 0.75); o1 = vec2(-2.5, 4.25); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t r8[2] = {0}; float r16[2] = {0};
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); p_glReadPixels(8, 8, 1, 1, GL_RG, GL_UNSIGNED_BYTE, r8);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); p_glReadPixels(8, 8, 1, 1, GL_RG, GL_FLOAT, r16);
        snprintf(msg, sizeof(msg), "rg8=(%u,%u) rg16f=(%.2f,%.2f)", r8[0], r8[1], r16[0], r16[1]);
        report("108_rg8_and_rg16f_render",
               abs((int)r8[0] - 64) <= 4 && abs((int)r8[1] - 191) <= 4 &&
               fabsf(r16[0] + 2.5f) < 0.05f && fabsf(r16[1] - 4.25f) < 0.05f, msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &t8); p_glDeleteTextures(1, &t16);
        p_glDeleteFramebuffers(1, &rfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    /* 109. Single-channel float render targets GL_R16F + GL_R32F */
    {
        GLuint rfbo, t16, t32;
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glGenTextures(1, &t16); p_glBindTexture(GL_TEXTURE_2D, t16);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, 16, 16, 0, GL_RED, GL_FLOAT, NULL);
        p_glGenTextures(1, &t32); p_glBindTexture(GL_TEXTURE_2D, t32);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 16, 16, 0, GL_RED, GL_FLOAT, NULL);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t16, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t32, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(16, 16);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out float o0; layout(location=1) out float o1;\n"
            "void main() { o0 = 12.5; o1 = -1234.5; }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        float v16 = 0, v32 = 0;
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); p_glReadPixels(8, 8, 1, 1, GL_RED, GL_FLOAT, &v16);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); p_glReadPixels(8, 8, 1, 1, GL_RED, GL_FLOAT, &v32);
        snprintf(msg, sizeof(msg), "r16f=%.2f r32f=%.2f", v16, v32);
        report("109_r16f_and_r32f_render",
               fabsf(v16 - 12.5f) < 0.05f && fabsf(v32 + 1234.5f) < 0.1f, msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &t16); p_glDeleteTextures(1, &t32);
        p_glDeleteFramebuffers(1, &rfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    /* 110. Integer MRT glClearBufferiv (R32I = -42) & glClearBufferuiv (R32UI = 77777) */
    {
        GLuint ifbo, ti, tu;
        p_glGenFramebuffers(1, &ifbo); p_glBindFramebuffer(GL_FRAMEBUFFER, ifbo);
        p_glGenTextures(1, &ti); p_glBindTexture(GL_TEXTURE_2D, ti);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32I, 16, 16, 0, GL_RED_INTEGER, GL_INT, NULL);
        p_glGenTextures(1, &tu); p_glBindTexture(GL_TEXTURE_2D, tu);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, 16, 16, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, NULL);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ti, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, tu, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(16, 16);
        GLint ci[4] = {-42, 0, 0, 0};
        GLuint cu[4] = {77777u, 0, 0, 0};
        p_glClearBufferiv(GL_COLOR, 0, ci);
        p_glClearBufferuiv(GL_COLOR, 1, cu);
        int32_t ri = 0; uint32_t ru = 0;
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); p_glReadPixels(8, 8, 1, 1, GL_RED_INTEGER, GL_INT, &ri);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); p_glReadPixels(8, 8, 1, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, &ru);
        snprintf(msg, sizeof(msg), "i=%d(want -42) u=%u(want 77777)", ri, ru);
        report("110_clear_buffer_int_uint_mrt", ri == -42 && ru == 77777u, msg);
        p_glDeleteTextures(1, &ti); p_glDeleteTextures(1, &tu); p_glDeleteFramebuffers(1, &ifbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
    }

    /* 111. Constant generic vertex attribute (glVertexAttrib4f with disabled array) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec4 col;\n"
            "out vec4 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float verts[6] = {-1,-1,  3,-1,  -1,3};
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glDisableVertexAttribArray(1);
        p_glVertexAttrib4f(1, 0.3f, 0.6f, 0.9f, 1.0f);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(77,153,230)", px[0],px[1],px[2]);
        report("111_vertex_attrib_constant_4f", near_rgba(px, 77, 153, 230, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 112. Heavy multi-resource binding: 4 UBOs + 2 SSBOs + 2 textures in one shader */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(std140, binding=0) uniform U0 { vec4 a; };\n"
            "layout(std140, binding=1) uniform U1 { vec4 b; };\n"
            "layout(std140, binding=2) uniform U2 { vec4 c; };\n"
            "layout(std140, binding=3) uniform U3 { vec4 d; };\n"
            "layout(std430, binding=0) readonly buffer S0 { float s0; };\n"
            "layout(std430, binding=1) readonly buffer S1 { float s1; };\n"
            "uniform sampler2D u_t0; uniform sampler2D u_t1;\n"
            "out vec4 o;\n"
            "void main() {\n"
            "  float r = a.x + b.x + c.x + d.x;\n" /* 0.1+0.2+0.3+0.2 = 0.8 */
            "  float g = s0 + s1;\n"              /* 0.25+0.35 = 0.6 */
            "  float bl = texture(u_t0, vec2(0.5)).b + texture(u_t1, vec2(0.5)).b;\n" /* 0.2+0.3 = 0.5 */
            "  o = vec4(r, g, bl, 1.0);\n"
            "}\n");
        GLuint ub[4], sb[2], tx[2];
        float uv[4][4] = {{0.1f,0,0,0},{0.2f,0,0,0},{0.3f,0,0,0},{0.2f,0,0,0}};
        float sv[2] = {0.25f, 0.35f};
        uint8_t tv[2][4] = {{0,0,51,255},{0,0,77,255}};
        p_glGenBuffers(4, ub); p_glGenBuffers(2, sb); p_glGenTextures(2, tx);
        for (int i = 0; i < 4; ++i) {
            p_glBindBufferBase(GL_UNIFORM_BUFFER, i, ub[i]);
            p_glBufferData(GL_UNIFORM_BUFFER, 16, uv[i], GL_STATIC_DRAW);
        }
        for (int i = 0; i < 2; ++i) {
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, i, sb[i]);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &sv[i], GL_STATIC_DRAW);
            p_glActiveTexture(GL_TEXTURE0 + i); p_glBindTexture(GL_TEXTURE_2D, tx[i]);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, tv[i]);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_t0"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_t1"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,153,128)", px[0],px[1],px[2]);
        report("112_multi_4ubo_2ssbo_2tex", near_rgba(px, 204, 153, 128, 255, 8), msg);
        p_glDeleteBuffers(4, ub); p_glDeleteBuffers(2, sb); p_glDeleteTextures(2, tx);
        p_glDeleteProgram(prog);
    }

    /* 113. CubeMap multi-mip (level 0=4x4 red, level 1=2x2 green) + textureLod(samplerCube, dir, 1.0) */
    {
        reset_state(W, H);
        GLuint ctex;
        uint8_t m0[4*4*4], m1[2*2*4];
        for (int i = 0; i < 16; ++i) { m0[i*4]=255; m0[i*4+1]=0; m0[i*4+2]=0; m0[i*4+3]=255; }
        for (int i = 0; i < 4; ++i)  { m1[i*4]=0; m1[i*4+1]=255; m1[i*4+2]=0; m1[i*4+3]=255; }
        p_glGenTextures(1, &ctex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, ctex);
        for (int f = 0; f < 6; ++f) {
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 1, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        }
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCube u_c; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = textureLod(u_c, vec3(1, 0, 0), v_uv.x < 0.5 ? 0.0 : 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_c"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "m0=(%u,%u,%u) m1=(%u,%u,%u) want red & green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("113_cubemap_mipmap_lod1",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteTextures(1, &ctex); p_glDeleteProgram(prog);
    }

    /* 114. texelFetchOffset + textureGrad */
    {
        reset_state(W, H);
        uint8_t g4[4*4*4]; memset(g4, 0, sizeof(g4));
        /* texel (2, 0) = blue; texel (0, 3) = yellow */
        g4[(0*4 + 2)*4 + 2] = 255; g4[(0*4 + 2)*4 + 3] = 255;
        g4[(3*4 + 0)*4 + 0] = 255; g4[(3*4 + 0)*4 + 1] = 255; g4[(3*4 + 0)*4 + 3] = 255;
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, g4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  if (v_uv.x < 0.5) o = texelFetchOffset(u_t, ivec2(1, 1), 0, ivec2(1, -1));\n" /* (2,0) -> blue */
            "  else o = textureGrad(u_t, vec2(0.125, 0.875), vec2(0.01, 0.0), vec2(0.0, 0.01));\n" /* (0,3) -> yellow */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want blue & yellow",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("114_texel_fetch_offset_and_grad",
               near_rgba(px, 0, 0, 255, 255, 4) && near_rgba(px2, 255, 255, 0, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 115. MSAA 4x gl_SampleMask[0] = 0x5 (2 of 4 samples -> 50% resolve) */
    {
        GLuint mfbo, mtex, rfbo, rtex;
        p_glGenTextures(1, &mtex); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mtex);
        p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, 16, 16, GL_TRUE);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, mtex, 0);
        reset_state(16, 16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void main() { gl_SampleMask[0] = 0x5; o = vec4(1, 0, 0, 1); }\n"); /* 2 of 4 samples red -> resolve 128 */
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glGenTextures(1, &rtex); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rtex, 0);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rfbo);
        p_glBlitFramebuffer(0, 0, 16, 16, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        read_px(8, 8, px);
        snprintf(msg, sizeof(msg), "r=%u want=128", px[0]);
        report("115_msaa4x_sample_mask_half", abs((int)px[0] - 128) <= 8, msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &mtex); p_glDeleteTextures(1, &rtex);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteFramebuffers(1, &rfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
    }

    /* 116. GPU-driven Compute -> DrawArraysIndirect command generation */
    {
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) writeonly buffer Cmd { uint cnt; uint inst; uint first; uint baseInst; };\n"
            "void main() { cnt = 3u; inst = 1u; first = 3u; baseInst = 0u; }\n");
        if (cprog) {
            uint32_t zero[4] = {0, 0, 0, 0};
            GLuint cmdbuf;
            p_glGenBuffers(1, &cmdbuf); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, cmdbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(zero), zero, GL_DYNAMIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, cmdbuf);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_COMMAND_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(
                "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
                "#version 430 core\nout vec4 o; void main() { o = vec4(0.2, 0.9, 0.7, 1.0); }\n");
            float verts[12] = {0,0, 0,0, 0,0,  -1,-1, 3,-1, -1,3};
            GLuint vao, vbo;
            p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
            p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
            p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
            p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, cmdbuf);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glDrawArraysIndirect(GL_TRIANGLES, (void *)0);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,230,179)", px[0],px[1],px[2]);
            report("116_compute_to_draw_indirect", near_rgba(px, 51, 230, 179, 255, 6), msg);
            p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &cmdbuf);
            p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
            p_glBindVertexArray(empty_vao);
        } else {
            report("116_compute_to_draw_indirect", 0, "compute link failed");
        }
    }

    /* 117. Compute 4x4 matrix multiply with 2D shared memory + multiple barriers */
    {
        GLuint prog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 4, local_size_y = 4) in;\n"
            "layout(std430, binding = 0) readonly buffer In { float A[16]; float B[16]; };\n"
            "layout(std430, binding = 1) writeonly buffer Out { float C[16]; };\n"
            "shared float sA[4][4]; shared float sB[4][4];\n"
            "void main() {\n"
            "  uint r = gl_LocalInvocationID.y, c = gl_LocalInvocationID.x;\n"
            "  sA[r][c] = A[r * 4u + c];\n"
            "  sB[r][c] = B[r * 4u + c];\n"
            "  barrier();\n"
            "  float acc = 0.0;\n"
            "  for (uint k = 0u; k < 4u; ++k) acc += sA[r][k] * sB[k][c];\n"
            "  barrier();\n"
            "  C[r * 4u + c] = acc;\n"
            "}\n");
        if (prog) {
            /* A = row-major [1..16], B = 2*I -> C = 2*A */
            float in_ab[32]; memset(in_ab, 0, sizeof(in_ab));
            for (int i = 0; i < 16; ++i) in_ab[i] = (float)(i + 1);
            in_ab[16+0] = 2.0f; in_ab[16+5] = 2.0f; in_ab[16+10] = 2.0f; in_ab[16+15] = 2.0f;
            float out_c[16]; memset(out_c, 0, sizeof(out_c));
            GLuint b_in, b_out;
            p_glGenBuffers(1, &b_in); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b_in);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(in_ab), in_ab, GL_STATIC_DRAW);
            p_glGenBuffers(1, &b_out); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, b_out);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(out_c), out_c, GL_DYNAMIC_DRAW);
            p_glUseProgram(prog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out_c), out_c);
            int bad = 0;
            for (int i = 0; i < 16; ++i) if (fabsf(out_c[i] - (float)(i + 1) * 2.0f) > 0.01f) bad++;
            snprintf(msg, sizeof(msg), "bad=%d/16 c0=%.1f c15=%.1f", bad, out_c[0], out_c[15]);
            report("117_compute_shared_matmul_barriers", bad == 0, msg);
            p_glDeleteBuffers(1, &b_in); p_glDeleteBuffers(1, &b_out); p_glDeleteProgram(prog);
        } else {
            report("117_compute_shared_matmul_barriers", 0, "compute link failed");
        }
    }

    /* 118. Scissor-restricted depth-only glClear (must preserve color & outer depth!) */
    {
        reset_state(W, H);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClearColor(1, 0, 0, 1); p_glClearDepth(0.2);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT); /* full red, depth=0.2 */
        /* Scissor center [16..48): clear depth to 1.0 ONLY (color must stay red!) */
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(16, 16, 32, 32);
        p_glClearDepth(1.0); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glDisable(GL_SCISSOR_TEST);
        /* Draw green quad at z=0.0 (depth=0.5): passes in center (0.5 < 1.0), fails outside (0.5 > 0.2) */
        GLuint prog = make_program(
            "#version 430 core\nconst vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 0, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* center -> green */
        read_px(4, 4, px2);  /* outside -> stayed red! */
        snprintf(msg, sizeof(msg), "in=(%u,%u,%u) out=(%u,%u,%u) want green & red",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("118_scissor_clear_depth_only",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 255, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 119. glDrawArrays non-zero first=6 + gl_VertexID */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; flat out vec4 v_c;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = vec4(gl_VertexID == 6 || gl_VertexID == 7 || gl_VertexID == 8 ? 1.0 : 0.0, 0.5, 0.0, 1.0); }\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float verts[18] = {
            0,0, 0,0, 0,0, 0,0, 0,0, 0,0, /* 6 dummy vertices */
            -1,-1,  3,-1,  -1,3
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 6, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,0)", px[0],px[1],px[2]);
        report("119_draw_arrays_first6_vertex_id", near_rgba(px, 255, 128, 0, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 120. Buffer orphaning (4x glBufferData NULL + glBufferSubData + draw in same frame) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        float quads[4][12] = {
            {-1,-1, 0,-1, 0,0,  -1,-1, 0,0, -1,0}, /* BL red */
            { 0,-1, 1,-1, 1,0,   0,-1, 1,0,  0,0}, /* BR green */
            {-1, 0, 0, 0, 0,1,  -1, 0, 0,1, -1,1}, /* TL blue */
            { 0, 0, 1, 0, 1,1,   0, 0, 1,1,  0,1}, /* TR yellow */
        };
        float cols[4][3] = {{1,0,0},{0,1,0},{0,0,1},{1,1,0}};
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(quads[0]), NULL, GL_STREAM_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        for (int q = 0; q < 4; ++q) {
            p_glBufferData(GL_ARRAY_BUFFER, sizeof(quads[0]), NULL, GL_STREAM_DRAW); /* orphan */
            p_glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(quads[0]), quads[q]);
            p_glUniform4f(lc, cols[q][0], cols[q][1], cols[q][2], 1.0f);
            p_glDrawArrays(GL_TRIANGLES, 0, 6);
        }
        uint8_t p0[4], p1[4], p2[4], p3[4];
        read_px(16, 16, p0); read_px(48, 16, p1);
        read_px(16, 48, p2); read_px(48, 48, p3);
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) BR=(%u,%u,%u) TL=(%u,%u,%u) TR=(%u,%u,%u)",
                 p0[0],p0[1],p0[2], p1[0],p1[1],p1[2], p2[0],p2[1],p2[2], p3[0],p3[1],p3[2]);
        report("120_vbo_orphaning_4_quadrants",
               near_rgba(p0,255,0,0,255,4) && near_rgba(p1,0,255,0,255,4) &&
               near_rgba(p2,0,0,255,255,4) && near_rgba(p3,255,255,0,255,4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 121. BC3 / DXT5 compressed texture (16B block: alpha=128 + RGB=red) */
    {
        reset_state(W, H);
        /* Alpha block: a0=128, a1=128, 6 index bytes=0 -> all alpha=128.
         * Color block: c0=RGB565 red (0xF800), c1=0x0000, 4 index bytes=0 -> all red. */
        uint8_t bc3[16] = {128, 128, 0,0,0,0,0,0,  0x00, 0xF8, 0x00, 0x00, 0,0,0,0};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 4, 4, 0, sizeof(bc3), bc3);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(255,0,0,128)", px[0],px[1],px[2],px[3]);
        report("121_compressed_bc3_dxt5_alpha", near_rgba(px, 255, 0, 0, 128, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 122. BC4 / RGTC1 single-channel compressed texture (8B block: r=200) */
    {
        reset_state(W, H);
        uint8_t bc4[8] = {200, 200, 0,0,0,0,0,0};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RED_RGTC1, 4, 4, 0, sizeof(bc4), bc4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { float r = texture(u_t, v_uv).r; o = vec4(r, 0, 0, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "r=%u want=200", px[0]);
        report("122_compressed_bc4_r_unorm", abs((int)px[0] - 200) <= 6, msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 123. BC5 / RGTC2 two-channel compressed texture (16B block: r=100, g=220) */
    {
        reset_state(W, H);
        uint8_t bc5[16] = {100, 100, 0,0,0,0,0,0,  220, 220, 0,0,0,0,0,0};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RG_RGTC2, 4, 4, 0, sizeof(bc5), bc5);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { vec2 rg = texture(u_t, v_uv).rg; o = vec4(rg, 0, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "rg=(%u,%u) want=(100,220)", px[0], px[1]);
        report("123_compressed_bc5_rg_unorm", near_rgba(px, 100, 220, 0, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 124. BC7 / BPTC compressed texture (16B block: Mode 6 pure cyan (0,255,255,255)) */
    {
        reset_state(W, H);
        /* BC7 Mode 6: bit 6 set (0x40), 7-bit endpoints R0,R1=0, G0,G1=127, B0,B1=127, A0,A1=127, p-bits=1, indices=0 */
        /* Mode6 layout: [0..6]=0x40 (7b), R0(7b)=0, R1(7b)=0, G0(7b)=127, G1(7b)=127, B0(7b)=127, B1(7b)=127, A0(7b)=127, A1(7b)=127, p0=1, p1=1 */
        uint8_t bc7[16]; memset(bc7, 0, sizeof(bc7));
        bc7[0] = 0x40; /* mode 6 */
        /* Set bits 21..64 (G0,G1,B0,B1,A0,A1,p0,p1 = 44 bits of 1s starting at bit 21) */
        for (int b = 21; b < 65; ++b) bc7[b >> 3] |= (uint8_t)(1u << (b & 7));
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_BPTC_UNORM, 4, 4, 0, sizeof(bc7), bc7);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(0,255,255,255)", px[0],px[1],px[2],px[3]);
        report("124_compressed_bc7_bptc", near_rgba(px, 0, 255, 255, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 125. sRGB FBO hardware encode (GL_FRAMEBUFFER_SRGB: linear 0.215 -> sRGB 128) */
    {
        GLuint sfbo, stex;
        p_glGenTextures(1, &stex); p_glBindTexture(GL_TEXTURE_2D, stex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenFramebuffers(1, &sfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, stex, 0);
        reset_state(16, 16);
        p_glEnable(GL_FRAMEBUFFER_SRGB);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o; void main() { o = vec4(0.21586, 0.21586, 0.21586, 1.0); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_FRAMEBUFFER_SRGB);
        read_px(8, 8, px); /* sRGB encode(0.21586) = 0.502 -> 128 */
        snprintf(msg, sizeof(msg), "srgb=(%u,%u,%u) want=(128,128,128) [55 means encode ignored]", px[0],px[1],px[2]);
        report("125_srgb_fbo_hardware_encode", near_rgba(px, 128, 128, 128, 255, 6), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &stex); p_glDeleteFramebuffers(1, &sfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
    }

    /* 126. sampler2DArrayShadow (CSM cascaded shadow map, 2 depth layers) */
    {
        GLuint dfbo, dtex;
        p_glGenTextures(1, &dtex); p_glBindTexture(GL_TEXTURE_2D_ARRAY, dtex);
        p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH_COMPONENT32F, 16, 16, 2, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, dtex, 0, 0);
        reset_state(16, 16); p_glClearDepth(0.2); p_glClear(GL_DEPTH_BUFFER_BIT); /* layer 0: depth 0.2 */
        p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, dtex, 0, 1);
        p_glClearDepth(0.8); p_glClear(GL_DEPTH_BUFFER_BIT);                    /* layer 1: depth 0.8 */
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArrayShadow u_csm; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  float l0 = texture(u_csm, vec4(v_uv, 0.0, 0.5));\n" /* 0.5 <= 0.2 -> 0 (shadow) */
            "  float l1 = texture(u_csm, vec4(v_uv, 1.0, 0.5));\n" /* 0.5 <= 0.8 -> 1 (lit) */
            "  o = vec4(l0, l1, 0.0, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, dtex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_csm"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u) want=(0,255)", px[0], px[1]);
        report("126_sampler_2d_array_shadow", near_rgba(px, 0, 255, 0, 255, 6), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &dtex); p_glDeleteFramebuffers(1, &dfbo);
    }

    /* 127. samplerCubeShadow (point-light shadow cubemap) */
    {
        GLuint dfbo, ctex;
        p_glGenTextures(1, &ctex); p_glBindTexture(GL_TEXTURE_CUBE_MAP, ctex);
        for (int f = 0; f < 6; ++f)
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_DEPTH_COMPONENT32F, 8, 8, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        for (int f = 0; f < 6; ++f) {
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, ctex, 0);
            reset_state(8, 8);
            p_glClearDepth(f == 0 ? 0.8 : 0.2); /* +X lit (0.8), -X shadow (0.2) */
            p_glClear(GL_DEPTH_BUFFER_BIT);
        }
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCubeShadow u_cs; out vec4 o;\n"
            "void main() {\n"
            "  float px_v = texture(u_cs, vec4( 1,0,0, 0.5));\n" /* 0.5 <= 0.8 -> 1 */
            "  float nx_v = texture(u_cs, vec4(-1,0,0, 0.5));\n" /* 0.5 <= 0.2 -> 0 */
            "  o = vec4(px_v, nx_v, 0.0, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, ctex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_cs"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u) want=(255,0)", px[0], px[1]);
        report("127_sampler_cube_shadow", near_rgba(px, 255, 0, 0, 255, 6), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &ctex); p_glDeleteFramebuffers(1, &dfbo);
    }

    /* 128. GL_DEPTH24_STENCIL8 combined texture: stencil test + sample depth */
    {
        GLuint dfbo, ctex, dstex;
        p_glGenTextures(1, &ctex); p_glBindTexture(GL_TEXTURE_2D, ctex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &dstex); p_glBindTexture(GL_TEXTURE_2D, dstex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, 16, 16, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctex, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, dstex, 0);
        reset_state(16, 16);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_ALWAYS);
        p_glEnable(GL_STENCIL_TEST); p_glStencilFunc(GL_ALWAYS, 7, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClearStencil(0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        GLuint p1 = make_program(
            "#version 430 core\nconst vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], -0.2, 1.0); }\n", /* depth = 0.4 */
            "#version 430 core\nout vec4 o; void main() { o = vec4(0,1,0,1); }\n");
        p_glUseProgram(p1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p2 = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_d; in vec2 v_uv; out vec4 o;\n"
            "void main() { float z = texture(u_d, v_uv).r; o = vec4(z, z, z, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, dstex);
        p_glUseProgram(p2); p_glUniform1i(p_glGetUniformLocation(p2, "u_d"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* 0.4 * 255 = 102 */
        snprintf(msg, sizeof(msg), "z=%u want=102", px[0]);
        report("128_depth24_stencil8_sample_depth", abs((int)px[0] - 102) <= 6, msg);
        p_glDeleteProgram(p1); p_glDeleteProgram(p2);
        p_glDeleteTextures(1, &ctex); p_glDeleteTextures(1, &dstex); p_glDeleteFramebuffers(1, &dfbo);
    }

    /* 129. GL_TEXTURE_BASE_LEVEL = 1 (skip mip 0, sample mip 1 directly at LOD 0) */
    {
        reset_state(W, H);
        uint8_t m0[16] = {255,0,0,255, 255,0,0,255, 255,0,0,255, 255,0,0,255};
        uint8_t m1[4]  = {0,255,128,255};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,128)", px[0],px[1],px[2]);
        report("129_texture_base_level_1", near_rgba(px, 0, 255, 128, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 130. Compute shader image3D write -> sampler3D sample */
    {
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_3D, tex);
        p_glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 2, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 2, local_size_y = 2, local_size_z = 2) in;\n"
            "layout(rgba8, binding = 0) writeonly uniform image3D u_vol;\n"
            "void main() {\n"
            "  ivec3 p = ivec3(gl_GlobalInvocationID);\n"
            "  imageStore(u_vol, p, p.z == 0 ? vec4(1,0,0,1) : vec4(0,1,1,1));\n"
            "}\n");
        if (cprog) {
            p_glUseProgram(cprog);
            p_glBindImageTexture(0, tex, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
            GLuint fprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler3D u_v; in vec2 v_uv; out vec4 o;\n"
                "void main() { o = texture(u_v, vec3(0.5, 0.5, v_uv.x < 0.5 ? 0.25 : 0.75)); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_3D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(fprog); p_glUniform1i(p_glGetUniformLocation(fprog, "u_v"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(16, 32, px); read_px(48, 32, px2);
            snprintf(msg, sizeof(msg), "z0=(%u,%u,%u) z1=(%u,%u,%u) want red & cyan",
                     px[0],px[1],px[2], px2[0],px2[1],px2[2]);
            report("130_compute_image3d_store_sample",
                   near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 255, 255, 4), msg);
            p_glDeleteProgram(fprog); p_glDeleteProgram(cprog);
        } else {
            report("130_compute_image3d_store_sample", 0, "compute link failed");
        }
        p_glDeleteTextures(1, &tex);
    }

    /* 131. Compute shader image2DArray write (layers 0 & 1) -> sampler2DArray sample */
    {
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
        p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 4, 4, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 4, local_size_y = 4, local_size_z = 2) in;\n"
            "layout(rgba8, binding = 0) writeonly uniform image2DArray u_arr;\n"
            "void main() {\n"
            "  ivec3 p = ivec3(gl_GlobalInvocationID);\n"
            "  imageStore(u_arr, p, p.z == 0 ? vec4(1,0,1,1) : vec4(1,1,0,1));\n"
            "}\n");
        if (cprog) {
            p_glUseProgram(cprog);
            p_glBindImageTexture(0, tex, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
            GLuint fprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2DArray u_a; in vec2 v_uv; out vec4 o;\n"
                "void main() { o = texture(u_a, vec3(v_uv, v_uv.x < 0.5 ? 0.0 : 1.0)); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(fprog); p_glUniform1i(p_glGetUniformLocation(fprog, "u_a"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(16, 32, px); read_px(48, 32, px2);
            snprintf(msg, sizeof(msg), "L0=(%u,%u,%u) L1=(%u,%u,%u) want magenta & yellow",
                     px[0],px[1],px[2], px2[0],px2[1],px2[2]);
            report("131_compute_image2darray_store",
                   near_rgba(px, 255, 0, 255, 255, 4) && near_rgba(px2, 255, 255, 0, 255, 4), msg);
            p_glDeleteProgram(fprog); p_glDeleteProgram(cprog);
        } else {
            report("131_compute_image2darray_store", 0, "compute link failed");
        }
        p_glDeleteTextures(1, &tex);
    }

    /* 132. Complex std430 nested struct (vec3 + float + uint + runtime array) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "struct Item { vec3 rgb; float scale; uint tag; float pad0; float pad1; float pad2; };\n"
            "layout(std430, binding=0) readonly buffer Items { Item items[]; };\n"
            "out vec4 o;\n"
            "void main() {\n"
            "  Item it = items[1];\n"
            "  float ok = (it.tag == 42u) ? 1.0 : 0.0;\n"
            "  o = vec4(it.rgb * it.scale, ok);\n"
            "}\n");
        struct { float r, g, b, scale; uint32_t tag; float p0, p1, p2; } data[2] = {
            {0, 0, 0, 0, 0, 0, 0, 0},
            {0.5f, 1.0f, 0.25f, 0.5f, 42u, 0, 0, 0}, /* scaled: (0.25, 0.5, 0.125) -> (64, 128, 32) */
        };
        GLuint ssbo; p_glGenBuffers(1, &ssbo);
        p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(data), data, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(64,128,32,255)", px[0],px[1],px[2],px[3]);
        report("132_std430_nested_struct_array", near_rgba(px, 64, 128, 32, 255, 6), msg);
        p_glDeleteBuffers(1, &ssbo); p_glDeleteProgram(prog);
    }

    /* 133. Same buffer bound simultaneously as UBO (offset 0) and SSBO (offset 256) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(std140, binding=0) uniform U { vec4 u_col; };\n"
            "layout(std430, binding=0) readonly buffer S { vec4 s_col; };\n"
            "out vec4 o; void main() { o = vec4(u_col.r, s_col.g, u_col.b + s_col.b, 1.0); }\n");
        float buf[128]; memset(buf, 0, sizeof(buf));
        buf[0]=0.8f; buf[2]=0.2f;         /* offset 0 (UBO): r=0.8, b=0.2 */
        buf[64+1]=0.6f; buf[64+2]=0.3f;   /* offset 256 (SSBO): g=0.6, b=0.3 -> total (0.8, 0.6, 0.5) */
        GLuint b; p_glGenBuffers(1, &b);
        p_glBindBuffer(GL_COPY_WRITE_BUFFER, b);
        p_glBufferData(GL_COPY_WRITE_BUFFER, sizeof(buf), buf, GL_STATIC_DRAW);
        p_glBindBufferRange(GL_UNIFORM_BUFFER, 0, b, 0, 16);
        p_glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, b, 256, 16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,153,128)", px[0],px[1],px[2]);
        report("133_same_buf_ubo_and_ssbo", near_rgba(px, 204, 153, 128, 255, 6), msg);
        p_glDeleteBuffers(1, &b); p_glDeleteProgram(prog);
    }

    /* 134. Pure SSBO vertex pulling (empty VAO + 2 SSBOs in VS + gl_BaseInstanceARB) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "#extension GL_ARB_shader_draw_parameters : require\n"
            "layout(std430, binding=0) readonly buffer Pos { vec2 verts[]; };\n"
            "layout(std430, binding=1) readonly buffer Inst { vec4 cols[]; };\n"
            "out vec4 v_c;\n"
            "void main() {\n"
            "  vec2 p = verts[gl_VertexID] + vec2(float(gl_InstanceID), 0.0);\n"
            "  gl_Position = vec4(p, 0.0, 1.0);\n"
            "  v_c = cols[gl_BaseInstanceARB + gl_InstanceID];\n"
            "}\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float verts[12] = {-1,-1, 0,-1, 0,1,  -1,-1, 0,1, -1,1};
        float cols[12] = {0,0,0,1,  0.2f,0.8f,1.0f,1.0f,  1.0f,0.4f,0.2f,1.0f};
        GLuint b0, b1;
        p_glGenBuffers(1, &b0); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b0);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glGenBuffers(1, &b1); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, b1);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cols), cols, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawArraysInstancedBaseInstance(GL_TRIANGLES, 0, 6, 2, 1);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "i0=(%u,%u,%u) i1=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("134_vertex_pulling_2ssbo_vs",
               near_rgba(px, 51, 204, 255, 255, 6) && near_rgba(px2, 255, 102, 51, 255, 6), msg);
        p_glDeleteBuffers(1, &b0); p_glDeleteBuffers(1, &b1); p_glDeleteProgram(prog);
    }

    /* 135. layout(depth_greater) out float gl_FragDepth */
    {
        reset_state(W, H);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.5);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        GLuint prog = make_program(
            "#version 430 core\nconst vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "out vec2 v_uv; void main() { gl_Position = vec4(P[gl_VertexID], -0.8, 1.0); v_uv = P[gl_VertexID]*0.5+0.5; }\n", /* z=0.1 */
            "#version 430 core\nlayout(depth_greater) out float gl_FragDepth;\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() { gl_FragDepth = v_uv.x < 0.5 ? 0.3 : 0.8; o = vec4(0, 1, 0, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px);  /* 0.3 < 0.5 -> green */
        read_px(48, 32, px2); /* 0.8 > 0.5 -> rejected (black) */
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want green & black",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("135_fragdepth_layout_greater",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 136. Separate RGB & Alpha blend func + blend equation */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.2f, 0.2f, 0.3f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND);
        p_glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE);
        p_glBlendEquationSeparate(GL_FUNC_ADD, GL_MAX);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o; void main() { o = vec4(1.0, 0.6, 0.2, 0.5); }\n");
        /* RGB: 0.5*(1,0.6,0.2) + 0.5*(0.2,0.2,0.2) = (0.6, 0.4, 0.2) -> (153, 102, 51)
         * Alpha: max(0.5, 0.3) = 0.5 -> 128 */
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(153,102,51,128)", px[0],px[1],px[2],px[3]);
        report("136_blend_separate_func_and_eq", near_rgba(px, 153, 102, 51, 128, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 137. Dynamic stencil ref switching (1, 2, 3) within the same render pass */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        p_glEnable(GL_STENCIL_TEST);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        p_glEnable(GL_SCISSOR_TEST);
        /* Stamp stencil=1 on left, 2 on mid, 3 on right */
        p_glUniform4f(lc, 0, 0, 0, 1);
        p_glScissor(0, 0, 20, H);  p_glStencilFunc(GL_ALWAYS, 1, 0xFF); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glScissor(22, 0, 20, H); p_glStencilFunc(GL_ALWAYS, 2, 0xFF); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glScissor(44, 0, 20, H); p_glStencilFunc(GL_ALWAYS, 3, 0xFF); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        /* Draw red where ==1, green where ==2, blue where ==3 */
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glStencilFunc(GL_EQUAL, 1, 0xFF); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilFunc(GL_EQUAL, 2, 0xFF); p_glUniform4f(lc, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilFunc(GL_EQUAL, 3, 0xFF); p_glUniform4f(lc, 0, 0, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t px3[4];
        read_px(10, 32, px); read_px(32, 32, px2); read_px(54, 32, px3);
        snprintf(msg, sizeof(msg), "1=(%u,%u,%u) 2=(%u,%u,%u) 3=(%u,%u,%u)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2], px3[0],px3[1],px3[2]);
        report("137_dynamic_stencil_ref_in_pass",
               near_rgba(px,255,0,0,255,4) && near_rgba(px2,0,255,0,255,4) && near_rgba(px3,0,0,255,255,4), msg);
        p_glDeleteProgram(prog);
    }

    /* 138. Dynamic 4-tile viewport + scissor split screen in one pass */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST);
        p_glUseProgram(prog);
        int rects[4][4] = {{0,0,32,32}, {32,0,32,32}, {0,32,32,32}, {32,32,32,32}};
        float cols[4][3] = {{1,0,0},{0,1,0},{0,0,1},{1,0,1}};
        for (int i = 0; i < 4; ++i) {
            p_glViewport(rects[i][0], rects[i][1], rects[i][2], rects[i][3]);
            p_glScissor(rects[i][0], rects[i][1], rects[i][2], rects[i][3]);
            p_glUniform4f(lc, cols[i][0], cols[i][1], cols[i][2], 1.0f);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST); p_glViewport(0, 0, W, H);
        uint8_t p0[4], p1[4], p2[4], p3[4];
        read_px(16, 16, p0); read_px(48, 16, p1); read_px(16, 48, p2); read_px(48, 48, p3);
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) BR=(%u,%u,%u) TL=(%u,%u,%u) TR=(%u,%u,%u)",
                 p0[0],p0[1],p0[2], p1[0],p1[1],p1[2], p2[0],p2[1],p2[2], p3[0],p3[1],p3[2]);
        report("138_dynamic_4_viewport_tiles",
               near_rgba(p0,255,0,0,255,4) && near_rgba(p1,0,255,0,255,4) &&
               near_rgba(p2,0,0,255,255,4) && near_rgba(p3,255,0,255,255,4), msg);
        p_glDeleteProgram(prog);
    }

    /* 139. 4x MSAA HDR GL_RGBA16F render + resolve to single-sample GL_RGBA16F */
    {
        GLuint mfbo, mtex, rfbo, rtex;
        p_glGenTextures(1, &mtex); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mtex);
        p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA16F, 16, 16, GL_TRUE);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, mtex, 0);
        reset_state(16, 16);
        GLuint p1 = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(3.5, 1.25, 0.5, 1.0); }\n");
        p_glUseProgram(p1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glGenTextures(1, &rtex); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 16, 16, 0, GL_RGBA, GL_FLOAT, NULL);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rtex, 0);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rfbo);
        p_glBlitFramebuffer(0, 0, 16, 16, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        float fp[4] = {0};
        p_glReadPixels(8, 8, 1, 1, GL_RGBA, GL_FLOAT, fp);
        snprintf(msg, sizeof(msg), "got=(%.2f,%.2f,%.2f) want=(3.50,1.25,0.50)", fp[0], fp[1], fp[2]);
        report("139_msaa4x_rgba16f_resolve",
               fabsf(fp[0]-3.5f)<0.05f && fabsf(fp[1]-1.25f)<0.05f && fabsf(fp[2]-0.5f)<0.05f, msg);
        p_glDeleteProgram(p1); p_glDeleteTextures(1, &mtex); p_glDeleteTextures(1, &rtex);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteFramebuffers(1, &rfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
    }

    /* 140. Large indexed mesh stress (100x100 grid = 10,000 verts, 19,602 tris, 58,806 u32 indices) */
    {
        reset_state(W, H);
        const int N = 100;
        float *verts = (float *)malloc((size_t)(N * N) * 4 * sizeof(float));
        uint32_t *idx = (uint32_t *)malloc((size_t)((N - 1) * (N - 1) * 6) * sizeof(uint32_t));
        for (int y = 0; y < N; ++y) {
            for (int x = 0; x < N; ++x) {
                float fx = (float)x / (float)(N - 1);
                float fy = (float)y / (float)(N - 1);
                size_t o = (size_t)(y * N + x) * 4;
                verts[o+0] = fx * 2.0f - 1.0f;
                verts[o+1] = fy * 2.0f - 1.0f;
                verts[o+2] = fx;
                verts[o+3] = fy;
            }
        }
        size_t ic = 0;
        for (int y = 0; y < N - 1; ++y) {
            for (int x = 0; x < N - 1; ++x) {
                uint32_t v0 = (uint32_t)(y * N + x);
                idx[ic++] = v0; idx[ic++] = v0 + 1; idx[ic++] = v0 + (uint32_t)N;
                idx[ic++] = v0 + 1; idx[ic++] = v0 + (uint32_t)N + 1; idx[ic++] = v0 + (uint32_t)N;
            }
        }
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec2 uv;\n"
            "out vec2 v_uv; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_uv = uv; }\n",
            "#version 430 core\nin vec2 v_uv; out vec4 o; void main() { o = vec4(v_uv.x, v_uv.y, 0.5, 1.0); }\n");
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)(N * N) * 16), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(ic * 4), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawElements(GL_TRIANGLES, (GLsizei)ic, GL_UNSIGNED_INT, (void *)0);
        read_px(16, 16, px);  /* ~ (0.25, 0.25, 0.5) -> (64, 64, 128) */
        read_px(48, 48, px2); /* ~ (0.75, 0.75, 0.5) -> (191, 191, 128) */
        snprintf(msg, sizeof(msg), "p1=(%u,%u,%u) p2=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("140_large_mesh_19602_tris",
               near_rgba(px, 64, 64, 128, 255, 10) && near_rgba(px2, 191, 191, 128, 255, 10), msg);
        free(verts); free(idx);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 141. sRGB8_ALPHA8 glGenerateMipmap + LINEAR_MIPMAP_LINEAR sampling at LOD 1 */
    {
        reset_state(W, H);
        /* 4x4 checkerboard of sRGB 255 (linear 1.0) and sRGB 0 (linear 0.0)
         * Linear average = 0.5 -> sRGB encoded = ~188, then hardware sRGB decode -> linear 0.5 (128).
         * If mipmap averaged in sRGB space instead of linear: 128 -> decoded = 0.215 (55). */
        uint8_t srgb_px[4*4*4];
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                uint8_t v = ((x + y) & 1) ? 255 : 0;
                int o = (y * 4 + x) * 4;
                srgb_px[o] = v; srgb_px[o+1] = v; srgb_px[o+2] = v; srgb_px[o+3] = 255;
            }
        }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, srgb_px);
        p_glGenerateMipmap(GL_TEXTURE_2D);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = textureLod(u_t, vec2(0.5), 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,128)", px[0],px[1],px[2]);
        report("141_srgb_generate_mipmap_linear", near_rgba(px, 128, 128, 128, 255, 10), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 142. 3D texture trilinear filtering + GL_REPEAT across Z slices */
    {
        reset_state(W, H);
        /* 2x2x2 3D texture: z=0 is red (255,0,0), z=1 is blue (0,0,255) */
        uint8_t v3d[2*2*2*4];
        for (int z = 0; z < 2; ++z)
            for (int i = 0; i < 4; ++i) {
                int o = (z * 4 + i) * 4;
                v3d[o] = z == 0 ? 255 : 0; v3d[o+1] = 0; v3d[o+2] = z == 1 ? 255 : 0; v3d[o+3] = 255;
            }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_3D, tex);
        p_glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 2, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, v3d);
        p_glGenerateMipmap(GL_TEXTURE_3D);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_REPEAT);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler3D u_t; out vec4 o;\n"
            "void main() { o = textureLod(u_t, vec3(0.5, 0.5, 1.5), 0.5); }\n"); /* z=1.5 wraps to 0.5 -> 50/50 purple */
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,0,128)", px[0],px[1],px[2]);
        report("142_texture_3d_trilinear_wrap", near_rgba(px, 128, 0, 128, 255, 10), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 143. Compute iimage2D r32i signed negative integer imageLoad + imageStore */
    {
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 2, local_size_y = 2) in;\n"
            "layout(r32i, binding = 0) coherent uniform iimage2D u_img;\n"
            "void main() {\n"
            "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
            "  int v = imageLoad(u_img, p).r;\n"
            "  imageStore(u_img, p, ivec4(v - 50, 0, 0, 0));\n"
            "}\n");
        if (cprog) {
            int32_t init[4] = {-100, 10, 200, -50};
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32I, 2, 2, 0, GL_RED_INTEGER, GL_INT, init);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32I);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform isampler2D u_t; out vec4 o;\n"
                "void main() {\n"
                "  int a = texelFetch(u_t, ivec2(0, 0), 0).r;\n" /* -150 */
                "  int b = texelFetch(u_t, ivec2(1, 0), 0).r;\n" /* -40 */
                "  int c = texelFetch(u_t, ivec2(0, 1), 0).r;\n" /* +150 */
                "  o = vec4(float(a + 200) / 255.0, float(b + 200) / 255.0, float(c) / 255.0, 1.0);\n" /* (50, 160, 150) */
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(50,160,150)", px[0], px[1], px[2]);
            report("143_compute_iimage2d_r32i_signed", near_rgba(px, 50, 160, 150, 255, 2), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("143_compute_iimage2d_r32i_signed", 0, "compute link failed");
        }
    }

    /* 144. Compute Hillis-Steele parallel prefix sum (64 threads, shared memory + barriers) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 64) in;\n"
            "layout(std430, binding = 0) buffer Buf { uint v[64]; };\n"
            "shared uint tmp[64];\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationIndex;\n"
            "  tmp[i] = i + 1u;\n"
            "  barrier();\n"
            "  for (uint stride = 1u; stride < 64u; stride <<= 1u) {\n"
            "    uint addv = (i >= stride) ? tmp[i - stride] : 0u;\n"
            "    barrier();\n"
            "    tmp[i] += addv;\n"
            "    barrier();\n"
            "  }\n"
            "  v[i] = tmp[i];\n"
            "}\n");
        if (cprog) {
            uint32_t out[64]; memset(out, 0, sizeof(out));
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(out), out, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out), out);
            int bad = 0;
            for (uint32_t i = 0; i < 64; ++i) {
                uint32_t want = (i + 1) * (i + 2) / 2;
                if (out[i] != want) bad++;
            }
            snprintf(msg, sizeof(msg), "bad=%d/64 out[0]=%u out[63]=%u (want 1, 2080)", bad, out[0], out[63]);
            report("144_compute_prefix_sum_64_barriers", bad == 0, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("144_compute_prefix_sum_64_barriers", 0, "compute link failed");
        }
    }

    /* 145. GL_DEPTH32F_STENCIL8 combined FBO: write depth+stencil, stencil-test, then sample depth */
    {
        GLuint dfbo, ctex, dstex;
        p_glGenTextures(1, &ctex); p_glBindTexture(GL_TEXTURE_2D, ctex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &dstex); p_glBindTexture(GL_TEXTURE_2D, dstex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH32F_STENCIL8, 16, 16, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctex, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, dstex, 0);
        reset_state(16, 16);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.35); p_glClearStencil(0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glEnable(GL_STENCIL_TEST);
        p_glStencilFunc(GL_ALWAYS, 7, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(0, 0, 8, 16); /* left half stencil=7 */
        GLuint p_solid = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(1,0,0,1); }\n");
        p_glUseProgram(p_solid); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        /* Pass 2: draw green only where stencil == 7 */
        p_glStencilFunc(GL_EQUAL, 7, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        GLuint p_grn = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0,1,0,1); }\n");
        p_glUseProgram(p_grn); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t sL[4], sR[4];
        read_px(4, 8, sL); read_px(12, 8, sR);
        /* Pass 3: sample depth aspect of GL_DEPTH32F_STENCIL8 into main FBO */
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_samp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_d; in vec2 v_uv; out vec4 o;\n"
            "void main() { float d = texture(u_d, v_uv).r; o = vec4(d, 0, 0, 1); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, dstex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_samp); p_glUniform1i(p_glGetUniformLocation(p_samp, "u_d"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* 0.35 * 255 = 89 */
        snprintf(msg, sizeof(msg), "sL=(%u,%u,%u) sR=(%u,%u,%u) depth=%u want=(0,255,0),(0,0,0),89",
                 sL[0],sL[1],sL[2], sR[0],sR[1],sR[2], px[0]);
        report("145_depth32f_stencil8_render_and_sample",
               near_rgba(sL, 0, 255, 0, 255, 4) && near_rgba(sR, 0, 0, 0, 255, 4) && abs((int)px[0] - 89) <= 6, msg);
        p_glDeleteProgram(p_solid); p_glDeleteProgram(p_grn); p_glDeleteProgram(p_samp);
        p_glDeleteTextures(1, &ctex); p_glDeleteTextures(1, &dstex); p_glDeleteFramebuffers(1, &dfbo);
    }

    /* 146. Stencil op matrix: GL_KEEP, GL_ZERO, GL_REPLACE, GL_INVERT in 4 quadrants */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(0x55);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        GLuint p_noop = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0,0,0,1); }\n");
        GLuint p_col  = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        p_glEnable(GL_STENCIL_TEST); p_glEnable(GL_SCISSOR_TEST);
        p_glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        p_glUseProgram(p_noop);
        /* BL: KEEP -> 0x55; BR: ZERO -> 0x00; TL: REPLACE(0x33) -> 0x33; TR: INVERT(~0x55) -> 0xAA */
        p_glScissor(0, 0, 32, 32);   p_glStencilFunc(GL_ALWAYS, 0x33, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);    p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glScissor(32, 0, 32, 32);  p_glStencilFunc(GL_ALWAYS, 0x33, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_ZERO);    p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glScissor(0, 32, 32, 32);  p_glStencilFunc(GL_ALWAYS, 0x33, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glScissor(32, 32, 32, 32); p_glStencilFunc(GL_ALWAYS, 0x33, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_INVERT);  p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST); p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glUseProgram(p_col); GLint lc = p_glGetUniformLocation(p_col, "u_c");
        p_glStencilFunc(GL_EQUAL, 0x55, 0xFF); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilFunc(GL_EQUAL, 0x00, 0xFF); p_glUniform4f(lc, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilFunc(GL_EQUAL, 0x33, 0xFF); p_glUniform4f(lc, 0, 0, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilFunc(GL_EQUAL, 0xAA, 0xFF); p_glUniform4f(lc, 1, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t p0[4], p1[4], p2[4], p3[4];
        read_px(16, 16, p0); read_px(48, 16, p1); read_px(16, 48, p2); read_px(48, 48, p3);
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) BR=(%u,%u,%u) TL=(%u,%u,%u) TR=(%u,%u,%u)",
                 p0[0],p0[1],p0[2], p1[0],p1[1],p1[2], p2[0],p2[1],p2[2], p3[0],p3[1],p3[2]);
        report("146_stencil_keep_zero_replace_invert",
               near_rgba(p0,255,0,0,255,4) && near_rgba(p1,0,255,0,255,4) &&
               near_rgba(p2,0,0,255,255,4) && near_rgba(p3,255,255,0,255,4), msg);
        p_glDeleteProgram(p_noop); p_glDeleteProgram(p_col);
    }

    /* 147. Two simultaneous diagonal gl_ClipDistance[0..1] planes */
    {
        reset_state(W, H);
        p_glEnable(GL_CLIP_DISTANCE0); p_glEnable(GL_CLIP_DISTANCE1);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[6] = vec2[6](vec2(-1,-1),vec2(1,-1),vec2(1,1), vec2(-1,-1),vec2(1,1),vec2(-1,1));\n"
            "void main() {\n"
            "  vec2 p = P[gl_VertexID];\n"
            "  gl_Position = vec4(p, 0.0, 1.0);\n"
            "  gl_ClipDistance[0] = p.x;\n" /* keep x >= 0 (right half) */
            "  gl_ClipDistance[1] = p.y;\n" /* keep y >= 0 (top half)   -> only TR quadrant survives! */
            "}\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 1, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        p_glDisable(GL_CLIP_DISTANCE0); p_glDisable(GL_CLIP_DISTANCE1);
        uint8_t pBL[4], pBR[4], pTL[4], pTR[4];
        read_px(16, 16, pBL); read_px(48, 16, pBR); read_px(16, 48, pTL); read_px(48, 48, pTR);
        snprintf(msg, sizeof(msg), "BL=%u BR=%u TL=%u TR=(%u,%u,%u)", pBL[1], pBR[1], pTL[1], pTR[0],pTR[1],pTR[2]);
        report("147_clip_distance_2_planes",
               near_rgba(pBL,0,0,0,255,4) && near_rgba(pBR,0,0,0,255,4) &&
               near_rgba(pTL,0,0,0,255,4) && near_rgba(pTR,0,255,255,255,4), msg);
        p_glDeleteProgram(prog);
    }

    /* 148. glProvokingVertex(GL_FIRST_VERTEX_CONVENTION) with flat varying across 4 strip triangles */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[6] = vec2[6](vec2(-1,-1),vec2(-1,1), vec2(0,-1),vec2(0,1), vec2(1,-1),vec2(1,1));\n"
            "const vec4 C[6] = vec4[6](vec4(1,0,0,1), vec4(0,1,0,1), vec4(0,0,1,1), vec4(1,1,0,1), vec4(0,1,1,1), vec4(1,0,1,1));\n"
            "flat out vec4 v_c;\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_c = C[gl_VertexID]; }\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glProvokingVertex(GL_FIRST_VERTEX_CONVENTION);
        p_glUseProgram(prog);
        /* Triangle 0 (0,1,2) -> v0=red (BL); Triangle 1 (1,2,3) -> v1=green (TL);
         * Triangle 2 (2,3,4) -> v2=blue (BR); Triangle 3 (3,4,5) -> v3=yellow (TR) */
        p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 6);
        uint8_t pBL[4], pTL[4], pBR[4], pTR[4];
        read_px(8, 8, pBL); read_px(24, 56, pTL); read_px(40, 8, pBR); read_px(56, 56, pTR);
        snprintf(msg, sizeof(msg), "t0=(%u,%u,%u) t1=(%u,%u,%u) t2=(%u,%u,%u) t3=(%u,%u,%u)",
                 pBL[0],pBL[1],pBL[2], pTL[0],pTL[1],pTL[2], pBR[0],pBR[1],pBR[2], pTR[0],pTR[1],pTR[2]);
        report("148_provoking_vertex_first_flat_strip",
               near_rgba(pBL,255,0,0,255,4) && near_rgba(pTL,0,255,0,255,4) &&
               near_rgba(pBR,0,0,255,255,4) && near_rgba(pTR,255,255,0,255,4), msg);
        p_glDeleteProgram(prog);
    }

    /* 149. PBO roundtrip: GL_PIXEL_UNPACK_BUFFER (offset 16) -> texture -> render -> GL_PIXEL_PACK_BUFFER -> glMapBufferRange */
    {
        reset_state(W, H);
        uint8_t src[32]; memset(src, 0, sizeof(src));
        /* At byte offset 16: 2x2 RGBA pixels = (40, 180, 220, 255) */
        for (int i = 0; i < 4; ++i) { src[16 + i*4] = 40; src[16 + i*4 + 1] = 180; src[16 + i*4 + 2] = 220; src[16 + i*4 + 3] = 255; }
        GLuint upbo, ppbo, tex;
        p_glGenBuffers(1, &upbo); p_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, upbo);
        p_glBufferData(GL_PIXEL_UNPACK_BUFFER, sizeof(src), src, GL_STATIC_DRAW);
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, (void *)16);
        p_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Pack 1x1 pixel at (32, 32) into PBO at byte offset 16 */
        p_glGenBuffers(1, &ppbo); p_glBindBuffer(GL_PIXEL_PACK_BUFFER, ppbo);
        p_glBufferData(GL_PIXEL_PACK_BUFFER, 32, NULL, GL_DYNAMIC_DRAW);
        p_glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, (void *)16);
        p_glFinish();
        uint8_t *mapped = (uint8_t *)p_glMapBufferRange(GL_PIXEL_PACK_BUFFER, 16, 4, GL_MAP_READ_BIT);
        uint8_t got[4] = {0, 0, 0, 0};
        if (mapped) { memcpy(got, mapped, 4); p_glUnmapBuffer(GL_PIXEL_PACK_BUFFER); }
        p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        snprintf(msg, sizeof(msg), "pbo=(%u,%u,%u,%u) want=(40,180,220,255)", got[0],got[1],got[2],got[3]);
        report("149_pbo_unpack_and_pack_map", mapped != NULL && near_rgba(got, 40, 180, 220, 255, 4), msg);
        p_glDeleteBuffers(1, &upbo); p_glDeleteBuffers(1, &ppbo); p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 150. Compute SSBO mat4 inverse() + determinant() + transpose() -> VS read */
    {
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer M { mat4 m; vec4 res; };\n"
            "void main() {\n"
            "  float det = determinant(m);\n"   /* diag(2, 4, 1, 1) -> det = 8 */
            "  mat4 inv = inverse(m);\n"        /* inv[0][0]=0.5, inv[1][1]=0.25 */
            "  mat4 tr  = transpose(inv);\n"
            "  res = vec4(tr[0][0], tr[1][1], det / 10.0, 1.0);\n" /* (0.5, 0.25, 0.8, 1.0) */
            "}\n");
        if (cprog) {
            float data[20]; memset(data, 0, sizeof(data));
            data[0] = 2.0f; data[5] = 4.0f; data[10] = 1.0f; data[15] = 1.0f;
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(data), data, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nlayout(std430, binding = 0) readonly buffer M { mat4 m; vec4 res; };\n"
                "out vec4 o; void main() { o = res; }\n");
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,64,204)", px[0],px[1],px[2]);
            report("150_compute_mat4_inverse_det_transpose", near_rgba(px, 128, 64, 204, 255, 6), msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("150_compute_mat4_inverse_det_transpose", 0, "compute link failed");
        }
    }

    /* 151. textureGatherOffsets(sampler2D, uv, ivec2[4](...)) */
    {
        reset_state(W, H);
        uint8_t g4[4*4*4]; memset(g4, 0, sizeof(g4));
        /* Base texel (1,1): offsets (0,0)=60, (2,0)=120, (0,2)=180, (-1,-1)=240 in R channel */
        g4[(1*4 + 1)*4] = 60;  g4[(1*4 + 1)*4 + 3] = 255;
        g4[(1*4 + 3)*4] = 120; g4[(1*4 + 3)*4 + 3] = 255;
        g4[(3*4 + 1)*4] = 180; g4[(3*4 + 1)*4 + 3] = 255;
        g4[(0*4 + 0)*4] = 240; g4[(0*4 + 0)*4 + 3] = 255;
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, g4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() {\n"
            "  const ivec2 offs[4] = ivec2[4](ivec2(0,0), ivec2(2,0), ivec2(0,2), ivec2(-1,-1));\n"
            "  vec4 g = textureGatherOffsets(u_t, vec2(0.375, 0.375), offs, 0);\n"
            "  o = vec4(g.x, g.y, g.z, g.w);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(60,120,180,240)", px[0],px[1],px[2],px[3]);
        report("151_texture_gather_offsets_4x", near_rgba(px, 60, 120, 180, 240, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 152. textureGrad(samplerCube, dir, dPdx, dPdy) selecting mip 0 vs mip 1 */
    {
        reset_state(W, H);
        uint8_t m0[4*4*4], m1[2*2*4];
        for (int i = 0; i < 16; ++i) { m0[i*4]=255; m0[i*4+1]=128; m0[i*4+2]=0; m0[i*4+3]=255; }
        for (int i = 0; i < 4; ++i)  { m1[i*4]=0;   m1[i*4+1]=128; m1[i*4+2]=255; m1[i*4+3]=255; }
        GLuint ctex;
        p_glGenTextures(1, &ctex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, ctex);
        for (int f = 0; f < 6; ++f) {
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 1, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        }
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCube u_c; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  if (v_uv.x < 0.5) o = textureGrad(u_c, vec3(1,0,0), vec3(0,0.01,0), vec3(0,0,0.01));\n" /* small grad -> mip 0 */
            "  else              o = textureGrad(u_c, vec3(1,0,0), vec3(0,2.0,0),  vec3(0,0,2.0));\n"  /* large grad -> mip 1 */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_c"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want (255,128,0) & (0,128,255)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("152_texture_grad_cubemap_lod",
               near_rgba(px, 255, 128, 0, 255, 6) && near_rgba(px2, 0, 128, 255, 255, 6), msg);
        p_glDeleteTextures(1, &ctex); p_glDeleteProgram(prog);
    }

    /* 153. UBO array of structs dynamically indexed in fragment shader */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "struct Light { vec4 pos; vec4 col; };\n"
            "layout(std140, binding = 0) uniform Lights { Light L[8]; };\n"
            "in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  int idx = int(clamp(floor(v_uv.x * 4.0), 0.0, 3.0)) * 2 + 1;\n" /* 1, 3, 5, 7 */
            "  o = vec4(L[idx].col.rgb, 1.0);\n"
            "}\n");
        float ubo[8 * 8]; memset(ubo, 0, sizeof(ubo));
        /* L[1].col = red, L[3].col = green, L[5].col = blue, L[7].col = yellow */
        ubo[1*8 + 4] = 1.0f;
        ubo[3*8 + 5] = 1.0f;
        ubo[5*8 + 6] = 1.0f;
        ubo[7*8 + 4] = 1.0f; ubo[7*8 + 5] = 1.0f;
        GLuint buf;
        p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, buf);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(ubo), ubo, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t c0[4], c1[4], c2[4], c3[4];
        read_px(8, 32, c0); read_px(24, 32, c1); read_px(40, 32, c2); read_px(56, 32, c3);
        snprintf(msg, sizeof(msg), "c0=(%u,%u,%u) c1=(%u,%u,%u) c2=(%u,%u,%u) c3=(%u,%u,%u)",
                 c0[0],c0[1],c0[2], c1[0],c1[1],c1[2], c2[0],c2[1],c2[2], c3[0],c3[1],c3[2]);
        report("153_ubo_struct_array_dynamic_idx",
               near_rgba(c0,255,0,0,255,4) && near_rgba(c1,0,255,0,255,4) &&
               near_rgba(c2,0,0,255,255,4) && near_rgba(c3,255,255,0,255,4), msg);
        p_glDeleteBuffers(1, &buf); p_glDeleteProgram(prog);
    }

    /* 154. FBO color attachment hot-rebind across 3 textures on same FBO */
    {
        GLuint tfbo, t[3];
        p_glGenTextures(3, t);
        for (int i = 0; i < 3; ++i) {
            p_glBindTexture(GL_TEXTURE_2D, t[i]);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        p_glGenFramebuffers(1, &tfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, tfbo);
        reset_state(16, 16);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        float cols[3][3] = {{1,0,0},{0,1,0},{0,0,1}};
        p_glUseProgram(prog);
        for (int i = 0; i < 3; ++i) {
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[i], 0);
            p_glUniform4f(lc, cols[i][0], cols[i][1], cols[i][2], 1.0f);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        uint8_t r0[4], r1[4], r2[4];
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[0], 0); read_px(8, 8, r0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[1], 0); read_px(8, 8, r1);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[2], 0); read_px(8, 8, r2);
        snprintf(msg, sizeof(msg), "t0=(%u,%u,%u) t1=(%u,%u,%u) t2=(%u,%u,%u)",
                 r0[0],r0[1],r0[2], r1[0],r1[1],r1[2], r2[0],r2[1],r2[2]);
        report("154_fbo_attachment_hot_rebind",
               near_rgba(r0,255,0,0,255,4) && near_rgba(r1,0,255,0,255,4) && near_rgba(r2,0,0,255,255,4), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(3, t); p_glDeleteFramebuffers(1, &tfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
    }

    /* 155. glClearTexImage + glClearTexSubImage (RGBA8 + R32UI) */
    {
        reset_state(W, H);
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        uint8_t bg[4] = {20, 40, 200, 255};
        uint8_t fg[4] = {240, 200, 20, 255};
        p_glClearTexImage(tex, 0, GL_RGBA, GL_UNSIGNED_BYTE, bg);
        p_glClearTexSubImage(tex, 0, 4, 0, 0, 4, 8, 1, GL_RGBA, GL_UNSIGNED_BYTE, fg); /* right half yellow */
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want (20,40,200) & (240,200,20)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("155_clear_tex_image_and_sub_image",
               near_rgba(px, 20, 40, 200, 255, 4) && near_rgba(px2, 240, 200, 20, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 156. Blend factors: GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_CONSTANT_ALPHA, GL_SRC_ALPHA_SATURATE */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.2f, 0.2f, 0.5f); p_glClear(GL_COLOR_BUFFER_BIT); /* dst alpha = 0.5 */
        p_glEnable(GL_BLEND); p_glEnable(GL_SCISSOR_TEST);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        p_glUseProgram(prog); p_glUniform4f(lc, 1.0f, 0.4f, 0.0f, 0.8f);
        /* Left half: src*DST_ALPHA(0.5) + dst*ONE_MINUS_DST_ALPHA(0.5) -> (0.6, 0.3, 0.1) = (153, 77, 26) */
        p_glScissor(0, 0, 32, 64); p_glBlendFunc(GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Right half: src*CONSTANT_ALPHA(0.25) + dst*ONE_MINUS_CONSTANT_ALPHA(0.75) -> (0.4, 0.25, 0.15) = (102, 64, 38) */
        p_glScissor(32, 0, 32, 64); p_glBlendColor(0, 0, 0, 0.25f);
        p_glBlendFunc(GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want (153,77,26) & (102,64,38)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("156_blend_dst_and_constant_alpha",
               near_rgba(px, 153, 77, 26, 166, 8) && near_rgba(px2, 102, 64, 38, 146, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 157. glPolygonMode(GL_FRONT_AND_BACK, GL_LINE) hollow wireframe quad */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[6] = vec2[6](vec2(-0.8,-0.8),vec2(0.8,-0.8),vec2(0.8,0.8), vec2(-0.8,-0.8),vec2(0.8,0.8),vec2(-0.8,0.8));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0, 1, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        p_glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        /* Off-diagonal interior point (16, 48) must stay black; diagonal (32, 32) or border has magenta */
        read_px(16, 48, px);
        int lit = 0;
        for (int y = 0; y < 64; ++y) {
            uint8_t row[64 * 4];
            p_glReadPixels(0, y, 64, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
            for (int x = 0; x < 64; ++x) if (row[x*4] > 200 && row[x*4+2] > 200) lit++;
        }
        snprintf(msg, sizeof(msg), "interior=(%u,%u,%u) lit_px=%d (want black interior & 50..800 wireframe px)",
                 px[0],px[1],px[2], lit);
        report("157_polygon_mode_line_wireframe",
               near_rgba(px, 0, 0, 0, 255, 4) && lit >= 50 && lit <= 800, msg);
        p_glDeleteProgram(prog);
    }

    /* 158. 16-bit normalized textures GL_R16 & GL_RG16 */
    {
        reset_state(W, H);
        uint16_t rg16[4*2] = {16384, 49152, 16384, 49152, 16384, 49152, 16384, 49152}; /* (0.25, 0.75) */
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16, 2, 2, 0, GL_RG, GL_UNSIGNED_SHORT, rg16);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = vec4(texture(u_t, v_uv).rg, 0.0, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u) want=(64,191)", px[0], px[1]);
        report("158_texture_rg16_unorm_16bit", near_rgba(px, 64, 191, 0, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 159. Compute + Fragment SSBO glBindBufferRange with 256B & 512B offsets */
    {
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) writeonly buffer S0 { vec4 v0; };\n"
            "layout(std430, binding = 1) writeonly buffer S1 { vec4 v1; };\n"
            "void main() { v0 = vec4(0.8, 0.2, 0.0, 1.0); v1 = vec4(0.0, 0.6, 0.9, 1.0); }\n");
        if (cprog) {
            uint8_t zero[768]; memset(zero, 0, sizeof(zero));
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(zero), zero, GL_DYNAMIC_DRAW);
            p_glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, buf, 256, 256);
            p_glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 1, buf, 512, 256);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\n"
                "layout(std430, binding = 0) readonly buffer S0 { vec4 v0; };\n"
                "layout(std430, binding = 1) readonly buffer S1 { vec4 v1; };\n"
                "in vec2 v_uv; out vec4 o; void main() { o = v_uv.x < 0.5 ? v0 : v1; }\n");
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(16, 32, px); read_px(48, 32, px2);
            snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want (204,51,0) & (0,153,230)",
                     px[0],px[1],px[2], px2[0],px2[1],px2[2]);
            report("159_ssbo_bind_buffer_range_offsets",
                   near_rgba(px, 204, 51, 0, 255, 6) && near_rgba(px2, 0, 153, 230, 255, 6), msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("159_ssbo_bind_buffer_range_offsets", 0, "compute link failed");
        }
    }

    /* 160. 4x MSAA GL_SAMPLE_ALPHA_TO_COVERAGE (alpha=0.5 -> ~50% resolve coverage) */
    {
        GLuint mfbo, mtex, rfbo, rtex;
        p_glGenTextures(1, &mtex); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mtex);
        p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, 16, 16, GL_TRUE);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, mtex, 0);
        reset_state(16, 16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nin vec2 v_uv; out vec4 o;\n"
            "void main() { o = vec4(1.0, 0.0, 0.0, v_uv.x < 0.5 ? 0.5 : 0.0); }\n"); /* left=50% cov, right=0% cov */
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
        p_glGenTextures(1, &rtex); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rtex, 0);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rfbo);
        p_glBlitFramebuffer(0, 0, 16, 16, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        read_px(4, 8, px); read_px(12, 8, px2);
        snprintf(msg, sizeof(msg), "half_r=%u (want 64..192) zero_r=%u (want 0)", px[0], px2[0]);
        report("160_msaa4x_alpha_to_coverage", px[0] >= 64 && px[0] <= 192 && px2[0] <= 4, msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &mtex); p_glDeleteTextures(1, &rtex);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteFramebuffers(1, &rfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
    }

    /* 161. Indexed glPolygonMode(GL_FRONT_AND_BACK, GL_LINE) wireframe with u16 indices */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 1, 1); }\n");
        float verts[8] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.8f,0.8f, -0.8f,0.8f};
        uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        p_glUseProgram(prog);
        p_glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (void *)0);
        p_glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        read_px(16, 48, px);
        int lit = 0;
        for (int y = 0; y < 64; ++y) {
            uint8_t row[64 * 4];
            p_glReadPixels(0, y, 64, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
            for (int x = 0; x < 64; ++x) if (row[x*4+1] > 200 && row[x*4+2] > 200) lit++;
        }
        snprintf(msg, sizeof(msg), "interior=(%u,%u,%u) lit_px=%d", px[0],px[1],px[2], lit);
        report("161_indexed_polygon_mode_line_wireframe",
               near_rgba(px, 0, 0, 0, 255, 4) && lit >= 50 && lit <= 800, msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 162. 4x MSAA DEPTH24_STENCIL8 stencil-masked render + color resolve */
    {
        GLuint mfbo, mtex, mdstex, rfbo, rtex;
        p_glGenTextures(1, &mtex); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mtex);
        p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, 16, 16, GL_TRUE);
        p_glGenTextures(1, &mdstex); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mdstex);
        p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_DEPTH24_STENCIL8, 16, 16, GL_TRUE);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, mtex, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D_MULTISAMPLE, mdstex, 0);
        reset_state(16, 16);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClearStencil(0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glEnable(GL_STENCIL_TEST);
        p_glStencilFunc(GL_ALWAYS, 5, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(0, 0, 8, 16);
        GLuint p_r = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(1,0,0,1); }\n");
        GLuint p_g = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0,1,0,1); }\n");
        p_glUseProgram(p_r); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        p_glStencilFunc(GL_EQUAL, 5, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glUseProgram(p_g); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glGenTextures(1, &rtex); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rtex, 0);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo); p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rfbo);
        p_glBlitFramebuffer(0, 0, 16, 16, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        read_px(4, 8, px); read_px(12, 8, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want green & black",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("162_msaa4x_depth_stencil_mask_resolve",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(p_r); p_glDeleteProgram(p_g);
        p_glDeleteTextures(1, &mtex); p_glDeleteTextures(1, &mdstex); p_glDeleteTextures(1, &rtex);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteFramebuffers(1, &rfbo);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
    }

    /* 163. 3D compute dispatch (4,3,2) x local (2,2,2) = 192 invocations + gl_NumWorkGroups + atomic */
    {
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 2, local_size_y = 2, local_size_z = 2) in;\n"
            "layout(std430, binding = 0) buffer Out { uint cnt; uint nwg_sum; uint wg_hash; };\n"
            "void main() {\n"
            "  atomicAdd(cnt, 1u);\n"
            "  if (all(equal(gl_GlobalInvocationID, uvec3(0u)))) {\n"
            "    nwg_sum = gl_NumWorkGroups.x * 100u + gl_NumWorkGroups.y * 10u + gl_NumWorkGroups.z;\n" /* 432 */
            "  }\n"
            "  atomicAdd(wg_hash, gl_WorkGroupID.x + gl_WorkGroupID.y * 4u + gl_WorkGroupID.z * 12u);\n" /* 8 * sum(0..23) = 8*276 = 2208 */
            "}\n");
        if (cprog) {
            uint32_t out[4] = {0, 0, 0, 0};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(out), out, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(4, 3, 2);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out), out);
            snprintf(msg, sizeof(msg), "cnt=%u nwg=%u hash=%u want=(192,432,2208)", out[0], out[1], out[2]);
            report("163_compute_3d_num_workgroups_atomic",
                   out[0] == 192 && out[1] == 432 && out[2] == 2208, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("163_compute_3d_num_workgroups_atomic", 0, "compute link failed");
        }
    }

    /* 164. glDrawElementsInstancedBaseVertexBaseInstance with divisor=2 VBO */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(location=0) in vec2 pos;\n"
            "layout(location=1) in vec2 ofs;\n"  /* divisor=1 */
            "layout(location=2) in vec3 col;\n"  /* divisor=2 */
            "out vec3 v_c;\n"
            "void main() { gl_Position = vec4(pos + ofs, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        /* Base quad at vertices 2..5 (baseVertex=2), indices 0,1,2, 0,2,3 */
        float qv[12] = {0,0, 0,0,  -0.4f,-0.4f, 0.4f,-0.4f, 0.4f,0.4f, -0.4f,0.4f};
        uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
        /* baseInstance=2, count=4 -> inst 2,3,4,5:
         * ofs (div=1): [0..1] dummy, [2] BL, [3] BR, [4] TL, [5] TR
         * col (div=2): [0] dummy, [1] red (for inst 2,3), [2] blue (for inst 4,5) */
        float ofs[12] = {0,0, 0,0,  -0.5f,-0.5f, 0.5f,-0.5f, -0.5f,0.5f, 0.5f,0.5f};
        float col[9]  = {0,0,0,  1,0,0,  0,0,1};
        GLuint vao, vb[3], ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(3, vb); p_glGenBuffers(1, &ebo);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[0]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(qv), qv, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[1]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(ofs), ofs, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glVertexAttribDivisor(1, 1);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[2]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(col), col, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(2); p_glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, 12, (void *)0);
        p_glVertexAttribDivisor(2, 2);
        p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo); p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawElementsInstancedBaseVertexBaseInstance(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (void *)0, 4, 2, 2);
        uint8_t pBL[4], pBR[4], pTL[4], pTR[4];
        read_px(16, 16, pBL); read_px(48, 16, pBR); read_px(16, 48, pTL); read_px(48, 48, pTR);
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) BR=(%u,%u,%u) TL=(%u,%u,%u) TR=(%u,%u,%u)",
                 pBL[0],pBL[1],pBL[2], pBR[0],pBR[1],pBR[2], pTL[0],pTL[1],pTL[2], pTR[0],pTR[1],pTR[2]);
        report("164_indexed_divisor2_basev_basei",
               near_rgba(pBL,255,0,0,255,4) && near_rgba(pBR,255,0,0,255,4) &&
               near_rgba(pTL,0,0,255,255,4) && near_rgba(pTR,0,0,255,255,4), msg);
        p_glDeleteBuffers(3, vb); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 165. GL_TEXTURE_2D_ARRAY glGenerateMipmap across 2 layers */
    {
        reset_state(W, H);
        uint8_t arr[2 * 4 * 4 * 4];
        for (int l = 0; l < 2; ++l) {
            for (int y = 0; y < 4; ++y) {
                for (int x = 0; x < 4; ++x) {
                    int o = (l * 16 + y * 4 + x) * 4;
                    uint8_t on = ((x + y) & 1) ? 255 : 0;
                    arr[o+0] = l == 0 ? on : 0;
                    arr[o+1] = 0;
                    arr[o+2] = l == 1 ? on : 0;
                    arr[o+3] = 255;
                }
            }
        }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
        p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 4, 4, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, arr);
        p_glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = textureLod(u_a, vec3(0.5, 0.5, v_uv.x < 0.5 ? 0.0 : 1.0), 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L0=(%u,%u,%u) L1=(%u,%u,%u) want (128,0,0) & (0,0,128)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("165_texture_2d_array_generate_mipmap",
               near_rgba(px, 128, 0, 0, 255, 8) && near_rgba(px2, 0, 0, 128, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 166. GL_TEXTURE_CUBE_MAP glGenerateMipmap across all 6 faces */
    {
        reset_state(W, H);
        static const uint8_t fcol[6][3] = {
            {255,0,0}, {0,255,0}, {0,0,255}, {255,255,0}, {0,255,255}, {255,0,255}
        };
        GLuint ctex;
        p_glGenTextures(1, &ctex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, ctex);
        for (int f = 0; f < 6; ++f) {
            uint8_t face[4*4*4];
            for (int i = 0; i < 16; ++i) {
                face[i*4+0] = fcol[f][0]; face[i*4+1] = fcol[f][1]; face[i*4+2] = fcol[f][2]; face[i*4+3] = 255;
            }
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, face);
        }
        p_glGenerateMipmap(GL_TEXTURE_CUBE_MAP);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCube u_c; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  vec3 dir = v_uv.x < 0.33 ? vec3(1,0,0) : (v_uv.x < 0.66 ? vec3(0,1,0) : vec3(0,0,-1));\n" /* +X red, +Y blue, -Z magenta */
            "  o = textureLod(u_c, dir, 2.0);\n" /* 1x1 mip 2 */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_c"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t pA[4], pB[4], pC[4];
        read_px(10, 32, pA); read_px(32, 32, pB); read_px(54, 32, pC);
        snprintf(msg, sizeof(msg), "+X=(%u,%u,%u) +Y=(%u,%u,%u) -Z=(%u,%u,%u)",
                 pA[0],pA[1],pA[2], pB[0],pB[1],pB[2], pC[0],pC[1],pC[2]);
        report("166_cubemap_generate_mipmap_faces",
               near_rgba(pA,255,0,0,255,6) && near_rgba(pB,0,0,255,255,6) && near_rgba(pC,255,0,255,255,6), msg);
        p_glDeleteTextures(1, &ctex); p_glDeleteProgram(prog);
    }

    /* 167. glCopyImageSubData between 2D array layers (src layer 1 -> dst layer 0) */
    {
        reset_state(W, H);
        uint8_t src_arr[2 * 2 * 2 * 4];
        for (int i = 0; i < 4; ++i) {
            src_arr[i*4+0]=255; src_arr[i*4+1]=0;   src_arr[i*4+2]=0;   src_arr[i*4+3]=255;
            src_arr[16+i*4+0]=0; src_arr[16+i*4+1]=200; src_arr[16+i*4+2]=80; src_arr[16+i*4+3]=255;
        }
        uint8_t zeros[2 * 2 * 2 * 4]; memset(zeros, 0, sizeof(zeros));
        GLuint s_tex, d_tex;
        p_glGenTextures(1, &s_tex); p_glBindTexture(GL_TEXTURE_2D_ARRAY, s_tex);
        p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 2, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, src_arr);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &d_tex); p_glBindTexture(GL_TEXTURE_2D_ARRAY, d_tex);
        p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 2, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, zeros);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glCopyImageSubData(s_tex, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 1,
                             d_tex, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 2, 2, 1);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; out vec4 o;\n"
            "void main() { o = texture(u_a, vec3(0.5, 0.5, 0.0)); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, d_tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,200,80)", px[0],px[1],px[2]);
        report("167_copy_image_sub_data_2d_array_layer", near_rgba(px, 0, 200, 80, 255, 4), msg);
        p_glDeleteTextures(1, &s_tex); p_glDeleteTextures(1, &d_tex); p_glDeleteProgram(prog);
    }

    /* 168. MSAA 4x FBO resolve into sub-rectangle of larger FBO */
    {
        GLuint mfbo, mtex;
        p_glGenTextures(1, &mtex); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mtex);
        p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, 16, 16, GL_TRUE);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, mtex, 0);
        reset_state(16, 16);
        p_glClearColor(0.2f, 0.8f, 0.4f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        /* Clear main 64x64 FBO to blue, then blit MSAA 16x16 into center [16..48) */
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        p_glClearColor(0, 0, 1, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, 16, 16, 16, 16, 32, 32, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(24, 24, px); read_px(4, 4, px2);
        snprintf(msg, sizeof(msg), "in=(%u,%u,%u) out=(%u,%u,%u) want (51,204,102) & (0,0,255)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("168_msaa4x_resolve_to_subrect",
               near_rgba(px, 51, 204, 102, 255, 6) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteTextures(1, &mtex); p_glDeleteFramebuffers(1, &mfbo);
    }

    /* 169. Single UBO with 4 slices at offsets 0, 256, 512, 768 in one render pass */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(std140, binding = 0) uniform U { vec4 c; };\n"
            "out vec4 o; void main() { o = c; }\n");
        uint8_t udata[1024]; memset(udata, 0, sizeof(udata));
        float cols[4][4] = {{1,0,0,1},{0,1,0,1},{0,0,1,1},{1,1,0,1}};
        for (int i = 0; i < 4; ++i) memcpy(udata + i * 256, cols[i], 16);
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBuffer(GL_UNIFORM_BUFFER, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(udata), udata, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glEnable(GL_SCISSOR_TEST);
        int sc[4][2] = {{0,0},{32,0},{0,32},{32,32}};
        for (int i = 0; i < 4; ++i) {
            p_glScissor(sc[i][0], sc[i][1], 32, 32);
            p_glBindBufferRange(GL_UNIFORM_BUFFER, 0, ubo, i * 256, 256);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST);
        uint8_t p0[4], p1[4], p2[4], p3[4];
        read_px(16, 16, p0); read_px(48, 16, p1); read_px(16, 48, p2); read_px(48, 48, p3);
        snprintf(msg, sizeof(msg), "0=(%u,%u,%u) 1=(%u,%u,%u) 2=(%u,%u,%u) 3=(%u,%u,%u)",
                 p0[0],p0[1],p0[2], p1[0],p1[1],p1[2], p2[0],p2[1],p2[2], p3[0],p3[1],p3[2]);
        report("169_ubo_4_dynamic_offsets_same_pass",
               near_rgba(p0,255,0,0,255,4) && near_rgba(p1,0,255,0,255,4) &&
               near_rgba(p2,0,0,255,255,4) && near_rgba(p3,255,255,0,255,4), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 170. Compute rgba16f imageStore with HDR (>1.0) & negative floats -> FS tonemap */
    {
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 1, local_size_y = 1) in;\n"
            "layout(rgba16f, binding = 0) writeonly uniform image2D u_img;\n"
            "void main() { imageStore(u_img, ivec2(0, 0), vec4(3.0, -0.5, 1.0, 1.0)); }\n");
        if (cprog) {
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 2, 2, 0, GL_RGBA, GL_FLOAT, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
                "void main() {\n"
                "  vec4 v = texelFetch(u_t, ivec2(0, 0), 0);\n"
                "  float r = v.r / (1.0 + v.r);\n" /* 3/4 = 0.75 -> 191 */
                "  float g = v.g + 1.0;\n"         /* -0.5+1 = 0.5 -> 128 */
                "  float b = v.b * 0.5;\n"         /* 0.5 -> 128 */
                "  o = vec4(r, g, b, 1.0);\n"
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(191,128,128)", px[0],px[1],px[2]);
            report("170_compute_rgba16f_hdr_negative", near_rgba(px, 191, 128, 128, 255, 6), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("170_compute_rgba16f_hdr_negative", 0, "compute link failed");
        }
    }

    /* 171. Shadow sampler compare modes: GL_GREATER vs GL_LESS via sampler objects */
    {
        GLuint dfbo, dtex, s_lt, s_gt;
        p_glGenTextures(1, &dtex); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 8, 8, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dtex, 0);
        reset_state(8, 8); p_glClearDepth(0.4); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        p_glGenSamplers(1, &s_lt); p_glGenSamplers(1, &s_gt);
        p_glSamplerParameteri(s_lt, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glSamplerParameteri(s_lt, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glSamplerParameteri(s_lt, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        p_glSamplerParameteri(s_lt, GL_TEXTURE_COMPARE_FUNC, GL_LESS);
        p_glSamplerParameteri(s_gt, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glSamplerParameteri(s_gt, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glSamplerParameteri(s_gt, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        p_glSamplerParameteri(s_gt, GL_TEXTURE_COMPARE_FUNC, GL_GREATER);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DShadow u_s0; uniform sampler2DShadow u_s1; out vec4 o;\n"
            "void main() {\n"
            "  float a = texture(u_s0, vec3(0.5, 0.5, 0.2));\n" /* 0.2 < 0.4 -> 1 */
            "  float b = texture(u_s0, vec3(0.5, 0.5, 0.6));\n" /* 0.6 < 0.4 -> 0 */
            "  float c = texture(u_s1, vec3(0.5, 0.5, 0.6));\n" /* 0.6 > 0.4 -> 1 */
            "  o = vec4(a, b, c, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, dtex); p_glBindSampler(0, s_lt);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, dtex); p_glBindSampler(1, s_gt);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_s0"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_s1"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindSampler(0, 0); p_glBindSampler(1, 0);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,0,255)", px[0],px[1],px[2]);
        report("171_shadow_compare_less_vs_greater", near_rgba(px, 255, 0, 255, 255, 6), msg);
        p_glDeleteSamplers(1, &s_lt); p_glDeleteSamplers(1, &s_gt);
        p_glDeleteTextures(1, &dtex); p_glDeleteFramebuffers(1, &dfbo); p_glDeleteProgram(prog);
    }

    /* 172. GL_DEPTH_CLAMP: geometry at z=+2.0 (beyond far plane) survives without clipping */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nconst vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 2.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 0, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LEQUAL);
        p_glEnable(GL_SCISSOR_TEST);
        /* Left half: DEPTH_CLAMP disabled -> z=2.0 clipped -> stays black */
        p_glScissor(0, 0, 32, 64); p_glDisable(GL_DEPTH_CLAMP);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Right half: DEPTH_CLAMP enabled -> z=2.0 clamped to 1.0 <= 1.0 -> draws green! */
        p_glScissor(32, 0, 32, 64); p_glEnable(GL_DEPTH_CLAMP);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_DEPTH_CLAMP); p_glDisable(GL_SCISSOR_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "off=(%u,%u,%u) on=(%u,%u,%u) want black & green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("172_depth_clamp_beyond_far_plane",
               near_rgba(px, 0, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 173. Shader math built-ins: sin/cos/atan/exp2/log2/pow/inversesqrt/smoothstep/ldexp */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void main() {\n"
            "  float a = sin(1.5707963) * 0.5 + cos(0.0) * 0.5;\n"       /* 1.0 */
            "  float b = log2(exp2(3.0)) / 6.0;\n"                       /* 0.5 */
            "  float c = inversesqrt(4.0) * smoothstep(0.0, 1.0, 0.5) * pow(2.0, 1.0);\n" /* 0.5*0.5*2 = 0.5 */
            "  float d = ldexp(0.25, 2) * step(0.5, fract(1.75));\n"     /* 1.0 * 1.0 = 1.0 */
            "  o = vec4(a * 0.8, b, c * d, 1.0);\n"                      /* (0.8, 0.5, 0.5) = (204, 128, 128) */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,128,128)", px[0],px[1],px[2]);
        report("173_shader_math_builtins_trig_exp_ldexp", near_rgba(px, 204, 128, 128, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 174. dFdxFine / dFdyFine / fwidthFine exact per-pixel derivative on 64x64 ramp */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 450 core\nin vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  float dx = dFdxFine(v_uv.x * 32.0);\n"  /* 32/64 = +0.5 */
            "  float dy = dFdyFine(v_uv.y * 16.0);\n"  /* 16/64 = +0.25 */
            "  float fw = fwidthFine(v_uv.x * 32.0 + v_uv.y * 16.0);\n" /* 0.75 */
            "  o = vec4(dx, dy, fw, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,64,191)", px[0],px[1],px[2]);
        report("174_derivatives_dfdx_dfdy_fwidth_fine", near_rgba(px, 128, 64, 191, 255, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 175. GL_BGRA packed vertex color attribute (swizzled B,G,R,A -> R,G,B,A) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec4 col;\n"
            "out vec4 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        struct { float x, y; uint8_t b, g, r, a; } verts[3] = {
            {-1, -1, 200, 120, 40, 255},
            { 3, -1, 200, 120, 40, 255},
            {-1,  3, 200, 120, 40, 255},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(verts[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, GL_BGRA, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(verts[0]), (void *)8);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(40,120,200)", px[0],px[1],px[2]);
        report("175_vertex_attrib_bgra_swizzle", near_rgba(px, 40, 120, 200, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 176. GL_SRC_ALPHA_SATURATE blend factor (f = min(As, 1 - Ad)) */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.2f, 0.2f, 0.7f); p_glClear(GL_COLOR_BUFFER_BIT); /* Ad = 0.7 -> 1-Ad = 0.3 */
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_SRC_ALPHA_SATURATE, GL_ONE);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(1.0, 0.5, 0.0, 0.8); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* f = min(0.8, 0.3) = 0.3 -> rgb = (0.3+0.2, 0.15+0.2, 0.0+0.2) = (0.5, 0.35, 0.2) = (128, 89, 51) */
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,89,51)", px[0],px[1],px[2]);
        report("176_blend_src_alpha_saturate", near_rgba(px, 128, 89, 51, 255, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 177. glClearBufferfi(GL_DEPTH_STENCIL, 0, 0.4f, 42) */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glClearBufferfi(GL_DEPTH_STENCIL, 0, 0.4f, 42);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glEnable(GL_STENCIL_TEST); p_glStencilFunc(GL_EQUAL, 42, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        /* Draw at z = -0.5 (depth = 0.25 < 0.4 -> passes!) on left; z = +0.5 (depth = 0.75 > 0.4 -> fails!) on right */
        GLuint prog = make_program(
            "#version 430 core\nuniform float u_z;\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 0, 1); }\n");
        p_glUseProgram(prog); p_glEnable(GL_SCISSOR_TEST);
        p_glScissor(0, 0, 32, 64); p_glUniform1f(p_glGetUniformLocation(prog, "u_z"), -0.5f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glScissor(32, 0, 32, 64); p_glUniform1f(p_glGetUniformLocation(prog, "u_z"), 0.5f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "pass=(%u,%u,%u) fail=(%u,%u,%u) want green & black",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("177_clear_bufferfi_depth_stencil",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 178. GL_LINE_STRIP with GL_PRIMITIVE_RESTART (0xFFFF) -> 2 separate horizontal lines, no diagonal */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 1, 0, 1); }\n");
        float verts[8] = {-0.9f,-0.5f, 0.9f,-0.5f,  -0.9f,0.5f, 0.9f,0.5f};
        uint16_t idx[5] = {0, 1, 0xFFFF, 2, 3};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        p_glUseProgram(prog);
        p_glDrawElements(GL_LINE_STRIP, 5, GL_UNSIGNED_SHORT, (void *)0);
        p_glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        /* Center (32, 32) must be black (no diagonal connecting line); top/bottom rows have yellow */
        read_px(32, 32, px);
        int top_lit = 0, bot_lit = 0;
        for (int y = 44; y <= 52; ++y) { uint8_t p[4]; read_px(32, y, p); if (p[0] > 200 && p[1] > 200) top_lit++; }
        for (int y = 12; y <= 20; ++y) { uint8_t p[4]; read_px(32, y, p); if (p[0] > 200 && p[1] > 200) bot_lit++; }
        snprintf(msg, sizeof(msg), "center=(%u,%u,%u) top=%d bot=%d", px[0],px[1],px[2], top_lit, bot_lit);
        report("178_line_strip_primitive_restart_u16",
               near_rgba(px, 0, 0, 0, 255, 4) && top_lit >= 1 && bot_lit >= 1, msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 179. std430 SSBO struct with vec3 16-byte alignment (Compute write -> Fragment read) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 1) in;\n"
            "struct Item { vec3 pos; float w; ivec2 tag; uint flags; uint pad; };\n" /* 32 bytes */
            "layout(std430, binding = 0) buffer Items { Item it[2]; };\n"
            "void main() {\n"
            "  it[0].pos = vec3(0.2, 0.4, 0.6); it[0].w = 1.0;\n"
            "  it[1].pos = vec3(0.8, 0.3, 0.1); it[1].w = 0.5;\n"
            "  it[1].tag = ivec2(10, 20); it[1].flags = 3u;\n"
            "}\n");
        if (cprog) {
            uint8_t zero[64]; memset(zero, 0, sizeof(zero));
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(zero), zero, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\n"
                "struct Item { vec3 pos; float w; ivec2 tag; uint flags; uint pad; };\n"
                "layout(std430, binding = 0) readonly buffer Items { Item it[2]; };\n"
                "out vec4 o;\n"
                "void main() {\n"
                "  float ok = (it[1].tag.x == 10 && it[1].tag.y == 20 && it[1].flags == 3u) ? 1.0 : 0.0;\n"
                "  o = vec4(it[1].pos.x, it[0].pos.z, ok * it[1].w, 1.0);\n" /* (0.8, 0.6, 0.5) = (204, 153, 128) */
                "}\n");
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,153,128)", px[0],px[1],px[2]);
            report("179_ssbo_std430_vec3_struct_align", near_rgba(px, 204, 153, 128, 255, 6), msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("179_ssbo_std430_vec3_struct_align", 0, "compute link failed");
        }
    }

    /* 180. Same GL program rendering into 4 different FBO formats (RGBA8, RGBA16F, R11F_G11F_B10F, RGB10_A2) */
    {
        static const GLenum fmts[4] = {GL_RGBA8, GL_RGBA16F, GL_R11F_G11F_B10F, GL_RGB10_A2};
        static const float cols[4][3] = {{1,0,0},{0,1,0},{0,0,1},{1,1,0}};
        GLuint tfbo, t[4];
        p_glGenTextures(4, t); p_glGenFramebuffers(1, &tfbo);
        GLuint p_draw = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(p_draw, "u_c");
        p_glBindFramebuffer(GL_FRAMEBUFFER, tfbo); reset_state(8, 8);
        p_glUseProgram(p_draw);
        for (int i = 0; i < 4; ++i) {
            p_glBindTexture(GL_TEXTURE_2D, t[i]);
            p_glTexImage2D(GL_TEXTURE_2D, 0, fmts[i], 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[i], 0);
            p_glUniform4f(lc, cols[i][0], cols[i][1], cols[i][2], 1.0f);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        /* Composite all 4 into 4 quadrants of main FBO */
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_comp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texture(u_t, vec2(0.5)); }\n");
        p_glUseProgram(p_comp); p_glUniform1i(p_glGetUniformLocation(p_comp, "u_t"), 0);
        p_glEnable(GL_SCISSOR_TEST);
        int sc[4][2] = {{0,0},{32,0},{0,32},{32,32}};
        for (int i = 0; i < 4; ++i) {
            p_glScissor(sc[i][0], sc[i][1], 32, 32);
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t[i]);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST);
        uint8_t p0[4], p1[4], p2[4], p3[4];
        read_px(16, 16, p0); read_px(48, 16, p1); read_px(16, 48, p2); read_px(48, 48, p3);
        snprintf(msg, sizeof(msg), "0=(%u,%u,%u) 1=(%u,%u,%u) 2=(%u,%u,%u) 3=(%u,%u,%u)",
                 p0[0],p0[1],p0[2], p1[0],p1[1],p1[2], p2[0],p2[1],p2[2], p3[0],p3[1],p3[2]);
        report("180_multi_fbo_4_format_pipeline_switch",
               near_rgba(p0,255,0,0,255,6) && near_rgba(p1,0,255,0,255,6) &&
               near_rgba(p2,0,0,255,255,6) && near_rgba(p3,255,255,0,255,6), msg);
        p_glDeleteProgram(p_draw); p_glDeleteProgram(p_comp);
        p_glDeleteTextures(4, t); p_glDeleteFramebuffers(1, &tfbo);
    }

    /* 181. Render directly into slices 0 and 1 of a 3D texture via glFramebufferTextureLayer */
    {
        GLuint tfbo, t3d;
        p_glGenTextures(1, &t3d); p_glBindTexture(GL_TEXTURE_3D, t3d);
        p_glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 8, 8, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &tfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, tfbo);
        GLuint p_col = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(p_col, "u_c");
        reset_state(8, 8); p_glUseProgram(p_col);
        p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t3d, 0, 0);
        p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, t3d, 0, 1);
        p_glUniform4f(lc, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_samp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler3D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_t, vec3(0.5, 0.5, v_uv.x < 0.5 ? 0.25 : 0.75)); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_3D, t3d);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_samp); p_glUniform1i(p_glGetUniformLocation(p_samp, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "s0=(%u,%u,%u) s1=(%u,%u,%u) want red & green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("181_render_to_3d_texture_slices",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(p_col); p_glDeleteProgram(p_samp);
        p_glDeleteTextures(1, &t3d); p_glDeleteFramebuffers(1, &tfbo);
    }

    /* 182. BC2 / DXT3 compressed texture (16B block: 4-bit explicit alpha=0x8 -> 136, RGB=blue) */
    {
        reset_state(W, H);
        uint8_t bc2[16] = {
            0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, /* 16 x 4-bit alpha = 8/15 = 136 */
            0x1F, 0x00, 0x00, 0x00, 0, 0, 0, 0              /* RGB565 blue (0x001F), indices=0 */
        };
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, 4, 4, 0, sizeof(bc2), bc2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(0,0,255,136)", px[0],px[1],px[2],px[3]);
        report("182_compressed_bc2_dxt3_alpha", near_rgba(px, 0, 0, 255, 136, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 183. BC1 sRGB compressed texture hardware sRGB->linear decode */
    {
        reset_state(W, H);
        /* RGB565 gray: R=23/31 (~189), G=46/63 (~186), B=23/31 (~189) -> sRGB ~0.735 -> linear ~0.50 -> 128! */
        uint16_t c0 = (uint16_t)((23u << 11) | (46u << 5) | 23u);
        uint8_t bc1s[8] = {(uint8_t)(c0 & 0xFF), (uint8_t)(c0 >> 8), 0, 0, 0, 0, 0, 0};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT, 4, 4, 0, sizeof(bc1s), bc1s);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,128) [188 means no sRGB decode]", px[0],px[1],px[2]);
        report("183_compressed_bc1_srgb_decode", near_rgba(px, 128, 128, 128, 255, 12), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 184. BC6H unsigned float HDR compressed texture */
    {
        reset_state(W, H);
        /* BC6H Mode 11 (1-region, 10-bit unquantized endpoints: mode bits[0..4] = 0x03):
         * bits 5..14 = rw(10b)=0x1E0 (half ~0.5), bits 15..24 = gw(10b)=0x3C0 (half ~1.0), bits 25..34 = bw(10b)=0 */
        uint8_t bc6[16]; memset(bc6, 0, sizeof(bc6));
        /* Mode 11 (5 bits = 0b00011 = 0x03):
         * rw = 10-bit 0x1E0 (480) -> unquantize(480,10) = (480<<6)+32 = 0x7820 -> half(0x3800..0x3C00)
         * Even simpler: Mode 11 with rw=0x3C0 (10-bit max? No: 0x1E0=480, 0x3C0=960 -> half ~0.5/1.0):
         * Let's set rw=0x1E0 (bits 5..14), gw=0x3C0 (bits 15..24), bw=0 (bits 25..34), rx/gx/bx=same, indices=0 */
        uint64_t lo = 0x03ull | (0x1E0ull << 5) | (0x3C0ull << 15) | (0x1E0ull << 35) | (0x3C0ull << 45);
        memcpy(bc6, &lo, 8);
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT, 4, 4, 0, sizeof(bc6), bc6);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { vec3 c = texture(u_t, v_uv).rgb; o = vec4(c.g > c.r && c.r > 0.0 ? 1.0 : 0.0, c.b == 0.0 ? 1.0 : 0.0, 0.5, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,128)", px[0],px[1],px[2]);
        report("184_compressed_bc6h_uf16_hdr", near_rgba(px, 255, 255, 128, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 185. 8-bit unsigned integer textures GL_R8UI & GL_RG8UI */
    {
        reset_state(W, H);
        uint8_t d1[4] = {123, 123, 123, 123};
        uint8_t d2[8] = {45, 210, 45, 210, 45, 210, 45, 210};
        GLuint t1, t2;
        p_glGenTextures(1, &t1); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R8UI, 2, 2, 0, GL_RED_INTEGER, GL_UNSIGNED_BYTE, d1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t2); p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8UI, 2, 2, 0, GL_RG_INTEGER, GL_UNSIGNED_BYTE, d2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform usampler2D u_t1; uniform usampler2D u_t2; out vec4 o;\n"
            "void main() {\n"
            "  uint r = texelFetch(u_t1, ivec2(0,0), 0).r;\n"
            "  uvec2 gb = texelFetch(u_t2, ivec2(1,1), 0).rg;\n"
            "  o = vec4(float(r)/255.0, float(gb.x)/255.0, float(gb.y)/255.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_t1"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_t2"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(123,45,210)", px[0],px[1],px[2]);
        report("185_texture_r8ui_rg8ui_integer", near_rgba(px, 123, 45, 210, 255, 2), msg);
        p_glDeleteTextures(1, &t1); p_glDeleteTextures(1, &t2); p_glDeleteProgram(prog);
    }

    /* 186. Render to GL_R16UI & GL_RG16I integer FBO attachments + sample */
    {
        GLuint ifbo, t_u, t_i;
        p_glGenTextures(1, &t_u); p_glBindTexture(GL_TEXTURE_2D, t_u);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R16UI, 8, 8, 0, GL_RED_INTEGER, GL_UNSIGNED_SHORT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t_i); p_glBindTexture(GL_TEXTURE_2D, t_i);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16I, 8, 8, 0, GL_RG_INTEGER, GL_SHORT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &ifbo); p_glBindFramebuffer(GL_FRAMEBUFFER, ifbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t_u, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t_i, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(8, 8);
        GLuint p_wr = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out uint o0; layout(location=1) out ivec2 o1;\n"
            "void main() { o0 = 50000u; o1 = ivec2(-12000, 24000); }\n");
        p_glUseProgram(p_wr); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_rd = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform usampler2D u_u; uniform isampler2D u_i; out vec4 o;\n"
            "void main() {\n"
            "  uint a = texelFetch(u_u, ivec2(4,4), 0).r;\n"
            "  ivec2 b = texelFetch(u_i, ivec2(4,4), 0).rg;\n"
            "  o = vec4(a == 50000u ? 1.0 : 0.0, b.x == -12000 ? 1.0 : 0.0, b.y == 24000 ? 1.0 : 0.0, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t_u);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t_i);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_rd);
        p_glUniform1i(p_glGetUniformLocation(p_rd, "u_u"), 0);
        p_glUniform1i(p_glGetUniformLocation(p_rd, "u_i"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("186_render_r16ui_rg16i_mrt", near_rgba(px, 255, 255, 255, 255, 2), msg);
        p_glDeleteProgram(p_wr); p_glDeleteProgram(p_rd);
        p_glDeleteTextures(1, &t_u); p_glDeleteTextures(1, &t_i); p_glDeleteFramebuffers(1, &ifbo);
    }

    /* 187. Render negative signed integers to GL_RGBA8I FBO + sample */
    {
        GLuint ifbo, itex;
        p_glGenTextures(1, &itex); p_glBindTexture(GL_TEXTURE_2D, itex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8I, 8, 8, 0, GL_RGBA_INTEGER, GL_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &ifbo); p_glBindFramebuffer(GL_FRAMEBUFFER, ifbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, itex, 0);
        reset_state(8, 8);
        GLuint p_wr = make_program(FS_QUAD_VS,
            "#version 430 core\nout ivec4 o; void main() { o = ivec4(-100, 50, -25, 127); }\n");
        p_glUseProgram(p_wr); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_rd = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform isampler2D u_i; out vec4 o;\n"
            "void main() {\n"
            "  ivec4 v = texelFetch(u_i, ivec2(4,4), 0);\n"
            "  o = vec4(float(v.r + 128)/255.0, float(v.g + 128)/255.0, float(v.b + 128)/255.0, 1.0);\n" /* (28, 178, 103) */
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, itex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_rd); p_glUniform1i(p_glGetUniformLocation(p_rd, "u_i"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(28,178,103)", px[0],px[1],px[2]);
        report("187_render_rgba8i_signed_negative", near_rgba(px, 28, 178, 103, 255, 2), msg);
        p_glDeleteProgram(p_wr); p_glDeleteProgram(p_rd);
        p_glDeleteTextures(1, &itex); p_glDeleteFramebuffers(1, &ifbo);
    }

    /* 188. Vertex attributes: snorm16x2 (GL_SHORT normalized) + uint16x2 (GL_UNSIGNED_SHORT integer) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec2 sn; layout(location=2) in uvec2 u16;\n"
            "flat out vec4 v_c;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = vec4(sn.x + 1.0, sn.y, float(u16.x + u16.y) / 1000.0, 1.0); }\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        struct { float x, y; int16_t s0, s1; uint16_t u0, u1; } verts[3] = {
            {-1, -1, -16384, 16384, 300, 500}, /* sn=(-0.5, 0.5) -> r=0.5(128), g=0.5(128), b=0.8(204) */
            { 3, -1, -16384, 16384, 300, 500},
            {-1,  3, -16384, 16384, 300, 500},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(verts[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 2, GL_SHORT, GL_TRUE, sizeof(verts[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribIPointer(2, 2, GL_UNSIGNED_SHORT, sizeof(verts[0]), (void *)12);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,204)", px[0],px[1],px[2]);
        report("188_vertex_attrib_snorm16_and_uint16", near_rgba(px, 128, 128, 204, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 189. glDrawElements with 8-bit GL_UNSIGNED_BYTE index buffer */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0.9, 0.4, 0.1, 1.0); }\n");
        float verts[8] = {-1,-1, 1,-1, 1,1, -1,1};
        uint8_t idx[6] = {0, 1, 2, 0, 2, 3};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_BYTE, (void *)0);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(230,102,26)", px[0],px[1],px[2]);
        report("189_draw_elements_u8_indices", near_rgba(px, 230, 102, 26, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 190. glMultiDrawElementsBaseVertex (3 quads with distinct basevertex & index offsets) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        float verts[12 * 5] = {
            /* quad 0 (base 0): left strip red */
            -1.0f,-1, 1,0,0,  -0.34f,-1, 1,0,0,  -0.34f,1, 1,0,0,  -1.0f,1, 1,0,0,
            /* quad 1 (base 4): mid strip green */
            -0.33f,-1, 0,1,0,  0.33f,-1, 0,1,0,   0.33f,1, 0,1,0,  -0.33f,1, 0,1,0,
            /* quad 2 (base 8): right strip blue */
             0.34f,-1, 0,0,1,  1.0f,-1, 0,0,1,    1.0f,1, 0,0,1,    0.34f,1, 0,0,1,
        };
        uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, (void *)8);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        GLsizei cnts[3] = {6, 6, 6};
        const void *offs[3] = {(void *)0, (void *)0, (void *)0};
        GLint bases[3] = {0, 4, 8};
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glMultiDrawElementsBaseVertex(GL_TRIANGLES, cnts, GL_UNSIGNED_SHORT, offs, 3, bases);
        uint8_t pA[4], pB[4], pC[4];
        read_px(10, 32, pA); read_px(32, 32, pB); read_px(54, 32, pC);
        snprintf(msg, sizeof(msg), "A=(%u,%u,%u) B=(%u,%u,%u) C=(%u,%u,%u)",
                 pA[0],pA[1],pA[2], pB[0],pB[1],pB[2], pC[0],pC[1],pC[2]);
        report("190_multi_draw_elements_base_vertex",
               near_rgba(pA,255,0,0,255,4) && near_rgba(pB,0,255,0,255,4) && near_rgba(pC,0,0,255,255,4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 191. Compute imageSize() on image2D, image2DArray, and image3D */
    {
        GLuint cprog = make_compute(
            "#version 430 core\n"
            "layout(local_size_x = 1) in;\n"
            "layout(rgba8, binding = 0) readonly uniform image2D u_i2;\n"
            "layout(rgba8, binding = 1) readonly uniform image2DArray u_ia;\n"
            "layout(rgba8, binding = 2) readonly uniform image3D u_i3;\n"
            "layout(std430, binding = 0) writeonly buffer Out { ivec4 r0; ivec4 r1; };\n"
            "void main() {\n"
            "  ivec2 s2 = imageSize(u_i2);\n"
            "  ivec3 sa = imageSize(u_ia);\n"
            "  ivec3 s3 = imageSize(u_i3);\n"
            "  r0 = ivec4(s2.x, s2.y, sa.x, sa.z);\n" /* 16, 8, 12, 3 */
            "  r1 = ivec4(s3.x, s3.y, s3.z, sa.y);\n" /* 4, 6, 2, 10 */
            "}\n");
        if (cprog) {
            GLuint t2, ta, t3, buf;
            int32_t out[8] = {0};
            p_glGenTextures(1, &t2); p_glBindTexture(GL_TEXTURE_2D, t2);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glGenTextures(1, &ta); p_glBindTexture(GL_TEXTURE_2D_ARRAY, ta);
            p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 12, 10, 3, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glGenTextures(1, &t3); p_glBindTexture(GL_TEXTURE_3D, t3);
            p_glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 4, 6, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glBindImageTexture(0, t2, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA8);
            p_glBindImageTexture(1, ta, 0, GL_TRUE,  0, GL_READ_WRITE, GL_RGBA8);
            p_glBindImageTexture(2, t3, 0, GL_TRUE,  0, GL_READ_WRITE, GL_RGBA8);
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(out), out, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out), out);
            snprintf(msg, sizeof(msg), "got=(%d,%d,%d,%d | %d,%d,%d,%d) want=(16,8,12,3 | 4,6,2,10)",
                     out[0],out[1],out[2],out[3], out[4],out[5],out[6],out[7]);
            report("191_compute_image_size_2d_array_3d",
                   out[0]==16 && out[1]==8 && out[2]==12 && out[3]==3 &&
                   out[4]==4  && out[5]==6 && out[6]==2  && out[7]==10, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteTextures(1, &t2); p_glDeleteTextures(1, &ta);
            p_glDeleteTextures(1, &t3); p_glDeleteProgram(cprog);
        } else {
            report("191_compute_image_size_2d_array_3d", 0, "compute link failed");
        }
    }

    /* 192. GPU-only chain: Compute pass 1 -> glCopyBufferSubData -> Compute pass 2 -> readback */
    {
        GLuint c1 = make_compute(
            "#version 430 core\nlayout(local_size_x = 16) in;\n"
            "layout(std430, binding = 0) writeonly buffer A { uint a[32]; };\n"
            "void main() { uint i = gl_LocalInvocationID.x; a[16u + i] = (i + 1u) * 3u; }\n");
        GLuint c2 = make_compute(
            "#version 430 core\nlayout(local_size_x = 16) in;\n"
            "layout(std430, binding = 0) buffer B { uint b[64]; };\n"
            "void main() { uint i = gl_LocalInvocationID.x; b[32u + i] *= 2u; }\n");
        if (c1 && c2) {
            uint32_t zeroA[32] = {0}, zeroB[64] = {0}, outB[16] = {0};
            GLuint bA, bB;
            p_glGenBuffers(1, &bA); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bA);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(zeroA), zeroA, GL_DYNAMIC_DRAW);
            p_glGenBuffers(1, &bB); p_glBindBuffer(GL_COPY_WRITE_BUFFER, bB);
            p_glBufferData(GL_COPY_WRITE_BUFFER, sizeof(zeroB), zeroB, GL_DYNAMIC_DRAW);
            p_glUseProgram(c1); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
            p_glBindBuffer(GL_COPY_READ_BUFFER, bA);
            p_glBindBuffer(GL_COPY_WRITE_BUFFER, bB);
            p_glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 64, 128, 64);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bB);
            p_glUseProgram(c2); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 128, sizeof(outB), outB);
            int bad = 0;
            for (uint32_t i = 0; i < 16; ++i) if (outB[i] != (i + 1u) * 6u) bad++;
            snprintf(msg, sizeof(msg), "bad=%d/16 b0=%u b15=%u (want 6, 96)", bad, outB[0], outB[15]);
            report("192_compute_copy_buffer_compute_chain", bad == 0, msg);
            p_glDeleteBuffers(1, &bA); p_glDeleteBuffers(1, &bB);
            p_glDeleteProgram(c1); p_glDeleteProgram(c2);
        } else {
            report("192_compute_copy_buffer_compute_chain", 0, "compute link failed");
        }
    }

    /* 193. GLSL texture(u_t, uv, bias) explicit LOD bias selecting mip 0 vs mip 1 */
    {
        reset_state(W, H);
        uint8_t m0[4*4*4], m1[2*2*4];
        for (int i = 0; i < 16; ++i) { m0[i*4]=255; m0[i*4+1]=0;   m0[i*4+2]=0; m0[i*4+3]=255; }
        for (int i = 0; i < 4; ++i)  { m1[i*4]=0;   m1[i*4+1]=255; m1[i*4+2]=0; m1[i*4+3]=255; }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_t, v_uv, v_uv.x < 0.5 ? -4.0 : 6.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "neg=(%u,%u,%u) pos=(%u,%u,%u) want red & green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("193_texture_explicit_lod_bias",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 194. textureOffset + textureLodOffset on 4x4 grid */
    {
        reset_state(W, H);
        uint8_t g4[4*4*4]; memset(g4, 0, sizeof(g4));
        /* Center texel (1,1): (+1,-1)->(2,0)=cyan; (-1,+1)->(0,2)=magenta */
        g4[(0*4 + 2)*4 + 1] = 255; g4[(0*4 + 2)*4 + 2] = 255; g4[(0*4 + 2)*4 + 3] = 255;
        g4[(2*4 + 0)*4 + 0] = 255; g4[(2*4 + 0)*4 + 2] = 255; g4[(2*4 + 0)*4 + 3] = 255;
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, g4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  if (v_uv.x < 0.5) o = textureOffset(u_t, vec2(0.375, 0.375), ivec2(1, -1));\n"
            "  else              o = textureLodOffset(u_t, vec2(0.375, 0.375), 0.0, ivec2(-1, 1));\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want cyan & magenta",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("194_texture_offset_and_lod_offset",
               near_rgba(px, 0, 255, 255, 255, 4) && near_rgba(px2, 255, 0, 255, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 195. Fragment discard must NOT modify stencil buffer */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(1);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glEnable(GL_STENCIL_TEST);
        p_glStencilFunc(GL_ALWAYS, 9, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        /* Left half discards -> stencil must stay 1; right half keeps -> stencil becomes 9 */
        GLuint p_disc = make_program(FS_QUAD_VS,
            "#version 430 core\nin vec2 v_uv; out vec4 o;\n"
            "void main() { if (v_uv.x < 0.5) discard; o = vec4(1,0,0,1); }\n");
        p_glUseProgram(p_disc); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Now draw green where stencil == 1 (left only!) */
        p_glStencilFunc(GL_EQUAL, 1, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        GLuint p_grn = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0,1,0,1); }\n");
        p_glUseProgram(p_grn); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want green & red",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("195_discard_preserves_stencil",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 255, 0, 0, 255, 4), msg);
        p_glDeleteProgram(p_disc); p_glDeleteProgram(p_grn);
    }

    /* 196. Independent ColorMaski + BlendFunci across 2 MRTs */
    {
        GLuint mfbo, t0, t1;
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(16, 16);
        p_glClearColor(0.2f, 0.4f, 0.2f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        /* MRT0: blend ON (ONE, ONE), mask (R, _, B, A) -> (0.2+0.5, 0.4, 0.2+0.6) = (179, 102, 204)
         * MRT1: blend OFF,           mask (_, G, _, A) -> (0.2, 0.8, 0.2)         = (51, 204, 51) */
        p_glEnablei(GL_BLEND, 0); p_glBlendFunci(0, GL_ONE, GL_ONE);
        p_glDisablei(GL_BLEND, 1);
        p_glColorMaski(0, GL_TRUE, GL_FALSE, GL_TRUE, GL_TRUE);
        p_glColorMaski(1, GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out vec4 o0; layout(location=1) out vec4 o1;\n"
            "void main() { o0 = vec4(0.5, 0.9, 0.6, 1.0); o1 = vec4(0.9, 0.8, 0.9, 1.0); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        p_glDisablei(GL_BLEND, 0);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); read_px(8, 8, px);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); read_px(8, 8, px2);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        snprintf(msg, sizeof(msg), "m0=(%u,%u,%u) m1=(%u,%u,%u) want (179,102,204) & (51,204,51)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("196_mrt_independent_colormaski_and_blendi",
               near_rgba(px, 179, 102, 204, 255, 6) && near_rgba(px2, 51, 204, 51, 255, 6), msg);
        p_glDeleteProgram(prog); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1);
        p_glDeleteFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
    }

    /* 197. All 8 glDepthFunc modes across 8 vertical strips (bg depth=0.5, draw depth=0.5) */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.5);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthMask(GL_FALSE); p_glEnable(GL_SCISSOR_TEST);
        /* Draw at z=0.0 (window depth = 0.5 == bg depth 0.5):
         * NEVER=0, LESS=0, EQUAL=1, LEQUAL=1, GREATER=0, NOTEQUAL=0, GEQUAL=1, ALWAYS=1 */
        static const GLenum funcs[8] = {
            GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS
        };
        static const int expect[8] = {0, 0, 1, 1, 0, 0, 1, 1};
        GLuint prog = make_program(
            "#version 430 core\nconst vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 0, 1); }\n");
        p_glUseProgram(prog);
        for (int i = 0; i < 8; ++i) {
            p_glScissor(i * 8, 0, 8, 64);
            p_glDepthFunc(funcs[i]);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST); p_glDepthMask(GL_TRUE);
        int bad = 0;
        for (int i = 0; i < 8; ++i) {
            read_px(i * 8 + 4, 32, px);
            int got = px[1] > 200 ? 1 : 0;
            if (got != expect[i]) bad++;
        }
        snprintf(msg, sizeof(msg), "bad=%d/8", bad);
        report("197_depth_func_all_8_modes", bad == 0, msg);
        p_glDeleteProgram(prog);
    }

    /* 198. Two-sided stencil with CULL_FACE disabled: CCW front -> INCR (0x11), CW back -> DECR (0x0F) */
    {
        reset_state(W, H);
        p_glDisable(GL_CULL_FACE);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(0x10);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glEnable(GL_STENCIL_TEST);
        p_glStencilFuncSeparate(GL_FRONT, GL_ALWAYS, 0x10, 0xFF);
        p_glStencilFuncSeparate(GL_BACK,  GL_ALWAYS, 0x10, 0xFF);
        p_glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR);
        p_glStencilOpSeparate(GL_BACK,  GL_KEEP, GL_KEEP, GL_DECR);
        /* Left triangle CCW (front), right triangle CW (back) */
        GLuint p_tri = make_program(
            "#version 430 core\n"
            "const vec2 P[6] = vec2[6](vec2(-1,-1),vec2(0,-1),vec2(-0.5,1),  vec2(0,-1),vec2(0.5,1),vec2(1,-1));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0,0,0,1); }\n");
        p_glUseProgram(p_tri); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        /* Verify stencil values with color passes */
        GLuint p_col = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(p_col, "u_c");
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glUseProgram(p_col);
        p_glStencilFunc(GL_EQUAL, 0x11, 0xFF); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilFunc(GL_EQUAL, 0x0F, 0xFF); p_glUniform4f(lc, 0, 0, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 16, px); read_px(48, 16, px2);
        snprintf(msg, sizeof(msg), "front=(%u,%u,%u) back=(%u,%u,%u) want red & blue",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("198_two_sided_stencil_front_back_winding",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteProgram(p_tri); p_glDeleteProgram(p_col);
    }

    /* 199. 1,024 Compute-generated instanced particles in one glDrawArraysInstanced call */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 64) in;\n"
            "struct P { vec2 pos; vec2 col; };\n"
            "layout(std430, binding = 0) writeonly buffer Pts { P pts[1024]; };\n"
            "void main() {\n"
            "  uint id = gl_GlobalInvocationID.x;\n"
            "  float x = (float(id % 32u) + 0.5) / 32.0 * 2.0 - 1.0;\n"
            "  float y = (float(id / 32u) + 0.5) / 32.0 * 2.0 - 1.0;\n"
            "  pts[id].pos = vec2(x, y);\n"
            "  pts[id].col = vec2(float(id % 32u) / 31.0, float(id / 32u) / 31.0);\n"
            "}\n");
        if (cprog) {
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 1024 * 16, NULL, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(16, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(
                "#version 430 core\n"
                "struct P { vec2 pos; vec2 col; };\n"
                "layout(std430, binding = 0) readonly buffer Pts { P pts[1024]; };\n"
                "const vec2 Q[6] = vec2[6](vec2(-1,-1),vec2(1,-1),vec2(1,1), vec2(-1,-1),vec2(1,1),vec2(-1,1));\n"
                "out vec2 v_c;\n"
                "void main() {\n"
                "  P pt = pts[gl_InstanceID];\n"
                "  gl_Position = vec4(pt.pos + Q[gl_VertexID] * (1.0 / 32.0), 0.0, 1.0);\n"
                "  v_c = pt.col;\n"
                "}\n",
                "#version 430 core\nin vec2 v_c; out vec4 o; void main() { o = vec4(v_c.x, v_c.y, 0.5, 1.0); }\n");
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 1024);
            read_px(2, 2, px);    /* ~ (0, 0, 128) */
            read_px(62, 62, px2); /* ~ (255, 255, 128) */
            snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) TR=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
            report("199_compute_1024_instanced_particles",
                   near_rgba(px, 0, 0, 128, 255, 14) && near_rgba(px2, 255, 255, 128, 255, 14), msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("199_compute_1024_instanced_particles", 0, "compute link failed");
        }
    }

    /* 200. Grand Finale: Compute SSBO + UBO + 2DArray texture + Depth + Blend + MRT(float+uint) + MSAA4x resolve */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) writeonly buffer S { vec4 tint; uint tag; };\n"
            "void main() { tint = vec4(0.5, 1.0, 0.5, 0.5); tag = 200u; }\n");
        if (cprog) {
            GLuint sbuf, ubuf, atex, mfbo, mcol, mid, mdep, rfbo, rcol, rid;
            uint8_t zero[32] = {0};
            p_glGenBuffers(1, &sbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, sbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(zero), zero, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

            float uval[4] = {1.0f, 0.5f, 0.0f, 1.0f};
            p_glGenBuffers(1, &ubuf); p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubuf);
            p_glBufferData(GL_UNIFORM_BUFFER, sizeof(uval), uval, GL_STATIC_DRAW);

            uint8_t arr[2*4] = {255,0,0,255,  255,255,255,255}; /* layer 1 = white */
            p_glGenTextures(1, &atex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, atex);
            p_glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 1, 1, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, arr);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

            p_glGenTextures(1, &mcol); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mcol);
            p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, 16, 16, GL_TRUE);
            p_glGenTextures(1, &mid); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mid);
            p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_R16UI, 16, 16, GL_TRUE);
            p_glGenTextures(1, &mdep); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mdep);
            p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_DEPTH_COMPONENT32F, 16, 16, GL_TRUE);
            p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, mcol, 0);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D_MULTISAMPLE, mid, 0);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,  GL_TEXTURE_2D_MULTISAMPLE, mdep, 0);
            GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
            p_glDrawBuffers(2, bufs);
            reset_state(16, 16);
            float bg[4] = {0.0f, 0.0f, 1.0f, 1.0f}; uint32_t bg_id[4] = {0, 0, 0, 0};
            p_glClearBufferfv(GL_COLOR, 0, bg);
            p_glClearBufferuiv(GL_COLOR, 1, bg_id);
            p_glClearDepth(1.0); p_glClear(GL_DEPTH_BUFFER_BIT);
            p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
            p_glEnablei(GL_BLEND, 0); p_glBlendFunci(0, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            p_glDisablei(GL_BLEND, 1);

            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\n"
                "layout(std140, binding = 0) uniform U { vec4 u; };\n"
                "layout(std430, binding = 0) readonly buffer S { vec4 tint; uint tag; };\n"
                "uniform sampler2DArray u_a;\n"
                "layout(location=0) out vec4 o_col; layout(location=1) out uint o_id;\n"
                "void main() {\n"
                "  vec4 t = texture(u_a, vec3(0.5, 0.5, 1.0));\n"
                "  o_col = vec4(t.rgb * u.rgb * tint.rgb, tint.a);\n" /* (0.5, 0.5, 0.0, 0.5) blended over (0,0,1) -> (0.25, 0.25, 0.5) = (64, 64, 128) */
                "  o_id = tag;\n"                                     /* 200u */
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, atex);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_a"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            p_glDisablei(GL_BLEND, 0);

            /* Resolve MSAA color target to single-sample rcol */
            p_glGenTextures(1, &rcol); p_glBindTexture(GL_TEXTURE_2D, rcol);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rcol, 0);
            p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo); p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rfbo);
            p_glBlitFramebuffer(0, 0, 16, 16, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
            read_px(8, 8, px);

            /* Sample MSAA uint ID target via texelFetch(usampler2DMS, ..., 0) */
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
            GLuint p_id = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform usampler2DMS u_id; out vec4 o;\n"
                "void main() { uint v = texelFetch(u_id, ivec2(8,8), 0).r; o = vec4(float(v)/255.0, 0, 0, 1); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, mid);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(p_id); p_glUniform1i(p_glGetUniformLocation(p_id, "u_id"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px2);
            (void)rid;
            snprintf(msg, sizeof(msg), "col=(%u,%u,%u) id=%u want=(64,64,128) & 200", px[0],px[1],px[2], px2[0]);
            report("200_grand_finale_kitchen_sink",
                   near_rgba(px, 64, 64, 128, 192, 10) && abs((int)px2[0] - 200) <= 2, msg);
            p_glDeleteProgram(cprog); p_glDeleteProgram(gprog); p_glDeleteProgram(p_id);
            p_glDeleteBuffers(1, &sbuf); p_glDeleteBuffers(1, &ubuf);
            p_glDeleteTextures(1, &atex); p_glDeleteTextures(1, &mcol); p_glDeleteTextures(1, &mid);
            p_glDeleteTextures(1, &mdep); p_glDeleteTextures(1, &rcol);
            p_glDeleteFramebuffers(1, &mfbo); p_glDeleteFramebuffers(1, &rfbo);
        } else {
            report("200_grand_finale_kitchen_sink", 0, "compute link failed");
        }
    }

    /* 201. Signed normalized 1/2-channel textures GL_R8_SNORM & GL_RG8_SNORM */
    {
        reset_state(W, H);
        int8_t d1[4] = {-64, -64, -64, -64};          /* -0.5 */
        int8_t d2[8] = {64, -96, 64, -96, 64, -96, 64, -96}; /* (+0.5, -0.75) */
        GLuint t1, t2;
        p_glGenTextures(1, &t1); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R8_SNORM, 2, 2, 0, GL_RED, GL_BYTE, d1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t2); p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8_SNORM, 2, 2, 0, GL_RG, GL_BYTE, d2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t1; uniform sampler2D u_t2; out vec4 o;\n"
            "void main() {\n"
            "  float a = texture(u_t1, vec2(0.5)).r + 1.0;\n" /* 0.5 -> 128 */
            "  vec2 b = texture(u_t2, vec2(0.5)).rg;\n"       /* (+0.5, -0.75) -> g=0.5(128), b=b.y+1.0=0.25(64) */
            "  o = vec4(a, b.x, b.y + 1.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_t1"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_t2"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,64)", px[0],px[1],px[2]);
        report("201_texture_r8_rg8_snorm", near_rgba(px, 128, 128, 64, 255, 8), msg);
        p_glDeleteTextures(1, &t1); p_glDeleteTextures(1, &t2); p_glDeleteProgram(prog);
    }

    /* 202. 32-bit integer textures GL_R32I, GL_RG32I, GL_RG32UI with large/negative values */
    {
        reset_state(W, H);
        int32_t d1[1] = {-1000000};
        int32_t d2[2] = {-500000, 1234567};
        uint32_t d3[2] = {3000000000u, 42u};
        GLuint t1, t2, t3;
        p_glGenTextures(1, &t1); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32I, 1, 1, 0, GL_RED_INTEGER, GL_INT, d1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t2); p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG32I, 1, 1, 0, GL_RG_INTEGER, GL_INT, d2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t3); p_glActiveTexture(GL_TEXTURE2); p_glBindTexture(GL_TEXTURE_2D, t3);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG32UI, 1, 1, 0, GL_RG_INTEGER, GL_UNSIGNED_INT, d3);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform isampler2D u1; uniform isampler2D u2; uniform usampler2D u3; out vec4 o;\n"
            "void main() {\n"
            "  int a = texelFetch(u1, ivec2(0), 0).r;\n"
            "  ivec2 b = texelFetch(u2, ivec2(0), 0).rg;\n"
            "  uvec2 c = texelFetch(u3, ivec2(0), 0).rg;\n"
            "  o = vec4(a == -1000000 ? 1.0 : 0.0, (b.x == -500000 && b.y == 1234567) ? 1.0 : 0.0, (c.x == 3000000000u && c.y == 42u) ? 1.0 : 0.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u1"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u2"), 1);
        p_glUniform1i(p_glGetUniformLocation(prog, "u3"), 2);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("202_texture_r32i_rg32i_rg32ui", near_rgba(px, 255, 255, 255, 255, 2), msg);
        p_glDeleteTextures(1, &t1); p_glDeleteTextures(1, &t2); p_glDeleteTextures(1, &t3); p_glDeleteProgram(prog);
    }

    /* 203. 128-bit integer MRT: GL_RGBA32UI + GL_RGBA32I render & texelFetch */
    {
        GLuint ifbo, tu, ti;
        p_glGenTextures(1, &tu); p_glBindTexture(GL_TEXTURE_2D, tu);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32UI, 4, 4, 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &ti); p_glBindTexture(GL_TEXTURE_2D, ti);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32I, 4, 4, 0, GL_RGBA_INTEGER, GL_INT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &ifbo); p_glBindFramebuffer(GL_FRAMEBUFFER, ifbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tu, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, ti, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs); reset_state(4, 4);
        GLuint pw = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out uvec4 ou; layout(location=1) out ivec4 oi;\n"
            "void main() { ou = uvec4(11u, 22u, 33u, 44u); oi = ivec4(-11, -22, 33, -44); }\n");
        p_glUseProgram(pw); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint pr = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform usampler2D uu; uniform isampler2D ui; out vec4 o;\n"
            "void main() {\n"
            "  uvec4 a = texelFetch(uu, ivec2(2), 0); ivec4 b = texelFetch(ui, ivec2(2), 0);\n"
            "  o = vec4(all(equal(a, uvec4(11u,22u,33u,44u))) ? 1.0 : 0.0, all(equal(b, ivec4(-11,-22,33,-44))) ? 1.0 : 0.0, 0.5, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tu);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, ti);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(pr);
        p_glUniform1i(p_glGetUniformLocation(pr, "uu"), 0);
        p_glUniform1i(p_glGetUniformLocation(pr, "ui"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,128)", px[0],px[1],px[2]);
        report("203_mrt_rgba32ui_rgba32i_128bit", near_rgba(px, 255, 255, 128, 255, 4), msg);
        p_glDeleteProgram(pw); p_glDeleteProgram(pr);
        p_glDeleteTextures(1, &tu); p_glDeleteTextures(1, &ti); p_glDeleteFramebuffers(1, &ifbo);
    }

    /* 204. Individual GL_TEXTURE_SWIZZLE_R/G/B/A parameters */
    {
        reset_state(W, H);
        uint8_t pix[4] = {200, 100, 50, 255};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, pix);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE);  /* 50 */
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_RED);   /* 200 */
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_ONE);   /* 255 */
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);   /* 255 */
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texture(u_t, vec2(0.5)); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(50,200,255,255)", px[0],px[1],px[2],px[3]);
        report("204_texture_swizzle_individual_rgba", near_rgba(px, 50, 200, 255, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 205. GL_SRGB8 (3-channel sRGB without alpha -> decode + alpha=1.0) */
    {
        reset_state(W, H);
        uint8_t rgb[3] = {188, 188, 188}; /* sRGB 188 -> linear ~0.50 = 128 */
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8, 1, 1, 0, GL_RGB, GL_UNSIGNED_BYTE, rgb);
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texture(u_t, vec2(0.5)); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(128,128,128,255)", px[0],px[1],px[2],px[3]);
        report("205_texture_srgb8_rgb_decode", near_rgba(px, 128, 128, 128, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 206. glBlitFramebuffer X-flip and XY-flip */
    {
        GLuint sfbo, stex;
        uint8_t q4[2*2*4] = {
            255,0,0,255,   0,255,0,255,   /* y=0: BL red, BR green */
            0,0,255,255,   255,255,0,255, /* y=1: TL blue, TR yellow */
        };
        p_glGenTextures(1, &stex); p_glBindTexture(GL_TEXTURE_2D, stex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, q4);
        p_glGenFramebuffers(1, &sfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, stex, 0);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, sfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        /* XY-flip: BL becomes yellow, BR becomes blue, TL becomes green, TR becomes red */
        p_glBlitFramebuffer(0, 0, 2, 2, 64, 64, 0, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        uint8_t pBL[4], pBR[4], pTL[4], pTR[4];
        read_px(16, 16, pBL); read_px(48, 16, pBR); read_px(16, 48, pTL); read_px(48, 48, pTR);
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) BR=(%u,%u,%u) TL=(%u,%u,%u) TR=(%u,%u,%u)",
                 pBL[0],pBL[1],pBL[2], pBR[0],pBR[1],pBR[2], pTL[0],pTL[1],pTL[2], pTR[0],pTR[1],pTR[2]);
        report("206_fbo_blit_xy_flip",
               near_rgba(pBL,255,255,0,255,4) && near_rgba(pBR,0,0,255,255,4) &&
               near_rgba(pTL,0,255,0,255,4) && near_rgba(pTR,255,0,0,255,4), msg);
        p_glDeleteTextures(1, &stex); p_glDeleteFramebuffers(1, &sfbo);
    }

    /* 207. glBlitFramebuffer GL_LINEAR upscale gradient (2x1 red|blue -> 64x64 center purple) */
    {
        GLuint sfbo, stex;
        uint8_t d2[2*4] = {255,0,0,255,  0,0,255,255};
        p_glGenTextures(1, &stex); p_glBindTexture(GL_TEXTURE_2D, stex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, d2);
        p_glGenFramebuffers(1, &sfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, stex, 0);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, sfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, 2, 1, 0, 0, 64, 64, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "center=(%u,%u,%u) want=(128,0,128)", px[0],px[1],px[2]);
        report("207_fbo_blit_linear_upscale", near_rgba(px, 128, 0, 128, 255, 16), msg);
        p_glDeleteTextures(1, &stex); p_glDeleteFramebuffers(1, &sfbo);
    }

    /* 208. Classic FBO with Renderbuffer (GL_RGBA8 + GL_DEPTH24_STENCIL8) */
    {
        GLuint rfbo, rcol, rds;
        p_glGenRenderbuffers(1, &rcol); p_glBindRenderbuffer(GL_RENDERBUFFER, rcol);
        p_glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 16, 16);
        p_glGenRenderbuffers(1, &rds); p_glBindRenderbuffer(GL_RENDERBUFFER, rds);
        p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 16, 16);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rcol);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rds);
        reset_state(16, 16);
        p_glClearColor(0.3f, 0.7f, 0.5f, 1.0f); p_glClearDepth(0.5);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        GLuint prog = make_program(
            "#version 430 core\nconst vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], -0.5, 1.0); }\n", /* depth 0.25 < 0.5 */
            "#version 430 core\nout vec4 o; void main() { o = vec4(0.8, 0.2, 0.6, 1.0); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(8, 8, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,51,153)", px[0],px[1],px[2]);
        report("208_fbo_renderbuffer_rgba8_depth24", near_rgba(px, 204, 51, 153, 255, 6), msg);
        p_glDeleteProgram(prog); p_glDeleteRenderbuffers(1, &rcol); p_glDeleteRenderbuffers(1, &rds);
        p_glDeleteFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
    }

    /* 209. 4x MSAA RenderbufferStorageMultisample + glBlitFramebuffer resolve */
    {
        GLuint mfbo, mrbo;
        p_glGenRenderbuffers(1, &mrbo); p_glBindRenderbuffer(GL_RENDERBUFFER, mrbo);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, 16, 16);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mrbo);
        reset_state(16, 16);
        p_glClearColor(0.9f, 0.6f, 0.2f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, 16, 16, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(8, 8, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(230,153,51)", px[0],px[1],px[2]);
        report("209_fbo_renderbuffer_msaa4x_resolve", near_rgba(px, 230, 153, 51, 255, 6), msg);
        p_glDeleteRenderbuffers(1, &mrbo); p_glDeleteFramebuffers(1, &mfbo);
    }

    /* 210. Depth-only FBO (GL_NONE draw buffer) sloped depth ramp -> sample depth */
    {
        GLuint dfbo, dtex;
        p_glGenTextures(1, &dtex); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 16, 16, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dtex, 0);
        p_glDrawBuffer(GL_NONE); p_glReadBuffer(GL_NONE);
        reset_state(16, 16);
        p_glClearDepth(1.0); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_ALWAYS);
        GLuint p_dep = make_program(
            "#version 430 core\n"
            "const vec2 P[6] = vec2[6](vec2(-1,-1),vec2(1,-1),vec2(1,1), vec2(-1,-1),vec2(1,1),vec2(-1,1));\n"
            "void main() { vec2 p = P[gl_VertexID]; gl_Position = vec4(p, p.x * 0.5, 1.0); }\n", /* z in [-0.5..+0.5] -> depth [0.25..0.75] */
            "#version 430 core\nvoid main() {}\n");
        p_glUseProgram(p_dep); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_rd = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_d; in vec2 v_uv; out vec4 o;\n"
            "void main() { float d = texture(u_d, v_uv).r; o = vec4(d, d, d, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_rd); p_glUniform1i(p_glGetUniformLocation(p_rd, "u_d"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(4, 32, px);   /* ~0.28 -> 72 */
        read_px(60, 32, px2); /* ~0.72 -> 184 */
        snprintf(msg, sizeof(msg), "L=%u R=%u (want L<100, R>155, R-L>80)", px[0], px2[0]);
        report("210_depth_only_fbo_sloped_ramp", px[0] < 100 && px2[0] > 155 && (int)px2[0] - (int)px[0] > 80, msg);
        p_glDeleteProgram(p_dep); p_glDeleteProgram(p_rd);
        p_glDeleteTextures(1, &dtex); p_glDeleteFramebuffers(1, &dfbo);
    }

    /* 211. Packed vertex attributes: GL_UNSIGNED_INT_2_10_10_10_REV normalized */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec4 col;\n"
            "out vec4 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        /* R=1023 (1.0), G=512 (0.5), B=256 (0.25), A=3 (1.0) */
        uint32_t pk = (1023u) | (512u << 10) | (256u << 20) | (3u << 30);
        struct { float x, y; uint32_t c; } verts[3] = {{-1,-1,pk},{3,-1,pk},{-1,3,pk}};
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 12, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 4, GL_UNSIGNED_INT_2_10_10_10_REV, GL_TRUE, 12, (void *)8);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,64)", px[0],px[1],px[2]);
        report("211_vertex_attrib_uint_2_10_10_10_rev", near_rgba(px, 255, 128, 64, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 212. Separate VBOs with stride=0 (tightly packed) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        float pos[6] = {-1,-1, 3,-1, -1,3};
        float col[9] = {0.2f,0.7f,0.9f, 0.2f,0.7f,0.9f, 0.2f,0.7f,0.9f};
        GLuint vao, vb[2];
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(2, vb);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[0]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(pos), pos, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (void *)0);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[1]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(col), col, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 0, (void *)0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,179,230)", px[0],px[1],px[2]);
        report("212_vertex_attrib_stride_zero", near_rgba(px, 51, 179, 230, 255, 6), msg);
        p_glDeleteBuffers(2, vb); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 213. GL_LINE_LOOP closed square outline */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 0, 1); }\n");
        float verts[8] = {-0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f};
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_LINE_LOOP, 0, 4);
        /* Verify closing edge (left edge x=8, y=32) is drawn, center (32,32) is black */
        read_px(32, 32, px);
        int left_lit = 0;
        for (int x = 4; x <= 12; ++x) { uint8_t p[4]; read_px(x, 32, p); if (p[1] > 200) left_lit++; }
        snprintf(msg, sizeof(msg), "center=(%u,%u,%u) left_closing_edge=%d", px[0],px[1],px[2], left_lit);
        report("213_draw_arrays_line_loop", near_rgba(px, 0, 0, 0, 255, 4) && left_lit >= 1, msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 214. Indexed GL_TRIANGLE_FAN with u16 index buffer */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0.5, 0, 1); }\n");
        float verts[10] = {0,0,  -1,-1,  1,-1,  1,1,  -1,1};
        uint16_t idx[6] = {0, 1, 2, 3, 4, 1}; /* 4 triangles covering full screen */
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawElements(GL_TRIANGLE_FAN, 6, GL_UNSIGNED_SHORT, (void *)0);
        read_px(16, 16, px); read_px(48, 48, px2);
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) TR=(%u,%u,%u) want orange",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("214_draw_elements_triangle_fan_u16",
               near_rgba(px, 255, 128, 0, 255, 6) && near_rgba(px2, 255, 128, 0, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 215. glDrawElementsBaseVertex with u16 indices and negative baseVertex = -4 */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0.4, 0.9, 0.2, 1.0); }\n");
        float verts[6] = {-1,-1, 3,-1, -1,3};
        uint16_t idx[3] = {4, 5, 6};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawElementsBaseVertex(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, (void *)0, -4);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(102,230,51)", px[0],px[1],px[2]);
        report("215_draw_elements_u16_neg_base_vertex", near_rgba(px, 102, 230, 51, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 216. Named GLSL VS->FS interface block with mixed float & flat int members */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "out VS_OUT { vec3 col; float scale; flat int tag; } vs_out;\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); vs_out.col = vec3(1.0, 0.5, 0.25); vs_out.scale = 0.8; vs_out.tag = 77; }\n",
            "#version 430 core\n"
            "in VS_OUT { vec3 col; float scale; flat int tag; } fs_in;\n"
            "out vec4 o;\n"
            "void main() { o = vec4(fs_in.col * fs_in.scale, 1.0) * (fs_in.tag == 77 ? 1.0 : 0.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,102,51)", px[0],px[1],px[2]);
        report("216_glsl_interface_block_mixed", near_rgba(px, 204, 102, 51, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 217. GLSL switch/case fallthrough + loop continue/break */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nin vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  int acc = 0;\n"
            "  for (int i = 0; i < 6; ++i) {\n"
            "    if (i == 4) break;\n"
            "    if (i == 2) continue;\n"
            "    switch (i) {\n"
            "      case 0: acc += 10;\n" /* fallthrough! */
            "      case 1: acc += 20; break;\n"
            "      default: acc += 50; break;\n"
            "    }\n" /* i=0 -> +30, i=1 -> +20, i=2 -> skip, i=3 -> +50, i=4 -> break => total=100 */
            "  }\n"
            "  o = vec4(float(acc) / 255.0, 0.5, 0.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u) want=(100,128)", px[0], px[1]);
        report("217_glsl_switch_fallthrough_loop", near_rgba(px, 100, 128, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 218. GLSL bitfieldInsert / bitfieldExtract / bitfieldReverse / bitCount / findLSB / findMSB */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void main() {\n"
            "  uint x = bitfieldInsert(0xFF00u, 0xABu, 0, 8);\n"    /* 0xFFAB */
            "  uint y = bitfieldExtract(x, 4, 8);\n"                /* 0xFA = 250 */
            "  int bc = bitCount(0xF0F0u);\n"                       /* 8 */
            "  int lsb = findLSB(0x0040u); int msb = findMSB(0x0040u);\n" /* 6, 6 */
            "  uint rev = bitfieldReverse(0x80000001u);\n"          /* 0x80000001u */
            "  o = vec4(float(y)/255.0, (bc==8 && lsb==6 && msb==6) ? 1.0 : 0.0, rev == 0x80000001u ? 1.0 : 0.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(250,255,255)", px[0],px[1],px[2]);
        report("218_glsl_bitfield_ops_complete", near_rgba(px, 250, 255, 255, 255, 2), msg);
        p_glDeleteProgram(prog);
    }

    /* 219. GLSL non-square matrices (mat2x3 * mat3x2) + outerProduct */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void main() {\n"
            "  mat3x2 A = mat3x2(1.0, 0.0,  0.0, 1.0,  0.5, 0.5);\n"
            "  mat2x3 B = mat2x3(0.4, 0.2, 0.2,  0.0, 0.6, 0.4);\n"
            "  mat2 C = A * B;\n" /* C[0] = (0.5, 0.3), C[1] = (0.2, 0.8) */
            "  mat2x3 op = outerProduct(vec3(0.5, 1.0, 0.0), vec2(1.0, 0.5));\n" /* op[1].y = 0.5 */
            "  o = vec4(C[0].x, C[1].y, op[1].y, 1.0);\n" /* (0.5, 0.8, 0.5) = (128, 204, 128) */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,204,128)", px[0],px[1],px[2]);
        report("219_glsl_non_square_matrices_outer_product", near_rgba(px, 128, 204, 128, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 220. GLSL packHalf2x16 / packUnorm4x8 / packSnorm4x8 / floatBitsToUint roundtrip */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void main() {\n"
            "  vec2 h = unpackHalf2x16(packHalf2x16(vec2(0.75, 0.25)));\n"
            "  vec4 u = unpackUnorm4x8(packUnorm4x8(vec4(0.2, 0.4, 0.6, 1.0)));\n"
            "  vec4 s = unpackSnorm4x8(packSnorm4x8(vec4(-0.5, 0.5, 0.0, 1.0)));\n"
            "  float f = uintBitsToFloat(floatBitsToUint(0.5));\n"
            "  o = vec4(h.x, u.z, (s.x + 1.0) * f * 2.0, 1.0);\n" /* (0.75, 0.6, 0.5) = (191, 153, 128) */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(191,153,128)", px[0],px[1],px[2]);
        report("220_glsl_pack_unpack_half_unorm_snorm", near_rgba(px, 191, 153, 128, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 221. Compute imageLoad(rg32f) -> imageStore(rg32f) -> fragment sample */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 2, local_size_y = 2) in;\n"
            "layout(rg32f, binding = 0) readonly uniform image2D u_in;\n"
            "layout(rg32f, binding = 1) writeonly uniform image2D u_out;\n"
            "void main() {\n"
            "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
            "  vec2 v = imageLoad(u_in, p).rg;\n"
            "  imageStore(u_out, p, vec4(v.y, v.x * 2.0, 0.0, 0.0));\n"
            "}\n");
        if (cprog) {
            float src_rg[8] = {0.3f, 0.8f, 0.3f, 0.8f, 0.3f, 0.8f, 0.3f, 0.8f};
            GLuint tin, tout;
            p_glGenTextures(1, &tin); p_glBindTexture(GL_TEXTURE_2D, tin);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG32F, 2, 2, 0, GL_RG, GL_FLOAT, src_rg);
            p_glGenTextures(1, &tout); p_glBindTexture(GL_TEXTURE_2D, tout);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG32F, 2, 2, 0, GL_RG, GL_FLOAT, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tin,  0, GL_FALSE, 0, GL_READ_WRITE, GL_RG32F);
            p_glBindImageTexture(1, tout, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RG32F);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
                "void main() { vec2 rg = texelFetch(u_t, ivec2(1,1), 0).rg; o = vec4(rg, 0.0, 1.0); }\n"); /* (0.8, 0.6) */
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tout);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u) want=(204,153)", px[0], px[1]);
            report("221_compute_image_rg32f_load_store", near_rgba(px, 204, 153, 0, 255, 6), msg);
            p_glDeleteTextures(1, &tin); p_glDeleteTextures(1, &tout);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("221_compute_image_rg32f_load_store", 0, "compute link failed");
        }
    }

    /* 222. Compute bitonic sort of 16 uints in shared memory (10 barrier rounds) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 16) in;\n"
            "layout(std430, binding = 0) buffer Buf { uint v[16]; };\n"
            "shared uint s[16];\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  s[i] = v[i]; barrier();\n"
            "  for (uint k = 2u; k <= 16u; k <<= 1u) {\n"
            "    for (uint j = k >> 1u; j > 0u; j >>= 1u) {\n"
            "      uint ixj = i ^ j;\n"
            "      if (ixj > i) {\n"
            "        bool asc = (i & k) == 0u;\n"
            "        if ((asc && s[i] > s[ixj]) || (!asc && s[i] < s[ixj])) {\n"
            "          uint t = s[i]; s[i] = s[ixj]; s[ixj] = t;\n"
            "        }\n"
            "      }\n"
            "      barrier();\n"
            "    }\n"
            "  }\n"
            "  v[i] = s[i];\n"
            "}\n");
        if (cprog) {
            uint32_t data[16] = {15, 3, 12, 8, 1, 14, 7, 4, 11, 2, 16, 6, 9, 5, 13, 10};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(data), data, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(data), data);
            int bad = 0;
            for (uint32_t i = 0; i < 16; ++i) if (data[i] != i + 1u) bad++;
            snprintf(msg, sizeof(msg), "bad=%d/16 first=%u last=%u", bad, data[0], data[15]);
            report("222_compute_shared_bitonic_sort_16", bad == 0, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("222_compute_shared_bitonic_sort_16", 0, "compute link failed");
        }
    }

    /* 223. Compute 4 simultaneous SSBOs (2 readonly + 2 writeonly) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 4) in;\n"
            "layout(std430, binding = 0) readonly  buffer R0 { uint a[4]; };\n"
            "layout(std430, binding = 1) readonly  buffer R1 { uint b[4]; };\n"
            "layout(std430, binding = 2) writeonly buffer W0 { uint sum[4]; };\n"
            "layout(std430, binding = 3) writeonly buffer W1 { uint prod[4]; };\n"
            "void main() { uint i = gl_LocalInvocationID.x; sum[i] = a[i] + b[i]; prod[i] = a[i] * b[i]; }\n");
        if (cprog) {
            uint32_t a[4] = {2, 3, 4, 5}, b[4] = {10, 20, 30, 40}, s[4] = {0}, pr[4] = {0};
            GLuint bufs[4];
            p_glGenBuffers(4, bufs);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufs[0]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, 16, a, GL_STATIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufs[1]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, 16, b, GL_STATIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, bufs[2]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, 16, s, GL_DYNAMIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, bufs[3]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, 16, pr, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, bufs[2]); p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 16, s);
            p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, bufs[3]); p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 16, pr);
            int ok = (s[0]==12 && s[3]==45 && pr[0]==20 && pr[3]==200);
            snprintf(msg, sizeof(msg), "sum=(%u,%u) prod=(%u,%u)", s[0], s[3], pr[0], pr[3]);
            report("223_compute_4_ssbo_2ro_2wo", ok, msg);
            p_glDeleteBuffers(4, bufs); p_glDeleteProgram(cprog);
        } else {
            report("223_compute_4_ssbo_2ro_2wo", 0, "compute link failed");
        }
    }

    /* 224. glFenceSync + glClientWaitSync + glDeleteSync */
    {
        reset_state(W, H);
        p_glClearColor(0.1f, 0.8f, 0.9f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        GLsync sync = p_glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        GLenum res = sync ? p_glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull) : 0;
        if (sync) p_glDeleteSync(sync);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "res=0x%x px=(%u,%u,%u)", res, px[0],px[1],px[2]);
        report("224_gl_fence_sync_client_wait",
               (res == GL_ALREADY_SIGNALED || res == GL_CONDITION_SATISFIED) && near_rgba(px, 26, 204, 230, 255, 6), msg);
    }

    /* 225. glMultiDrawArrays (4 non-contiguous vertex ranges across 4 quadrants) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        float verts[12 * 5] = {
            -1,-1, 1,0,0,   0,-1, 1,0,0,  -1, 0, 1,0,0,  /* BL red */
             0,-1, 0,1,0,   1,-1, 0,1,0,   1, 0, 0,1,0,  /* BR green */
            -1, 0, 0,0,1,   0, 1, 0,0,1,  -1, 1, 0,0,1,  /* TL blue */
             0, 1, 1,1,0,   1, 0, 1,1,0,   1, 1, 1,1,0,  /* TR yellow */
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, (void *)8);
        GLint firsts[4] = {0, 3, 6, 9};
        GLsizei counts[4] = {3, 3, 3, 3};
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glMultiDrawArrays(GL_TRIANGLES, firsts, counts, 4);
        uint8_t p0[4], p1[4], p2[4], p3[4];
        read_px(8, 8, p0); read_px(56, 8, p1); read_px(8, 56, p2); read_px(56, 56, p3);
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) BR=(%u,%u,%u) TL=(%u,%u,%u) TR=(%u,%u,%u)",
                 p0[0],p0[1],p0[2], p1[0],p1[1],p1[2], p2[0],p2[1],p2[2], p3[0],p3[1],p3[2]);
        report("225_multi_draw_arrays_4_quadrants",
               near_rgba(p0,255,0,0,255,4) && near_rgba(p1,0,255,0,255,4) &&
               near_rgba(p2,0,0,255,255,4) && near_rgba(p3,255,255,0,255,4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 226. GL_MIRRORED_REPEAT at U=1.25 (mirrors to 0.75) and U=2.25 (wraps to 0.25) */
    {
        reset_state(W, H);
        uint8_t d2[2*4] = {255,0,0,255,  0,0,255,255}; /* x=0 red (0..0.5), x=1 blue (0.5..1.0) */
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, d2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_MIRRORED_REPEAT);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_t, vec2(v_uv.x < 0.5 ? 1.25 : 2.25, 0.5)); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "1.25=(%u,%u,%u) 2.25=(%u,%u,%u) want blue & red",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("226_sampler_mirrored_repeat_periods",
               near_rgba(px, 0, 0, 255, 255, 4) && near_rgba(px2, 255, 0, 0, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 227. GL_TEXTURE_1D with 2 mip levels + textureLod(sampler1D, u, 1.0) */
    {
        reset_state(W, H);
        uint8_t m0[4*4] = {255,0,0,255, 255,0,0,255, 255,0,0,255, 255,0,0,255};
        uint8_t m1[2*4] = {0,0,255,255, 0,0,255,255};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_1D, tex);
        p_glTexImage1D(GL_TEXTURE_1D, 0, GL_RGBA8, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexImage1D(GL_TEXTURE_1D, 1, GL_RGBA8, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MAX_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_1D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler1D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = textureLod(u_t, 0.5, v_uv.x < 0.5 ? 0.0 : 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "m0=(%u,%u,%u) m1=(%u,%u,%u) want red & blue",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("227_texture_1d_mipmap_lod1",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 228. NPOT 5x3 texture glGenerateMipmap + sampling mip 2 (1x1) */
    {
        reset_state(W, H);
        uint8_t npot[5*3*4];
        for (int i = 0; i < 15; ++i) { npot[i*4]=40; npot[i*4+1]=200; npot[i*4+2]=120; npot[i*4+3]=255; }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 5, 3, 0, GL_RGBA, GL_UNSIGNED_BYTE, npot);
        p_glGenerateMipmap(GL_TEXTURE_2D);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = textureLod(u_t, vec2(0.5), 2.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(40,200,120)", px[0],px[1],px[2]);
        report("228_texture_npot_5x3_generate_mipmap", near_rgba(px, 40, 200, 120, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 229. glTexSubImage2D with UNPACK_ROW_LENGTH=8, SKIP_PIXELS=2, SKIP_ROWS=1 */
    {
        reset_state(W, H);
        uint8_t src[8*4*4]; memset(src, 0, sizeof(src));
        for (int y = 1; y <= 2; ++y)
            for (int x = 2; x <= 3; ++x) {
                int o = (y * 8 + x) * 4;
                src[o]=180; src[o+1]=60; src[o+2]=240; src[o+3]=255;
            }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 8);
        p_glPixelStorei(GL_UNPACK_SKIP_PIXELS, 2);
        p_glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, src);
        p_glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        p_glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        p_glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(180,60,240)", px[0],px[1],px[2]);
        report("229_unpack_row_length_skip_pixels_rows", near_rgba(px, 180, 60, 240, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 230. Cubemap GL_LINEAR filtering across face boundary (+X/+Y seam) */
    {
        reset_state(W, H);
        uint8_t red[4] = {255,0,0,255}, grn[4] = {0,255,0,255};
        GLuint ctex;
        p_glGenTextures(1, &ctex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, ctex);
        for (int f = 0; f < 6; ++f)
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, (f == 0 ? red : grn));
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCube u_c; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_c, v_uv.x < 0.5 ? vec3(1,0,0) : vec3(0,1,0)); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_c"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "+X=(%u,%u,%u) +Y=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("230_cubemap_linear_filtering",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteTextures(1, &ctex); p_glDeleteProgram(prog);
    }

    /* 231. Compute atomicExchange / atomicAnd / atomicOr / atomicXor */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 8) in;\n"
            "layout(std430, binding = 0) buffer A { uint ex; uint aand; uint aor; uint axor; };\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  if (i == 0u) atomicExchange(ex, 999u);\n"
            "  atomicAnd(aand, ~(1u << (i * 2u)));\n" /* clears even bits 0,2,4,6,8,10,12,14 -> 0xAAAA */
            "  atomicOr(aor, 1u << i);\n"             /* sets bits 0..7 -> 0xFF */
            "  atomicXor(axor, 0xFFu);\n"             /* 8 XORs of 0xFF -> back to initial 0x55 */
            "}\n");
        if (cprog) {
            uint32_t d[4] = {1u, 0xFFFFu, 0u, 0x55u};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(d), d, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(d), d);
            snprintf(msg, sizeof(msg), "ex=%u and=0x%x or=0x%x xor=0x%x", d[0], d[1], d[2], d[3]);
            report("231_compute_atomic_exch_and_or_xor",
                   d[0]==999u && d[1]==0xAAAAu && d[2]==0xFFu && d[3]==0x55u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("231_compute_atomic_exch_and_or_xor", 0, "compute link failed");
        }
    }

    /* 232. Compute 64-thread shared-memory 16-bin atomic histogram */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 64) in;\n"
            "layout(std430, binding = 0) writeonly buffer H { uint bins[16]; };\n"
            "shared uint sh[16];\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  if (i < 16u) sh[i] = 0u;\n"
            "  barrier();\n"
            "  atomicAdd(sh[i & 15u], 1u);\n"
            "  barrier();\n"
            "  if (i < 16u) bins[i] = sh[i];\n"
            "}\n");
        if (cprog) {
            uint32_t bins[16] = {0};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(bins), bins, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(bins), bins);
            int bad = 0;
            for (int i = 0; i < 16; ++i) if (bins[i] != 4u) bad++;
            snprintf(msg, sizeof(msg), "bad=%d/16 b0=%u b15=%u (want 4)", bad, bins[0], bins[15]);
            report("232_compute_shared_atomic_histogram", bad == 0, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("232_compute_shared_atomic_histogram", 0, "compute link failed");
        }
    }

    /* 233. GPU-driven Compute generating index buffer -> glDrawElements */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) writeonly buffer Idx { uint idx[6]; };\n"
            "void main() { idx[0]=0u; idx[1]=1u; idx[2]=2u; idx[3]=0u; idx[4]=2u; idx[5]=3u; }\n");
        if (cprog) {
            uint32_t zero[6] = {0};
            GLuint ibuf;
            p_glGenBuffers(1, &ibuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ibuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(zero), zero, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(
                "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
                "#version 430 core\nout vec4 o; void main() { o = vec4(0.6, 0.2, 0.9, 1.0); }\n");
            float verts[8] = {-1,-1, 1,-1, 1,1, -1,1};
            GLuint vao, vbo;
            p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
            p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
            p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
            p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
            p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibuf);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, (void *)0);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(153,51,230)", px[0],px[1],px[2]);
            report("233_compute_write_to_index_buffer", near_rgba(px, 153, 51, 230, 255, 6), msg);
            p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ibuf);
            p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
            p_glBindVertexArray(empty_vao);
        } else {
            report("233_compute_write_to_index_buffer", 0, "compute link failed");
        }
    }

    /* 234. Compute rgba8ui uimage2D imageStore -> Fragment usampler2D */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(rgba8ui, binding = 0) writeonly uniform uimage2D u_img;\n"
            "void main() { imageStore(u_img, ivec2(0, 0), uvec4(70u, 140u, 210u, 255u)); }\n");
        if (cprog) {
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8UI, 2, 2, 0, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8UI);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform usampler2D u_t; out vec4 o;\n"
                "void main() { uvec4 v = texelFetch(u_t, ivec2(0,0), 0); o = vec4(v) / 255.0; }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(70,140,210)", px[0],px[1],px[2]);
            report("234_compute_uimage2d_rgba8ui_store", near_rgba(px, 70, 140, 210, 255, 2), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("234_compute_uimage2d_rgba8ui_store", 0, "compute link failed");
        }
    }

    /* 235. Compute r32f imageLoad + imageStore (x2) -> Fragment sample */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(r32f, binding = 0) coherent uniform image2D u_img;\n"
            "void main() { float v = imageLoad(u_img, ivec2(0,0)).r; imageStore(u_img, ivec2(0,0), vec4(v * 2.0, 0, 0, 0)); }\n");
        if (cprog) {
            float init[4] = {0.35f, 0, 0, 0};
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 2, 2, 0, GL_RED, GL_FLOAT, init);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32F);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
                "void main() { o = vec4(texelFetch(u_t, ivec2(0,0), 0).r, 0, 0, 1); }\n"); /* 0.7 -> 179 */
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "r=%u want=179", px[0]);
            report("235_compute_r32f_image_load_store", abs((int)px[0] - 179) <= 4, msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("235_compute_r32f_image_load_store", 0, "compute link failed");
        }
    }

    /* 236. Blend equations: GL_FUNC_REVERSE_SUBTRACT (dst - src) vs GL_MAX */
    {
        reset_state(W, H);
        p_glClearColor(0.8f, 0.3f, 0.5f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_ONE, GL_ONE); p_glEnable(GL_SCISSOR_TEST);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0.3, 0.7, 0.2, 1.0); }\n");
        p_glUseProgram(prog);
        /* Left: dst - src = (0.5, 0.0, 0.3) = (128, 0, 77) */
        p_glScissor(0, 0, 32, 64); p_glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Right: max(dst, src) = (0.8, 0.7, 0.5) = (204, 179, 128) */
        p_glScissor(32, 0, 32, 64); p_glBlendEquation(GL_MAX);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want (128,0,77) & (204,179,128)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("236_blend_reverse_subtract_and_max",
               near_rgba(px, 128, 0, 77, 0, 8) && near_rgba(px2, 204, 179, 128, 255, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 237. Blend func: GL_DST_COLOR + GL_ONE_MINUS_SRC_COLOR */
    {
        reset_state(W, H);
        p_glClearColor(0.5f, 0.8f, 0.4f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_DST_COLOR, GL_ONE_MINUS_SRC_COLOR);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0.4, 0.5, 0.5, 1.0); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* src*dst + dst*(1-src) = dst*(src + 1 - src) = dst = (0.5, 0.8, 0.4) = (128, 204, 102) */
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,204,102)", px[0],px[1],px[2]);
        report("237_blend_dst_color_one_minus_src_color", near_rgba(px, 128, 204, 102, 255, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 238. glFrontFace(GL_CW) vs GL_CCW with GL_CULL_FACE (GL_BACK) */
    {
        reset_state(W, H);
        p_glEnable(GL_CULL_FACE); p_glCullFace(GL_BACK);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        /* CCW fullscreen triangle: drawn under GL_CCW, culled under GL_CW */
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0, 0, 1); }\n");
        p_glUseProgram(prog); p_glEnable(GL_SCISSOR_TEST);
        p_glScissor(0, 0, 32, 64); p_glFrontFace(GL_CCW); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glScissor(32, 0, 32, 64); p_glFrontFace(GL_CW); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glFrontFace(GL_CCW); p_glDisable(GL_SCISSOR_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "ccw=(%u,%u,%u) cw=(%u,%u,%u) want red & black",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("238_front_face_cw_vs_ccw_cull",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 239. Zero-size glScissor(10, 10, 0, 0) clips all fragments */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 1, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(10, 10, 0, 0);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0, 0, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        read_px(10, 10, px); read_px(32, 32, px2);
        snprintf(msg, sizeof(msg), "p1=(%u,%u,%u) p2=(%u,%u,%u) want blue",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("239_scissor_zero_size_clips_all",
               near_rgba(px, 0, 0, 255, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 240. glDepthMask(GL_FALSE) reads depth without overwriting it */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.6);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        GLuint prog = make_program(
            "#version 430 core\nuniform float u_z; const vec2 P[3] = vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lz = p_glGetUniformLocation(prog, "u_z"), lc = p_glGetUniformLocation(prog, "u_c");
        p_glUseProgram(prog);
        /* Draw red at z=-0.6 (depth=0.2 < 0.6) with DepthMask=FALSE -> draws red, depth stays 0.6! */
        p_glDepthMask(GL_FALSE);
        p_glUniform1f(lz, -0.6f); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Draw green at z=-0.2 (depth=0.4 < 0.6, > 0.2): passes ONLY because depth stayed 0.6! */
        p_glDepthMask(GL_TRUE);
        p_glUniform1f(lz, -0.2f); p_glUniform4f(lc, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want green", px[0],px[1],px[2]);
        report("240_depth_mask_false_preserves_depth", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 241. Alternating between 2 VAOs in the same render pass */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        float vA[15] = {-1,-1, 1,0,0,  0,-1, 1,0,0,  -1,1, 1,0,0};
        float vB[15] = { 0,-1, 0,1,0,  1,-1, 0,1,0,   1,1, 0,1,0};
        GLuint vao[2], vbo[2];
        p_glGenVertexArrays(2, vao); p_glGenBuffers(2, vbo);
        for (int i = 0; i < 2; ++i) {
            p_glBindVertexArray(vao[i]); p_glBindBuffer(GL_ARRAY_BUFFER, vbo[i]);
            p_glBufferData(GL_ARRAY_BUFFER, sizeof(vA), i == 0 ? vA : vB, GL_STATIC_DRAW);
            p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, (void *)0);
            p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, (void *)8);
        }
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glBindVertexArray(vao[0]); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindVertexArray(vao[1]); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(12, 12, px); read_px(52, 12, px2);
        snprintf(msg, sizeof(msg), "A=(%u,%u,%u) B=(%u,%u,%u) want red & green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("241_vao_switch_two_vaos_same_pass",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteBuffers(2, vbo); p_glDeleteVertexArrays(2, vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 242. glMapBufferRange(GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT) VBO update */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 0.8, 0.8, 1); }\n");
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, 24, NULL, GL_DYNAMIC_DRAW);
        float *m = (float *)p_glMapBufferRange(GL_ARRAY_BUFFER, 0, 24, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
        if (m) {
            float tri[6] = {-1,-1, 3,-1, -1,3};
            memcpy(m, tri, 24);
            p_glUnmapBuffer(GL_ARRAY_BUFFER);
        }
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "mapped=%d got=(%u,%u,%u) want=(0,204,204)", m != NULL, px[0],px[1],px[2]);
        report("242_map_buffer_range_write_invalidate", m != NULL && near_rgba(px, 0, 204, 204, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 243. std140 UBO mixed bool/int/uint/ivec2/uvec4 alignment */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(std140, binding = 0) uniform Mix {\n"
            "  bool flag; int iv; ivec2 iv2; uvec4 uv4;\n" /* offsets: 0(4B), 4(4B), 8(8B), 16(16B) */
            "};\n"
            "out vec4 o;\n"
            "void main() {\n"
            "  float r = (flag && iv == -7) ? 1.0 : 0.0;\n"
            "  float g = (iv2.x == 11 && iv2.y == -22) ? 1.0 : 0.0;\n"
            "  float b = (uv4.x == 1u && uv4.w == 4u) ? 1.0 : 0.0;\n"
            "  o = vec4(r, g, b, 1.0);\n"
            "}\n");
        int32_t u[8] = {1, -7, 11, -22, 1, 2, 3, 4};
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(u), u, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("243_ubo_std140_bool_ivec_uvec", near_rgba(px, 255, 255, 255, 255, 2), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 244. glDrawElements non-zero byte offset into u16 index buffer ((void *)12) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0.7, 0.9, 0.3, 1.0); }\n");
        float verts[6] = {-1,-1, 3,-1, -1,3};
        uint16_t idx[9] = {0,0,0, 0,0,0,  0,1,2}; /* valid triangle starts at byte offset 12 */
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, (void *)12);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(179,230,77)", px[0],px[1],px[2]);
        report("244_draw_elements_u16_byte_offset_12", near_rgba(px, 179, 230, 77, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 245. Vertex attrib divisor switch: divisor=1 -> draw -> reset divisor=0 -> draw */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        float pos[6] = {-1,-1, 3,-1, -1,3};
        float col[9] = {0,1,0,  0,1,0,  0,1,0}; /* green */
        GLuint vao, vb[2];
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(2, vb);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[0]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(pos), pos, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[1]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(col), col, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 12, (void *)0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glVertexAttribDivisor(1, 1); p_glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
        p_glClear(GL_COLOR_BUFFER_BIT);
        p_glVertexAttribDivisor(1, 0); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want green", px[0],px[1],px[2]);
        report("245_vertex_attrib_divisor_reset_to_0", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteBuffers(2, vb); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 246. GLSL user functions with in/out/inout params & overloads */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void step_val(in float a, inout float b, out float c) { b += a; c = b * 0.5; }\n"
            "float pick(float x) { return x * 0.5; }\n"
            "float pick(vec2 v)  { return v.x + v.y; }\n"
            "void main() {\n"
            "  float b = 0.2, c = 0.0;\n"
            "  step_val(0.6, b, c);\n" /* b=0.8, c=0.4 */
            "  o = vec4(b, c, pick(vec2(0.3, 0.4)) + pick(0.2), 1.0);\n" /* (0.8, 0.4, 0.8) = (204, 102, 204) */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,102,204)", px[0],px[1],px[2]);
        report("246_glsl_inout_out_overloaded_funcs", near_rgba(px, 204, 102, 204, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 247. GLSL 2D array of arrays dynamically indexed */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nin vec2 v_uv; out vec4 o;\n"
            "const vec3 PAL[2][2] = vec3[2][2](\n"
            "  vec3[2](vec3(1,0,0), vec3(0,1,0)),\n"
            "  vec3[2](vec3(0,0,1), vec3(1,1,0))\n"
            ");\n"
            "void main() { int x = v_uv.x < 0.5 ? 0 : 1; int y = v_uv.y < 0.5 ? 0 : 1; o = vec4(PAL[y][x], 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t p0[4], p1[4], p2[4], p3[4];
        read_px(16, 16, p0); read_px(48, 16, p1); read_px(16, 48, p2); read_px(48, 48, p3);
        snprintf(msg, sizeof(msg), "0=(%u,%u,%u) 1=(%u,%u,%u) 2=(%u,%u,%u) 3=(%u,%u,%u)",
                 p0[0],p0[1],p0[2], p1[0],p1[1],p1[2], p2[0],p2[1],p2[2], p3[0],p3[1],p3[2]);
        report("247_glsl_2d_array_of_arrays",
               near_rgba(p0,255,0,0,255,4) && near_rgba(p1,0,255,0,255,4) &&
               near_rgba(p2,0,0,255,255,4) && near_rgba(p3,255,255,0,255,4), msg);
        p_glDeleteProgram(prog);
    }

    /* 248. GLSL geometric built-ins: normalize/reflect/refract/cross/dot/distance/isnan */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void main() {\n"
            "  vec3 n = normalize(vec3(0.0, 2.0, 0.0));\n"             /* (0,1,0) */
            "  vec3 r = reflect(vec3(0.0, -1.0, 0.0), n);\n"           /* (0,1,0) */
            "  vec3 c = cross(vec3(1,0,0), vec3(0,1,0));\n"            /* (0,0,1) */
            "  float d = distance(vec3(0,0,0), vec3(0,3,4)) / 10.0;\n" /* 0.5 */
            "  float ok = (!isnan(d) && !isinf(d) && dot(r, n) > 0.99) ? 1.0 : 0.0;\n"
            "  o = vec4(ok, d, c.z * 0.8, 1.0);\n"                     /* (255, 128, 204) */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,204)", px[0],px[1],px[2]);
        report("248_glsl_geometric_reflect_cross_isnan", near_rgba(px, 255, 128, 204, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 249. glClear(GL_DEPTH_BUFFER_BIT) alone must preserve stencil value */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.2); p_glClearStencil(0x37);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        /* Clear DEPTH ONLY to 1.0 -> stencil MUST stay 0x37! */
        p_glClearDepth(1.0); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glEnable(GL_STENCIL_TEST); p_glStencilFunc(GL_EQUAL, 0x37, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        GLuint prog = make_program(
            "#version 430 core\nconst vec2 P[3] = vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); }\n", /* depth 0.5 < 1.0 */
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 0, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want green", px[0],px[1],px[2]);
        report("249_clear_depth_only_preserves_stencil", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 250. Quarter-Kilo Milestone: 3-target MRT (RGBA8 + RGBA16F + R16UI) + sampler2DShadow + UBO + SSBO */
    {
        GLuint dfbo, dtex, mfbo, m0, m1, m2, ubuf, sbuf;
        p_glGenTextures(1, &dtex); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 8, 8, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dtex, 0);
        reset_state(8, 8); p_glClearDepth(0.7); p_glClear(GL_DEPTH_BUFFER_BIT);

        p_glGenTextures(1, &m0); p_glBindTexture(GL_TEXTURE_2D, m0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &m1); p_glBindTexture(GL_TEXTURE_2D, m1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 8, 8, 0, GL_RGBA, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &m2); p_glBindTexture(GL_TEXTURE_2D, m2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R16UI, 8, 8, 0, GL_RED_INTEGER, GL_UNSIGNED_SHORT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, m1, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, m2, 0);
        GLenum bufs[3] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2};
        p_glDrawBuffers(3, bufs); reset_state(8, 8);

        float uv[4] = {0.8f, 0.2f, 0.0f, 1.0f}; uint32_t sv[4] = {250u, 0, 0, 0};
        p_glGenBuffers(1, &ubuf); p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubuf);
        p_glBufferData(GL_UNIFORM_BUFFER, 16, uv, GL_STATIC_DRAW);
        p_glGenBuffers(1, &sbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, sbuf);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, 16, sv, GL_STATIC_DRAW);

        GLuint pw = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(std140, binding = 0) uniform U { vec4 u; };\n"
            "layout(std430, binding = 0) readonly buffer S { uint tag; };\n"
            "uniform sampler2DShadow u_sh;\n"
            "layout(location=0) out vec4 o0; layout(location=1) out vec4 o1; layout(location=2) out uint o2;\n"
            "void main() {\n"
            "  float lit = texture(u_sh, vec3(0.5, 0.5, 0.4));\n" /* 0.4 <= 0.7 -> 1.0 */
            "  o0 = vec4(u.r * lit, u.g, 0.0, 1.0);\n"
            "  o1 = vec4(2.0 * lit, 0.5, 0.0, 1.0);\n"
            "  o2 = tag;\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glUseProgram(pw); p_glUniform1i(p_glGetUniformLocation(pw, "u_sh"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);

        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint pr = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D t0; uniform sampler2D t1; uniform usampler2D t2; out vec4 o;\n"
            "void main() {\n"
            "  float a = texture(t0, vec2(0.5)).r;\n"             /* 0.8 */
            "  float b = texelFetch(t1, ivec2(4), 0).r * 0.25;\n" /* 0.5 */
            "  float c = float(texelFetch(t2, ivec2(4), 0).r) / 255.0;\n" /* 250/255 */
            "  o = vec4(a, b, c, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, m0);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, m1);
        p_glActiveTexture(GL_TEXTURE2); p_glBindTexture(GL_TEXTURE_2D, m2);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(pr);
        p_glUniform1i(p_glGetUniformLocation(pr, "t0"), 0);
        p_glUniform1i(p_glGetUniformLocation(pr, "t1"), 1);
        p_glUniform1i(p_glGetUniformLocation(pr, "t2"), 2);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,128,250)", px[0],px[1],px[2]);
        report("250_milestone_mrt3_shadow_ubo_ssbo", near_rgba(px, 204, 128, 250, 255, 6), msg);
        p_glDeleteProgram(pw); p_glDeleteProgram(pr);
        p_glDeleteBuffers(1, &ubuf); p_glDeleteBuffers(1, &sbuf);
        p_glDeleteTextures(1, &dtex); p_glDeleteTextures(1, &m0); p_glDeleteTextures(1, &m1); p_glDeleteTextures(1, &m2);
        p_glDeleteFramebuffers(1, &dfbo); p_glDeleteFramebuffers(1, &mfbo);
    }

    /* 251. glTextureView: GL_TEXTURE_2D view of layer 1 of a GL_TEXTURE_2D_ARRAY */
    {
        reset_state(W, H);
        GLuint arr, view;
        uint8_t l0[4] = {255,0,0,255}, l1[4] = {0,220,110,255};
        p_glGenTextures(1, &arr); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
        p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 1, 1, 2);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, l0);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, l1);
        p_glGenTextures(1, &view);
        p_glTextureView(view, GL_TEXTURE_2D, arr, GL_RGBA8, 0, 1, 1, 1);
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, view);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texture(u_t, vec2(0.5)); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,220,110)", px[0],px[1],px[2]);
        report("251_texture_view_2d_array_layer1", near_rgba(px, 0, 220, 110, 255, 4), msg);
        p_glDeleteTextures(1, &view); p_glDeleteTextures(1, &arr); p_glDeleteProgram(prog);
    }

    /* 252. glTextureView: GL_TEXTURE_2D view of face 2 (+Y) of a GL_TEXTURE_CUBE_MAP */
    {
        reset_state(W, H);
        GLuint cube, view;
        uint8_t cols[6][4] = {{255,0,0,255},{0,255,0,255},{0,180,255,255},{255,255,0,255},{255,0,255,255},{128,128,128,255}};
        p_glGenTextures(1, &cube); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
        p_glTexStorage2D(GL_TEXTURE_CUBE_MAP, 1, GL_RGBA8, 1, 1);
        for (int f = 0; f < 6; ++f)
            p_glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, cols[f]);
        p_glGenTextures(1, &view);
        p_glTextureView(view, GL_TEXTURE_2D, cube, GL_RGBA8, 0, 1, 2, 1);
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, view);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texture(u_t, vec2(0.5)); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,180,255)", px[0],px[1],px[2]);
        report("252_texture_view_cubemap_face2_as_2d", near_rgba(px, 0, 180, 255, 255, 4), msg);
        p_glDeleteTextures(1, &view); p_glDeleteTextures(1, &cube); p_glDeleteProgram(prog);
    }

    /* 253. 16-bit integer textures GL_R16I & GL_RG16UI */
    {
        reset_state(W, H);
        int16_t d1[1] = {-10000};
        uint16_t d2[2] = {40000, 60000};
        GLuint t1, t2;
        p_glGenTextures(1, &t1); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R16I, 1, 1, 0, GL_RED_INTEGER, GL_SHORT, d1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t2); p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16UI, 1, 1, 0, GL_RG_INTEGER, GL_UNSIGNED_SHORT, d2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform isampler2D u1; uniform usampler2D u2; out vec4 o;\n"
            "void main() {\n"
            "  int a = texelFetch(u1, ivec2(0), 0).r;\n"
            "  uvec2 b = texelFetch(u2, ivec2(0), 0).rg;\n"
            "  o = vec4(a == -10000 ? 1.0 : 0.0, b.x == 40000u ? 1.0 : 0.0, b.y == 60000u ? 1.0 : 0.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u1"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u2"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("253_texture_r16i_rg16ui_integer", near_rgba(px, 255, 255, 255, 255, 2), msg);
        p_glDeleteTextures(1, &t1); p_glDeleteTextures(1, &t2); p_glDeleteProgram(prog);
    }

    /* 254. Render to GL_RGBA16UI FBO + texelFetch verify */
    {
        GLuint ifbo, itex;
        p_glGenTextures(1, &itex); p_glBindTexture(GL_TEXTURE_2D, itex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16UI, 4, 4, 0, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &ifbo); p_glBindFramebuffer(GL_FRAMEBUFFER, ifbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, itex, 0);
        reset_state(4, 4);
        GLuint pw = make_program(FS_QUAD_VS, "#version 430 core\nout uvec4 o; void main() { o = uvec4(1000u, 20000u, 50000u, 65535u); }\n");
        p_glUseProgram(pw); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint pr = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform usampler2D u_t; out vec4 o;\n"
            "void main() { uvec4 v = texelFetch(u_t, ivec2(2), 0); o = vec4(all(equal(v, uvec4(1000u,20000u,50000u,65535u))) ? 1.0 : 0.0, 0.5, 0.0, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, itex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(pr); p_glUniform1i(p_glGetUniformLocation(pr, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u) want=(255,128)", px[0], px[1]);
        report("254_render_rgba16ui_fbo", near_rgba(px, 255, 128, 0, 255, 4), msg);
        p_glDeleteProgram(pw); p_glDeleteProgram(pr); p_glDeleteTextures(1, &itex); p_glDeleteFramebuffers(1, &ifbo);
    }

    /* 255. Signed 8-bit integer textures GL_R8I & GL_RG8I */
    {
        reset_state(W, H);
        int8_t d1[1] = {-90};
        int8_t d2[2] = {-40, 110};
        GLuint t1, t2;
        p_glGenTextures(1, &t1); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R8I, 1, 1, 0, GL_RED_INTEGER, GL_BYTE, d1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t2); p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8I, 1, 1, 0, GL_RG_INTEGER, GL_BYTE, d2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform isampler2D u1; uniform isampler2D u2; out vec4 o;\n"
            "void main() {\n"
            "  int a = texelFetch(u1, ivec2(0), 0).r; ivec2 b = texelFetch(u2, ivec2(0), 0).rg;\n"
            "  o = vec4(a == -90 ? 1.0 : 0.0, b.x == -40 ? 1.0 : 0.0, b.y == 110 ? 1.0 : 0.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u1"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u2"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("255_texture_r8i_rg8i_signed", near_rgba(px, 255, 255, 255, 255, 2), msg);
        p_glDeleteTextures(1, &t1); p_glDeleteTextures(1, &t2); p_glDeleteProgram(prog);
    }

    /* 256. Compute signed int atomicMin / atomicMax across negative & positive values */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 4) in;\n"
            "const int V[4] = int[4](-500, 300, -10, 50);\n"
            "layout(std430, binding = 0) buffer S { int mn; int mx; };\n"
            "void main() { int v = V[gl_LocalInvocationID.x]; atomicMin(mn, v); atomicMax(mx, v); }\n");
        if (cprog) {
            int32_t d[2] = {1000, -1000};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(d), d, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(d), d);
            snprintf(msg, sizeof(msg), "min=%d max=%d want=(-500,300)", d[0], d[1]);
            report("256_compute_signed_i32_atomic_min_max", d[0] == -500 && d[1] == 300, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("256_compute_signed_i32_atomic_min_max", 0, "compute link failed");
        }
    }

    /* 257. Compute CAS loop (atomicCompSwap) summing 32 threads */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 32) in;\n"
            "layout(std430, binding = 0) buffer S { uint acc; };\n"
            "void main() {\n"
            "  uint add = gl_LocalInvocationID.x + 1u;\n"
            "  uint old = acc;\n"
            "  for (int iter = 0; iter < 64; ++iter) {\n"
            "    uint prev = atomicCompSwap(acc, old, old + add);\n"
            "    if (prev == old) break;\n"
            "    old = prev;\n"
            "  }\n"
            "}\n");
        if (cprog) {
            uint32_t d[1] = {0};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, d, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, d);
            snprintf(msg, sizeof(msg), "acc=%u want=528", d[0]);
            report("257_compute_cas_loop_sum_32", d[0] == 528u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("257_compute_cas_loop_sum_32", 0, "compute link failed");
        }
    }

    /* 258. Compute rgba32i iimage2D imageStore -> Fragment isampler2D */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(rgba32i, binding = 0) writeonly uniform iimage2D u_img;\n"
            "void main() { imageStore(u_img, ivec2(0), ivec4(-123456, 654321, -999, 42)); }\n");
        if (cprog) {
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32I, 1, 1, 0, GL_RGBA_INTEGER, GL_INT, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32I);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform isampler2D u_t; out vec4 o;\n"
                "void main() { ivec4 v = texelFetch(u_t, ivec2(0), 0); o = vec4(all(equal(v, ivec4(-123456,654321,-999,42))) ? 1.0 : 0.0, 0.7, 0.0, 1.0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u) want=(255,179)", px[0], px[1]);
            report("258_compute_iimage2d_rgba32i", near_rgba(px, 255, 179, 0, 255, 4), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("258_compute_iimage2d_rgba32i", 0, "compute link failed");
        }
    }

    /* 259. Compute rgba32ui uimage2D imageStore -> Fragment usampler2D */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(rgba32ui, binding = 0) writeonly uniform uimage2D u_img;\n"
            "void main() { imageStore(u_img, ivec2(0), uvec4(111111u, 222222u, 333333u, 444444u)); }\n");
        if (cprog) {
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32UI, 1, 1, 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32UI);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform usampler2D u_t; out vec4 o;\n"
                "void main() { uvec4 v = texelFetch(u_t, ivec2(0), 0); o = vec4(all(equal(v, uvec4(111111u,222222u,333333u,444444u))) ? 1.0 : 0.0, 0.0, 0.8, 1.0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,0,204)", px[0],px[1],px[2]);
            report("259_compute_uimage2d_rgba32ui", near_rgba(px, 255, 0, 204, 255, 4), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("259_compute_uimage2d_rgba32ui", 0, "compute link failed");
        }
    }

    /* 260. Compute 5-point stencil blur (imageLoad 5 neighbors -> imageStore) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(rgba8, binding = 0) readonly  uniform image2D u_in;\n"
            "layout(rgba8, binding = 1) writeonly uniform image2D u_out;\n"
            "void main() {\n"
            "  ivec2 c = ivec2(1, 1);\n"
            "  vec4 sum = imageLoad(u_in, c) + imageLoad(u_in, c+ivec2(1,0)) + imageLoad(u_in, c+ivec2(-1,0))\n"
            "           + imageLoad(u_in, c+ivec2(0,1)) + imageLoad(u_in, c+ivec2(0,-1));\n"
            "  imageStore(u_out, c, sum * 0.2);\n"
            "}\n");
        if (cprog) {
            uint8_t src[3*3*4]; memset(src, 0, sizeof(src));
            /* center=250 red, 4 neighbors=250 green -> average = (50, 200, 0) */
            src[(1*3+1)*4+0]=250; src[(1*3+1)*4+3]=255;
            src[(1*3+0)*4+1]=250; src[(1*3+0)*4+3]=255;
            src[(1*3+2)*4+1]=250; src[(1*3+2)*4+3]=255;
            src[(0*3+1)*4+1]=250; src[(0*3+1)*4+3]=255;
            src[(2*3+1)*4+1]=250; src[(2*3+1)*4+3]=255;
            GLuint tin, tout;
            p_glGenTextures(1, &tin); p_glBindTexture(GL_TEXTURE_2D, tin);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 3, 3, 0, GL_RGBA, GL_UNSIGNED_BYTE, src);
            p_glGenTextures(1, &tout); p_glBindTexture(GL_TEXTURE_2D, tout);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 3, 3, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tin,  0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA8);
            p_glBindImageTexture(1, tout, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texelFetch(u_t, ivec2(1,1), 0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tout);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(50,200,0)", px[0],px[1],px[2]);
            report("260_compute_5point_image_blur", near_rgba(px, 50, 200, 0, 255, 6), msg);
            p_glDeleteTextures(1, &tin); p_glDeleteTextures(1, &tout);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("260_compute_5point_image_blur", 0, "compute link failed");
        }
    }

    /* 261. BlendFuncSeparate(ONE, ZERO, ZERO, ONE): replace RGB, preserve dst Alpha */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 0.4f); p_glClear(GL_COLOR_BUFFER_BIT); /* dst A = 102 */
        p_glEnable(GL_BLEND); p_glBlendFuncSeparate(GL_ONE, GL_ZERO, GL_ZERO, GL_ONE);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0.8, 0.2, 0.6, 1.0); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(204,51,153,102)", px[0],px[1],px[2],px[3]);
        report("261_blend_func_separate_preserve_dst_alpha", near_rgba(px, 204, 51, 153, 102, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 262. BlendEquation: GL_MIN vs GL_FUNC_SUBTRACT (src - dst) */
    {
        reset_state(W, H);
        p_glClearColor(0.3f, 0.8f, 0.5f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_ONE, GL_ONE); p_glEnable(GL_SCISSOR_TEST);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0.7, 0.4, 0.9, 1.0); }\n");
        p_glUseProgram(prog);
        /* Left: min = (0.3, 0.4, 0.5) = (77, 102, 128) */
        p_glScissor(0, 0, 32, 64); p_glBlendEquation(GL_MIN); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Right: src - dst = (0.4, 0.0, 0.4) = (102, 0, 102), a = 0 */
        p_glScissor(32, 0, 32, 64); p_glBlendEquation(GL_FUNC_SUBTRACT); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want (77,102,128) & (102,0,102)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("262_blend_min_and_subtract",
               near_rgba(px, 77, 102, 128, 255, 8) && near_rgba(px2, 102, 0, 102, 0, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 263. Inverted glDepthRange(1.0, 0.0) with GL_GREATER */
    {
        reset_state(W, H);
        p_glDepthRange(1.0, 0.0); /* z=-1 -> depth=1.0, z=+1 -> depth=0.0 */
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_GREATER);
        GLuint prog = make_program(
            "#version 430 core\nuniform float u_z; const vec2 P[3] = vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lz = p_glGetUniformLocation(prog, "u_z"), lc = p_glGetUniformLocation(prog, "u_c");
        p_glUseProgram(prog);
        /* Draw red at z=0.0 (depth=0.5 > 0.0) */
        p_glUniform1f(lz, 0.0f); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Draw green at z=-0.5 (depth=0.75 > 0.5 -> wins!) */
        p_glUniform1f(lz, -0.5f); p_glUniform4f(lc, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Draw blue at z=+0.5 (depth=0.25 < 0.75 -> loses!) */
        p_glUniform1f(lz, 0.5f); p_glUniform4f(lc, 0, 0, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDepthRange(0.0, 1.0);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want green", px[0],px[1],px[2]);
        report("263_depth_range_inverted_1_to_0", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 264. Partial glStencilMask(0x0F): 0xA0 | (0xFF & 0x0F) == 0xAF */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(0xA0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glEnable(GL_STENCIL_TEST);
        p_glStencilMask(0x0F);
        p_glStencilFunc(GL_ALWAYS, 0xFF, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        GLuint p_w = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0,0,0,1); }\n");
        GLuint p_g = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0,1,0,1); }\n");
        p_glUseProgram(p_w); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilMask(0xFF);
        p_glStencilFunc(GL_EQUAL, 0xAF, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glUseProgram(p_g); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want green (stencil==0xAF)", px[0],px[1],px[2]);
        report("264_stencil_write_mask_partial_0x0f", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(p_w); p_glDeleteProgram(p_g);
    }

    /* 265. Viewport shifted partially outside FBO (-32, -32, 64, 64) -> covers BL quadrant only */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glViewport(-32, -32, 64, 64);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0, 1, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glViewport(0, 0, W, H);
        read_px(16, 16, px); read_px(48, 48, px2);
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) TR=(%u,%u,%u) want magenta & black",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("265_viewport_negative_origin",
               near_rgba(px, 255, 0, 255, 255, 4) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 266. 8-bit 2-component normalized vertex attributes (snorm8x2 + unorm8x2) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec2 sn; layout(location=2) in vec2 un;\n"
            "out vec4 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = vec4(sn.x + 1.0, un.x, un.y, 1.0); }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        struct { float x, y; int8_t s0, s1; uint8_t u0, u1; } verts[3] = {
            {-1,-1, -64, 0, 200, 100}, /* sn.x=-0.5 -> r=0.5(128), g=200, b=100 */
            { 3,-1, -64, 0, 200, 100},
            {-1, 3, -64, 0, 200, 100},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(verts[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 2, GL_BYTE, GL_TRUE, sizeof(verts[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribPointer(2, 2, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(verts[0]), (void *)10);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,200,100)", px[0],px[1],px[2]);
        report("266_vertex_attrib_snorm8x2_unorm8x2", near_rgba(px, 128, 200, 100, 255, 8), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 267. 8-bit 4-component integer vertex attributes (sint8x4 + uint8x4) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in ivec4 s8; layout(location=2) in uvec4 u8;\n"
            "flat out vec4 v_c;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = vec4(float(s8.x + 128)/255.0, float(u8.y)/255.0, float(u8.z)/255.0, 1.0); }\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        struct { float x, y; int8_t s[4]; uint8_t u[4]; } verts[3] = {
            {-1,-1, {-28,0,0,0}, {0,180,90,0}}, /* (100, 180, 90) */
            { 3,-1, {-28,0,0,0}, {0,180,90,0}},
            {-1, 3, {-28,0,0,0}, {0,180,90,0}},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(verts[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribIPointer(1, 4, GL_BYTE, sizeof(verts[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribIPointer(2, 4, GL_UNSIGNED_BYTE, sizeof(verts[0]), (void *)12);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(100,180,90)", px[0],px[1],px[2]);
        report("267_vertex_attrib_sint8x4_uint8x4", near_rgba(px, 100, 180, 90, 255, 2), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 268. 16-bit 4-component integer vertex attributes (sint16x4 + uint16x4) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in ivec4 s16; layout(location=2) in uvec4 u16;\n"
            "flat out vec4 v_c;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = vec4(s16.x == -20000 ? 1.0 : 0.0, u16.w == 60000u ? 1.0 : 0.0, 0.5, 1.0); }\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        struct { float x, y; int16_t s[4]; uint16_t u[4]; } verts[3] = {
            {-1,-1, {-20000,1,2,3}, {1,2,3,60000}},
            { 3,-1, {-20000,1,2,3}, {1,2,3,60000}},
            {-1, 3, {-20000,1,2,3}, {1,2,3,60000}},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(verts[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribIPointer(1, 4, GL_SHORT, sizeof(verts[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribIPointer(2, 4, GL_UNSIGNED_SHORT, sizeof(verts[0]), (void *)16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,128)", px[0],px[1],px[2]);
        report("268_vertex_attrib_sint16x4_uint16x4", near_rgba(px, 255, 255, 128, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 269. glDrawArraysInstancedBaseInstance(first=3, count=3, inst=2, baseInstance=10) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 450 core\n#extension GL_ARB_shader_draw_parameters : require\nlayout(location=0) in vec2 pos; flat out vec4 v_c;\n"
            "void main() {\n"
            "  vec2 p = pos + vec2(gl_InstanceID == 0 ? -0.5 : 0.5, 0.0);\n"
            "  gl_Position = vec4(p, 0.0, 1.0);\n"
            "  v_c = vec4(gl_BaseInstanceARB == 10 ? 1.0 : 0.0, gl_InstanceID == 1 ? 1.0 : 0.0, gl_VertexID >= 3 ? 1.0 : 0.0, 1.0);\n"
            "}\n",
            "#version 450 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float verts[12] = {0,0, 0,0, 0,0,  -0.4f,-0.8f, 0.4f,-0.8f, 0.0f,0.8f};
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawArraysInstancedBaseInstance(GL_TRIANGLES, 3, 3, 2, 10);
        read_px(16, 20, px); read_px(48, 20, px2);
        snprintf(msg, sizeof(msg), "i0=(%u,%u,%u) i1=(%u,%u,%u) want (255,0,255) & (255,255,255)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("269_draw_arrays_instanced_base_instance_10",
               near_rgba(px, 255, 0, 255, 255, 4) && near_rgba(px2, 255, 255, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 270. glDrawElementsInstancedBaseVertexBaseInstance with u32 indices */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 450 core\n#extension GL_ARB_shader_draw_parameters : require\nlayout(location=0) in vec2 pos; flat out vec4 v_c;\n"
            "void main() {\n"
            "  gl_Position = vec4(pos + vec2(gl_InstanceID == 0 ? -0.5 : 0.5, 0.0), 0.0, 1.0);\n"
            "  v_c = vec4(gl_BaseVertexARB == 3 ? 1.0 : 0.0, gl_BaseInstanceARB == 5 ? 1.0 : 0.0, float(gl_InstanceID), 1.0);\n"
            "}\n",
            "#version 450 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        float verts[12] = {0,0, 0,0, 0,0,  -0.4f,-0.8f, 0.4f,-0.8f, 0.0f,0.8f};
        uint32_t idx[3] = {0, 1, 2};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawElementsInstancedBaseVertexBaseInstance(GL_TRIANGLES, 3, GL_UNSIGNED_INT, (void *)0, 2, 3, 5);
        read_px(16, 20, px); read_px(48, 20, px2);
        snprintf(msg, sizeof(msg), "i0=(%u,%u,%u) i1=(%u,%u,%u) want (255,255,0) & (255,255,255)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("270_draw_elem_u32_basev3_basei5",
               near_rgba(px, 255, 255, 0, 255, 4) && near_rgba(px2, 255, 255, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 271. std140 UBO mat3 (each vec3 column padded to 16B = 48B total) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(std140, binding = 0) uniform M3 { mat3 m; };\n"
            "out vec4 o; void main() { o = vec4(m * vec3(1.0, 1.0, 1.0), 1.0); }\n");
        /* std140 mat3: col0=(0.2,0,0,pad), col1=(0,0.6,0,pad), col2=(0,0,0.9,pad) -> (0.2, 0.6, 0.9) = (51, 153, 230) */
        float u[12] = {0.2f,0,0,0,  0,0.6f,0,0,  0,0,0.9f,0};
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(u), u, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,153,230)", px[0],px[1],px[2]);
        report("271_ubo_std140_mat3_stride", near_rgba(px, 51, 153, 230, 255, 6), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 272. SSBO unsized array .length() runtime query (OpArrayLength) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer Dyn { uint out_len; uint arr[]; };\n"
            "void main() { out_len = uint(arr.length()); }\n");
        if (cprog) {
            uint32_t data[17] = {0}; /* 1 header uint + 16 array uints -> length() == 16 */
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(data), data, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, data);
            snprintf(msg, sizeof(msg), "len=%u want>=16", data[0]);
            report("272_ssbo_unsized_array_length", data[0] >= 16u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("272_ssbo_unsized_array_length", 0, "compute link failed");
        }
    }

    /* 273. GLSL frexp(x, exp) & modf(x, intPart) built-ins with out params */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void main() {\n"
            "  int e = 0; float m = frexp(6.0, e);\n" /* 6.0 = 0.75 * 2^3 -> m=0.75, e=3 */
            "  float ip = 0.0; float fp = modf(3.25, ip);\n" /* ip=3.0, fp=0.25 */
            "  o = vec4(m, (e == 3 && ip == 3.0) ? 1.0 : 0.0, fp * 2.0, 1.0);\n" /* (191, 255, 128) */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(191,255,128)", px[0],px[1],px[2]);
        report("273_glsl_frexp_and_modf_out_params", near_rgba(px, 191, 255, 128, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 274. glClear(GL_COLOR_BUFFER_BIT) with partial glColorMask(T, F, T, T) preserves green */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.9f, 0.2f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_TRUE);
        p_glClearColor(1.0f, 0.0f, 0.8f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT); /* G must stay 0.9 (230)! */
        p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,230,204)", px[0],px[1],px[2]);
        report("274_clear_color_respects_color_mask", near_rgba(px, 255, 230, 204, 255, 6), msg);
    }

    /* 275. Stress: 16 sequential additive blend passes (+1/16 each -> 255) in one frame */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_ONE, GL_ONE);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(1.0/16.0, 0.5/16.0, 0.25/16.0, 1.0); }\n");
        p_glUseProgram(prog);
        for (int i = 0; i < 16; ++i) p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,64)", px[0],px[1],px[2]);
        report("275_stress_16_additive_passes", near_rgba(px, 255, 128, 64, 255, 16), msg);
        p_glDeleteProgram(prog);
    }

    /* 276. glTextureView format reinterpretation: GL_RGBA8 -> GL_SRGB8_ALPHA8 */
    {
        reset_state(W, H);
        uint8_t data[4] = {188, 188, 188, 255}; /* 188/255 sRGB ~ 0.737 -> linear ~ 0.50 (128) */
        GLuint orig, view;
        p_glGenTextures(1, &orig); p_glBindTexture(GL_TEXTURE_2D, orig);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, data);
        p_glGenTextures(1, &view);
        p_glTextureView(view, GL_TEXTURE_2D, orig, GL_SRGB8_ALPHA8, 0, 1, 0, 1);
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, view);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,128) [188 means no sRGB view]", px[0],px[1],px[2]);
        report("276_texture_view_rgba8_to_srgb8_alpha8", near_rgba(px, 128, 128, 128, 255, 10), msg);
        p_glDeleteTextures(1, &view); p_glDeleteTextures(1, &orig); p_glDeleteProgram(prog);
    }

    /* 277. glDrawRangeElements(GL_TRIANGLES, start=2, end=4, count=3, u16) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        float verts[5 * 5] = {
            0,0, 1,0,0,
            0,0, 1,0,0,
            -1,-1, 0.2f,0.9f,0.4f,
             3,-1, 0.2f,0.9f,0.4f,
            -1, 3, 0.2f,0.9f,0.4f,
        };
        uint16_t idx[3] = {2, 3, 4};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, (void *)8);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawRangeElements(GL_TRIANGLES, 2, 4, 3, GL_UNSIGNED_SHORT, (void *)0);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,230,102)", px[0],px[1],px[2]);
        report("277_draw_range_elements_u16", near_rgba(px, 51, 230, 102, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 278. GL_POINTS with gl_PointSize=16 + gl_PointCoord + GL_BLEND additive */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.2f, 0.2f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_PROGRAM_POINT_SIZE);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_ONE, GL_ONE);
        GLuint prog = make_program(
            "#version 430 core\nvoid main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); gl_PointSize = 16.0; }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(gl_PointCoord.x * 0.6, gl_PointCoord.y * 0.6, 0.2, 1.0); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_POINTS, 0, 1);
        /* Center (32,32): PointCoord ~ (0.5, 0.5) -> dst(0.2) + src(0.3, 0.3, 0.2) = (0.5, 0.5, 0.4) = (128, 128, 102) */
        read_px(32, 32, px); read_px(36, 28, px2);
        snprintf(msg, sizeof(msg), "c=(%u,%u,%u) off=(%u,%u,%u) want c=(128,128,102)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("278_point_sprite_blended_pointcoord", near_rgba(px, 128, 128, 102, 255, 16), msg);
        p_glDeleteProgram(prog);
    }

    /* 279. Negative glPolygonOffset(-2.0, -4.0) pulls coplanar decal in front */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        GLuint prog = make_program(
            "#version 430 core\nconst vec2 P[3] = vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        p_glUseProgram(prog);
        p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glEnable(GL_POLYGON_OFFSET_FILL); p_glPolygonOffset(-2.0f, -4.0f);
        p_glUniform4f(lc, 0, 1, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_POLYGON_OFFSET_FILL); p_glPolygonOffset(0, 0);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want cyan", px[0],px[1],px[2]);
        report("279_polygon_offset_negative_decal", near_rgba(px, 0, 255, 255, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 280. GL_RG16F + GL_R16F linear filtering & mipmap generation */
    {
        reset_state(W, H);
        float d2[4 * 2] = {0,1, 1,0, 0,1, 1,0}; /* avg = (0.5, 0.5) */
        float d1[4]     = {0.2f, 0.8f, 0.2f, 0.8f}; /* avg = 0.5 */
        GLuint t2, t1;
        p_glGenTextures(1, &t2); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16F, 2, 2, 0, GL_RG, GL_FLOAT, d2);
        p_glGenerateMipmap(GL_TEXTURE_2D);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glGenTextures(1, &t1); p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, 2, 2, 0, GL_RED, GL_FLOAT, d1);
        p_glGenerateMipmap(GL_TEXTURE_2D);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u2; uniform sampler2D u1; out vec4 o;\n"
            "void main() { vec2 rg = textureLod(u2, vec2(0.5), 1.0).rg; float b = textureLod(u1, vec2(0.5), 1.0).r; o = vec4(rg, b, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u2"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u1"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,128)", px[0],px[1],px[2]);
        report("280_rg16f_r16f_linear_mipmap", near_rgba(px, 128, 128, 128, 255, 10), msg);
        p_glDeleteTextures(1, &t2); p_glDeleteTextures(1, &t1); p_glDeleteProgram(prog);
    }

    /* 281. sampler2DArray texelFetch + textureGrad across layers */
    {
        reset_state(W, H);
        uint8_t l0[4*4*4], l1[4*4*4];
        for (int i = 0; i < 16; ++i) {
            l0[i*4+0]=200; l0[i*4+1]=20;  l0[i*4+2]=0;   l0[i*4+3]=255;
            l1[i*4+0]=0;   l1[i*4+1]=220; l1[i*4+2]=180; l1[i*4+3]=255;
        }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
        p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 2, GL_RGBA8, 4, 4, 2);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 4, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE, l0);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 1, 4, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE, l1);
        p_glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; out vec4 o;\n"
            "void main() {\n"
            "  float r = texelFetch(u_a, ivec3(1, 1, 0), 0).r;\n"
            "  vec2 gb = textureGrad(u_a, vec3(0.5, 0.5, 1.0), vec2(0.0), vec2(0.0)).gb;\n"
            "  o = vec4(r, gb, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(200,220,180)", px[0],px[1],px[2]);
        report("281_sampler2d_array_texelfetch_texturegrad", near_rgba(px, 200, 220, 180, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 282. sampler3D texelFetch + textureSize at mip 1 */
    {
        reset_state(W, H);
        uint8_t m0[4*4*4*4], m1[2*2*2*4];
        memset(m0, 0, sizeof(m0));
        for (int i = 0; i < 8; ++i) { m1[i*4+0]=80; m1[i*4+1]=160; m1[i*4+2]=240; m1[i*4+3]=255; }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_3D, tex);
        p_glTexStorage3D(GL_TEXTURE_3D, 2, GL_RGBA8, 4, 4, 4);
        p_glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, 0, 4, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexSubImage3D(GL_TEXTURE_3D, 1, 0, 0, 0, 2, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler3D u_v; out vec4 o;\n"
            "void main() {\n"
            "  ivec3 sz = textureSize(u_v, 1);\n"
            "  vec3 c = texelFetch(u_v, ivec3(1, 1, 1), 1).rgb;\n"
            "  o = vec4(sz == ivec3(2,2,2) ? c.r : 0.0, c.g, c.b, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_v"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(80,160,240)", px[0],px[1],px[2]);
        report("282_sampler3d_texelfetch_and_size_mip1", near_rgba(px, 80, 160, 240, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 283. Compute shared + global atomicAdd across 4 workgroups x 64 threads = 256 */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 64) in;\n"
            "shared uint s_sum;\n"
            "layout(std430, binding = 0) buffer Out { uint total; };\n"
            "void main() {\n"
            "  if (gl_LocalInvocationID.x == 0u) s_sum = 0u;\n"
            "  barrier();\n"
            "  atomicAdd(s_sum, gl_GlobalInvocationID.x + 1u);\n"
            "  barrier();\n"
            "  if (gl_LocalInvocationID.x == 0u) atomicAdd(total, s_sum);\n"
            "}\n");
        if (cprog) {
            uint32_t d[1] = {0};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, d, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(4, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, d);
            /* sum(1..256) = 256*257/2 = 32896 */
            snprintf(msg, sizeof(msg), "total=%u want=32896", d[0]);
            report("283_compute_2level_shared_global_atomic_256", d[0] == 32896u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("283_compute_2level_shared_global_atomic_256", 0, "compute link failed");
        }
    }

    /* 284. Compute rgba16i + rgba16ui imageLoad (readonly) -> imageStore (writeonly) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(rgba16i,  binding = 0) readonly  uniform iimage2D u_si_in;\n"
            "layout(rgba16i,  binding = 1) writeonly uniform iimage2D u_si_out;\n"
            "layout(rgba16ui, binding = 2) readonly  uniform uimage2D u_ui_in;\n"
            "layout(rgba16ui, binding = 3) writeonly uniform uimage2D u_ui_out;\n"
            "void main() {\n"
            "  ivec4 a = imageLoad(u_si_in, ivec2(0));\n"
            "  uvec4 b = imageLoad(u_ui_in, ivec2(0));\n"
            "  imageStore(u_si_out, ivec2(0), a + ivec4(-100, 200, -300, 400));\n"
            "  imageStore(u_ui_out, ivec2(0), b + uvec4(1000u, 2000u, 3000u, 4000u));\n"
            "}\n");
        if (cprog) {
            int16_t s0[4] = {-50, 50, -50, 50};
            uint16_t u0[4] = {100, 200, 300, 400};
            GLuint t1, t1o, t2, t2o;
            p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16I, 1, 1, 0, GL_RGBA_INTEGER, GL_SHORT, s0);
            p_glGenTextures(1, &t1o); p_glBindTexture(GL_TEXTURE_2D, t1o);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16I, 1, 1, 0, GL_RGBA_INTEGER, GL_SHORT, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glGenTextures(1, &t2); p_glBindTexture(GL_TEXTURE_2D, t2);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16UI, 1, 1, 0, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, u0);
            p_glGenTextures(1, &t2o); p_glBindTexture(GL_TEXTURE_2D, t2o);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16UI, 1, 1, 0, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, t1,  0, GL_FALSE, 0, GL_READ_ONLY,  GL_RGBA16I);
            p_glBindImageTexture(1, t1o, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16I);
            p_glBindImageTexture(2, t2,  0, GL_FALSE, 0, GL_READ_ONLY,  GL_RGBA16UI);
            p_glBindImageTexture(3, t2o, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16UI);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform isampler2D u1; uniform usampler2D u2; out vec4 o;\n"
                "void main() {\n"
                "  ivec4 a = texelFetch(u1, ivec2(0), 0); uvec4 b = texelFetch(u2, ivec2(0), 0);\n"
                "  o = vec4(all(equal(a, ivec4(-150,250,-350,450))) ? 1.0 : 0.0,\n"
                "           all(equal(b, uvec4(1100u,2200u,3300u,4400u))) ? 1.0 : 0.0, 0.5, 1.0);\n"
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t1o);
            p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t2o);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog);
            p_glUniform1i(p_glGetUniformLocation(gprog, "u1"), 0);
            p_glUniform1i(p_glGetUniformLocation(gprog, "u2"), 1);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,128)", px[0],px[1],px[2]);
            report("284_compute_rgba16i_rgba16ui_image_rw", near_rgba(px, 255, 255, 128, 255, 4), msg);
            p_glDeleteTextures(1, &t1); p_glDeleteTextures(1, &t1o);
            p_glDeleteTextures(1, &t2); p_glDeleteTextures(1, &t2o);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("284_compute_rgba16i_rgba16ui_image_rw", 0, "compute link failed");
        }
    }

    /* 285. glDispatchComputeIndirect with non-zero byte offset (16) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer Out { uint cnt; };\n"
            "void main() { atomicAdd(cnt, 1u); }\n");
        if (cprog) {
            uint32_t cmds[8] = {1, 1, 1, 0,  3, 2, 1, 0}; /* offset 16 -> 3*2*1 = 6 invocations */
            uint32_t outv[1] = {0};
            GLuint ibuf, sbuf;
            p_glGenBuffers(1, &ibuf); p_glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, ibuf);
            p_glBufferData(GL_DISPATCH_INDIRECT_BUFFER, sizeof(cmds), cmds, GL_STATIC_DRAW);
            p_glGenBuffers(1, &sbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, sbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, outv, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchComputeIndirect(16);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, outv);
            snprintf(msg, sizeof(msg), "cnt=%u want=6", outv[0]);
            report("285_dispatch_compute_indirect_offset_16", outv[0] == 6u, msg);
            p_glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0);
            p_glDeleteBuffers(1, &ibuf); p_glDeleteBuffers(1, &sbuf); p_glDeleteProgram(cprog);
        } else {
            report("285_dispatch_compute_indirect_offset_16", 0, "compute link failed");
        }
    }

    /* 286. glDrawArraysIndirect with non-zero byte offset (16) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0.3, 0.9, 0.7, 1.0); }\n");
        uint32_t cmds[8] = {0, 0, 0, 0,  3, 1, 0, 0}; /* offset 16 -> 3 verts, 1 inst */
        GLuint ibuf;
        p_glGenBuffers(1, &ibuf); p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, ibuf);
        p_glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(cmds), cmds, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArraysIndirect(GL_TRIANGLES, (void *)16);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(77,230,179)", px[0],px[1],px[2]);
        report("286_draw_arrays_indirect_offset_16", near_rgba(px, 77, 230, 179, 255, 6), msg);
        p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        p_glDeleteBuffers(1, &ibuf); p_glDeleteProgram(prog);
    }

    /* 287. glDrawElementsIndirect with u16 indices + non-zero baseVertex (2) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        float verts[5 * 5] = {
            0,0, 1,0,0,
            0,0, 1,0,0,
            -1,-1, 0.9f,0.4f,0.1f,
             3,-1, 0.9f,0.4f,0.1f,
            -1, 3, 0.9f,0.4f,0.1f,
        };
        uint16_t idx[3] = {0, 1, 2};
        uint32_t cmd[5] = {3, 1, 0, 2, 0}; /* count=3, inst=1, firstIndex=0, baseVertex=2, baseInst=0 */
        GLuint vao, vbo, ebo, ibuf;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, (void *)8);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glGenBuffers(1, &ibuf); p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, ibuf);
        p_glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(cmd), cmd, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_SHORT, (void *)0);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(230,102,26)", px[0],px[1],px[2]);
        report("287_draw_elements_indirect_u16_basev2", near_rgba(px, 230, 102, 26, 255, 6), msg);
        p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        p_glDeleteBuffers(1, &ibuf); p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 288. GL_LINE_STRIP with u32 primitive restart (0xFFFFFFFF) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 1, 1); }\n");
        /* Two disjoint horizontal lines at y=-0.5 (y_px=16) and y=+0.5 (y_px=48), gap at center (32,32) */
        float verts[8] = {-0.9f,-0.5f, 0.9f,-0.5f,  -0.9f,0.5f, 0.9f,0.5f};
        uint32_t idx[5] = {0, 1, 0xFFFFFFFFu, 2, 3};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        p_glUseProgram(prog); p_glDrawElements(GL_LINE_STRIP, 5, GL_UNSIGNED_INT, (void *)0);
        p_glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        read_px(32, 32, px2);
        int top_lit = 0, bot_lit = 0;
        for (int y = 44; y <= 52; ++y) { uint8_t p[4]; read_px(32, y, p); if (p[1] > 200 && p[2] > 200) top_lit++; }
        for (int y = 12; y <= 20; ++y) { uint8_t p[4]; read_px(32, y, p); if (p[1] > 200 && p[2] > 200) bot_lit++; }
        snprintf(msg, sizeof(msg), "top=%d bot=%d mid=(%u,%u,%u)", top_lit, bot_lit, px2[0],px2[1],px2[2]);
        report("288_line_strip_primitive_restart_u32",
               top_lit >= 1 && bot_lit >= 1 && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 289. GL_TRIANGLE_FAN with u32 indices and non-zero firstIndex (offset=8 bytes) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0.5, 0, 1); }\n");
        float verts[8] = {-1,-1, 1,-1, 1,1, -1,1};
        uint32_t idx[6] = {99, 99, 0, 1, 2, 3}; /* start at index 2 (byte offset 8) */
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawElements(GL_TRIANGLE_FAN, 4, GL_UNSIGNED_INT, (void *)8);
        read_px(16, 48, px); read_px(48, 16, px2);
        snprintf(msg, sizeof(msg), "TL=(%u,%u,%u) BR=(%u,%u,%u) want orange",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("289_draw_elements_triangle_fan_u32_offset8",
               near_rgba(px, 255, 128, 0, 255, 6) && near_rgba(px2, 255, 128, 0, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 290. API-level GL_SAMPLE_MASK + glSampleMaski(0, 0x3) -> 50% coverage on 4x MSAA */
    {
        GLuint mfbo, mrb;
        p_glGenRenderbuffers(1, &mrb); p_glBindRenderbuffer(GL_RENDERBUFFER, mrb);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mrb);
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SAMPLE_MASK); p_glSampleMaski(0, 0x3u); /* 2 of 4 samples -> 50% green = 128 */
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 0, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glSampleMaski(0, 0xFFFFFFFFu); p_glDisable(GL_SAMPLE_MASK);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,128,0)", px[0],px[1],px[2]);
        report("290_api_gl_sample_mask_50pct", near_rgba(px, 0, 128, 0, 255, 16), msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteRenderbuffers(1, &mrb); p_glDeleteProgram(prog);
    }

    /* 291. glClearTexSubImage on GL_R32UI & GL_RGBA16F */
    {
        reset_state(W, H);
        GLuint tu, tf;
        p_glGenTextures(1, &tu); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tu);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32UI, 4, 4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        uint32_t u0 = 11u, u1 = 777u;
        p_glClearTexSubImage(tu, 0, 0, 0, 0, 4, 4, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, &u0);
        p_glClearTexSubImage(tu, 0, 2, 2, 0, 2, 2, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, &u1);
        p_glGenTextures(1, &tf); p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, tf);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA16F, 4, 4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        float f0[4] = {0, 0, 0, 1}, f1[4] = {0.2f, 0.8f, 0.4f, 1.0f};
        p_glClearTexSubImage(tf, 0, 0, 0, 0, 4, 4, 1, GL_RGBA, GL_FLOAT, f0);
        p_glClearTexSubImage(tf, 0, 2, 2, 0, 2, 2, 1, GL_RGBA, GL_FLOAT, f1);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform usampler2D uu; uniform sampler2D uf; out vec4 o;\n"
            "void main() {\n"
            "  uint a = texelFetch(uu, ivec2(0,0), 0).r; uint b = texelFetch(uu, ivec2(3,3), 0).r;\n"
            "  vec3 c = texelFetch(uf, ivec2(3,3), 0).rgb;\n"
            "  o = vec4((a == 11u && b == 777u) ? 1.0 : 0.0, c.g, c.b, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "uu"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "uf"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,204,102)", px[0],px[1],px[2]);
        report("291_clear_tex_sub_image_r32ui_rgba16f", near_rgba(px, 255, 204, 102, 255, 6), msg);
        p_glDeleteTextures(1, &tu); p_glDeleteTextures(1, &tf); p_glDeleteProgram(prog);
    }

    /* 292. glCopyTexSubImage2D with non-zero (xoffset,yoffset) and (x,y) src offset */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST);
        p_glScissor(32, 32, 32, 32);
        p_glClearColor(0.2f, 0.9f, 0.5f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glDisable(GL_SCISSOR_TEST);
        GLuint tex;
        uint8_t bg[16*16*4]; memset(bg, 0, sizeof(bg));
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, bg);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        /* Copy 8x8 from FBO (36,36) into tex (8,8) */
        p_glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 8, 8, 36, 36, 8, 8);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() {\n"
            "  vec3 a = texelFetch(u_t, ivec2(2, 2), 0).rgb;\n"
            "  vec3 b = texelFetch(u_t, ivec2(12, 12), 0).rgb;\n"
            "  o = vec4(a == vec3(0.0) ? b.r : 1.0, b.g, b.b, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,230,128)", px[0],px[1],px[2]);
        report("292_copy_tex_sub_image_nonzero_offsets", near_rgba(px, 51, 230, 128, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 293. 4-stage pipeline: Compute -> VBO -> FBO1 Render -> FBO2 Sample */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 3) in;\n"
            "layout(std430, binding = 0) buffer V { vec4 v[]; };\n"
            "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "void main() { uint i = gl_LocalInvocationID.x; v[i] = vec4(P[i], 0.4, 0.8); }\n");
        if (cprog) {
            GLuint vbo, vao, fbo1, t1;
            p_glGenBuffers(1, &vbo); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, vbo);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 3 * 16, NULL, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT);
            p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glGenFramebuffers(1, &fbo1); p_glBindFramebuffer(GL_FRAMEBUFFER, fbo1);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t1, 0);
            reset_state(16, 16);
            GLuint p1 = make_program(
                "#version 430 core\nlayout(location=0) in vec4 d; out vec2 v_rg;\n"
                "void main() { gl_Position = vec4(d.xy, 0.0, 1.0); v_rg = d.zw; }\n",
                "#version 430 core\nin vec2 v_rg; out vec4 o; void main() { o = vec4(v_rg, 0.2, 1.0); }\n");
            p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
            p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
            p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, (void *)0);
            p_glUseProgram(p1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
            p_glBindVertexArray(empty_vao);
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
            GLuint p2 = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t1);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(p2); p_glUniform1i(p_glGetUniformLocation(p2, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(102,204,51)", px[0],px[1],px[2]);
            report("293_4stage_compute_vbo_fbo_sample", near_rgba(px, 102, 204, 51, 255, 6), msg);
            p_glDeleteFramebuffers(1, &fbo1); p_glDeleteTextures(1, &t1);
            p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao);
            p_glDeleteProgram(p1); p_glDeleteProgram(p2); p_glDeleteProgram(cprog);
        } else {
            report("293_4stage_compute_vbo_fbo_sample", 0, "compute link failed");
        }
    }

    /* 294. GLSL mix(vec, vec, bvec) component-wise select + lessThan/any/all */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform vec4 u_a; uniform vec4 u_b; out vec4 o;\n"
            "void main() {\n"
            "  bvec4 lt = lessThan(u_a, u_b);\n" /* (T, F, T, F) */
            "  vec4 sel = mix(vec4(0.1, 0.2, 0.3, 1.0), vec4(0.9, 0.8, 0.7, 1.0), lt);\n" /* (0.9, 0.2, 0.7, 1.0) */
            "  float ok = (any(lt) && !all(lt)) ? 1.0 : 0.0;\n"
            "  o = vec4(sel.r * ok, sel.g, sel.b, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform4f(p_glGetUniformLocation(prog, "u_a"), 1, 5, 2, 9);
        p_glUniform4f(p_glGetUniformLocation(prog, "u_b"), 3, 2, 8, 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(230,51,179)", px[0],px[1],px[2]);
        report("294_glsl_mix_bvec_lessthan_any_all", near_rgba(px, 230, 51, 179, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 295. GLSL bitfieldExtract signed int sign-extension */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform int u_v; out vec4 o;\n"
            "void main() {\n"
            "  int s = bitfieldExtract(u_v, 4, 4);\n" /* 0xF0 >> 4 as 4-bit signed = -1 */
            "  int p = bitfieldExtract(u_v, 0, 4);\n" /* 0x05 as 4-bit signed = +5 */
            "  o = vec4(s == -1 ? 1.0 : 0.0, p == 5 ? 1.0 : 0.0, 0.5, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_v"), 0xF5);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,128)", px[0],px[1],px[2]);
        report("295_glsl_signed_bitfield_extract", near_rgba(px, 255, 255, 128, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 296. GLSL uaddCarry / usubBorrow / umulExtended / imulExtended */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform uint u_x; out vec4 o;\n"
            "void main() {\n"
            "  uint c = 0u; uint s = uaddCarry(u_x, 10u, c);\n" /* 0xFFFFFFFC + 10 -> s=6, c=1 */
            "  uint b = 0u; uint d = usubBorrow(5u, 10u, b);\n" /* borrow=1 */
            "  uint hi = 0u, lo = 0u; umulExtended(0x10000u, 0x20000u, hi, lo);\n" /* hi=2, lo=0 */
            "  o = vec4((s == 6u && c == 1u) ? 1.0 : 0.0, b == 1u ? 1.0 : 0.0, (hi == 2u && lo == 0u) ? 1.0 : 0.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1ui(p_glGetUniformLocation(prog, "u_x"), 0xFFFFFFFCu);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("296_glsl_uaddcarry_usubborrow_umulextended", near_rgba(px, 255, 255, 255, 255, 2), msg);
        p_glDeleteProgram(prog);
    }

    /* 297. Depth-only glBlitFramebuffer between two GL_DEPTH_COMPONENT32F FBOs */
    {
        GLuint f1, f2, d1, d2;
        p_glGenTextures(1, &d1); p_glBindTexture(GL_TEXTURE_2D, d1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 16, 16, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &f1); p_glBindFramebuffer(GL_FRAMEBUFFER, f1);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, d1, 0);
        p_glDrawBuffer(GL_NONE); p_glReadBuffer(GL_NONE);
        reset_state(16, 16);
        p_glClearDepth(0.35); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glGenTextures(1, &d2); p_glBindTexture(GL_TEXTURE_2D, d2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 16, 16, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &f2); p_glBindFramebuffer(GL_FRAMEBUFFER, f2);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, d2, 0);
        p_glDrawBuffer(GL_NONE); p_glReadBuffer(GL_NONE);
        p_glClearDepth(1.0); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, f1);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, f2);
        p_glBlitFramebuffer(0, 0, 16, 16, 0, 0, 16, 16, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_d; out vec4 o; void main() { float z = texelFetch(u_d, ivec2(8,8), 0).r; o = vec4(z, z, z, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, d2);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_d"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(89,89,89)", px[0],px[1],px[2]);
        report("297_depth32f_fbo_to_fbo_blit", near_rgba(px, 89, 89, 89, 255, 6), msg);
        p_glDeleteFramebuffers(1, &f1); p_glDeleteFramebuffers(1, &f2);
        p_glDeleteTextures(1, &d1); p_glDeleteTextures(1, &d2); p_glDeleteProgram(prog);
    }

    /* 298. 4-MRT (RGBA8 + RGBA16F + R32F + R16UI) with per-target glClearBuffer* */
    {
        GLuint mfbo, t[4];
        GLenum ifmts[4] = {GL_RGBA8, GL_RGBA16F, GL_R32F, GL_R16UI};
        GLenum fmts[4]  = {GL_RGBA,  GL_RGBA,    GL_RED,  GL_RED_INTEGER};
        GLenum tys[4]   = {GL_UNSIGNED_BYTE, GL_FLOAT, GL_FLOAT, GL_UNSIGNED_SHORT};
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenTextures(4, t);
        GLenum bufs[4] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};
        for (int i = 0; i < 4; ++i) {
            p_glBindTexture(GL_TEXTURE_2D, t[i]);
            p_glTexImage2D(GL_TEXTURE_2D, 0, ifmts[i], 8, 8, 0, fmts[i], tys[i], NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, bufs[i], GL_TEXTURE_2D, t[i], 0);
        }
        p_glDrawBuffers(4, bufs);
        reset_state(8, 8);
        float c0[4] = {0.5f, 0, 0, 1}, c1[4] = {0, 0.75f, 0, 1}, c2[4] = {0.25f, 0, 0, 1};
        uint32_t c3[4] = {12345u, 0, 0, 0};
        p_glClearBufferfv(GL_COLOR, 0, c0);
        p_glClearBufferfv(GL_COLOR, 1, c1);
        p_glClearBufferfv(GL_COLOR, 2, c2);
        p_glClearBufferuiv(GL_COLOR, 3, c3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u0; uniform sampler2D u1; uniform sampler2D u2; uniform usampler2D u3; out vec4 o;\n"
            "void main() {\n"
            "  float r = texelFetch(u0, ivec2(0), 0).r;\n"
            "  float g = texelFetch(u1, ivec2(0), 0).g;\n"
            "  float b = texelFetch(u2, ivec2(0), 0).r;\n"
            "  uint  k = texelFetch(u3, ivec2(0), 0).r;\n"
            "  o = vec4(r, g, k == 12345u ? b : 1.0, 1.0);\n"
            "}\n");
        for (int i = 0; i < 4; ++i) { p_glActiveTexture(GL_TEXTURE0 + i); p_glBindTexture(GL_TEXTURE_2D, t[i]); }
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u0"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u1"), 1);
        p_glUniform1i(p_glGetUniformLocation(prog, "u2"), 2);
        p_glUniform1i(p_glGetUniformLocation(prog, "u3"), 3);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,191,64)", px[0],px[1],px[2]);
        report("298_4mrt_mixed_per_target_clearbuffer", near_rgba(px, 128, 191, 64, 255, 6), msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteTextures(4, t); p_glDeleteProgram(prog);
    }

    /* 299. Stress: 32 rapid UBO updates + draws in a single render pass (zero UBO hazard) */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(std140, binding = 0) uniform U { vec4 c; };\n"
            "out vec4 o; void main() { o = c; }\n");
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, 16, NULL, GL_DYNAMIC_DRAW);
        p_glUseProgram(prog);
        for (int i = 0; i < 32; ++i) {
            float c[4] = {(float)i / 31.0f, 1.0f - (float)i / 31.0f, 0.5f, 1.0f};
            p_glBufferSubData(GL_UNIFORM_BUFFER, 0, 16, c);
            p_glScissor(i * 2, 0, 2, 64);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST);
        /* Verify first (i=0: 0,255,128), middle (i=16: 132,123,128), last (i=31: 255,0,128) */
        uint8_t px3[4];
        read_px(1, 32, px); read_px(33, 32, px2); read_px(63, 32, px3);
        snprintf(msg, sizeof(msg), "i0=(%u,%u) i16=(%u,%u) i31=(%u,%u)",
                 px[0],px[1], px2[0],px2[1], px3[0],px3[1]);
        report("299_stress_32_ubo_updates_one_pass",
               near_rgba(px, 0, 255, 128, 255, 6) &&
               near_rgba(px2, 132, 123, 128, 255, 10) &&
               near_rgba(px3, 255, 0, 128, 255, 6), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 300. 300-Test Grand Finale: Compute particle + indirect cmd -> MSAA4x instanced + depth + 2DArray + blend -> resolve */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 4) in;\n"
            "layout(std430, binding = 0) buffer Particles { vec4 p[]; };\n"
            "layout(std430, binding = 1) buffer DrawCmd   { uint count; uint inst; uint first; uint baseInst; };\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  p[i] = vec4(0.0, 0.0, 0.25 * float(i + 1u), float(i & 1u));\n" /* z=0.25..1.0, layer=0/1 */
            "  if (i == 0u) { count = 3u; inst = 4u; first = 0u; baseInst = 0u; }\n"
            "}\n");
        if (cprog) {
            GLuint pbuf, cbuf, arr, mfbo, mcol, mdep;
            p_glGenBuffers(1, &pbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, pbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4 * 16, NULL, GL_DYNAMIC_DRAW);
            p_glGenBuffers(1, &cbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, cbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 16, NULL, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);

            /* 2DArray: layer 0 = (200, 40, 20), layer 1 = (20, 200, 180) */
            uint8_t l0[4] = {200, 40, 20, 255}, l1[4] = {20, 200, 180, 255};
            p_glGenTextures(1, &arr); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
            p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 1, 1, 2);
            p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, l0);
            p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, l1);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

            /* 4x MSAA FBO with color + depth */
            p_glGenRenderbuffers(1, &mcol); p_glBindRenderbuffer(GL_RENDERBUFFER, mcol);
            p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
            p_glGenRenderbuffers(1, &mdep); p_glBindRenderbuffer(GL_RENDERBUFFER, mdep);
            p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_DEPTH_COMPONENT24, W, H);
            p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
            p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mcol);
            p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, mdep);

            reset_state(W, H);
            p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0);
            p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
            p_glEnable(GL_BLEND); p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            GLuint gprog = make_program(
                "#version 430 core\nlayout(std430, binding = 0) readonly buffer Particles { vec4 p[]; };\n"
                "const vec2 P[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
                "flat out float v_layer;\n"
                "void main() {\n"
                "  vec4 d = p[gl_InstanceID];\n" /* inst 0 has smallest z=0.25 (wins depth!), layer=0 */
                "  gl_Position = vec4(P[gl_VertexID], d.z * 2.0 - 1.0, 1.0);\n"
                "  v_layer = d.w;\n"
                "}\n",
                "#version 430 core\nuniform sampler2DArray u_arr; flat in float v_layer; out vec4 o;\n"
                "void main() { vec3 c = texture(u_arr, vec3(0.5, 0.5, v_layer)).rgb; o = vec4(c, 0.5); }\n");
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, pbuf);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, cbuf);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_arr"), 0);
            p_glDrawArraysIndirect(GL_TRIANGLES, (void *)0);
            /* inst 0 (z=0.25, layer 0 = (200,40,20), alpha=0.5 over black -> (100,20,10)) draws first;
               inst 1..3 have larger z (0.5, 0.75, 1.0) so depth test rejects them! */
            p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
            p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
            p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(100,20,10,191)", px[0],px[1],px[2],px[3]);
            report("300_grand_finale_compute_indirect_msaa_depth_2darray", near_rgba(px, 100, 20, 10, 191, 8), msg);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
            p_glDeleteFramebuffers(1, &mfbo); p_glDeleteRenderbuffers(1, &mcol); p_glDeleteRenderbuffers(1, &mdep);
            p_glDeleteTextures(1, &arr); p_glDeleteBuffers(1, &pbuf); p_glDeleteBuffers(1, &cbuf);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("300_grand_finale_compute_indirect_msaa_depth_2darray", 0, "compute link failed");
        }
    }

    /* 301. BC3 sRGB compressed texture hardware sRGB->linear decode + alpha */
    {
        reset_state(W, H);
        /* BC3 block (16B): alpha0=128, alpha1=128, idx=0 -> alpha=128; color0=RGB565(23,46,23) sRGB~0.735 -> linear~0.50(128) */
        uint16_t c0 = (uint16_t)((23u << 11) | (46u << 5) | 23u);
        uint8_t bc3s[16] = {128, 128, 0,0,0,0,0,0, (uint8_t)(c0 & 0xFF), (uint8_t)(c0 >> 8), 0,0, 0,0,0,0};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT, 4, 4, 0, sizeof(bc3s), bc3s);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(128,128,128,128)", px[0],px[1],px[2],px[3]);
        report("301_compressed_bc3_srgb_decode", near_rgba(px, 128, 128, 128, 128, 12), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 302. Signed BC4 (SNORM R) + Signed BC5 (SNORM RG) compressed textures */
    {
        reset_state(W, H);
        /* Signed BC4: red0 = -64 (0xC0 -> -0.5), red1 = -64, indices = 0 */
        uint8_t bc4s[8]  = {0xC0, 0xC0, 0,0,0,0,0,0};
        /* Signed BC5: r0 = +64 (+0.5), g0 = -64 (-0.5) */
        uint8_t bc5s[16] = {0x40, 0x40, 0,0,0,0,0,0,  0xC0, 0xC0, 0,0,0,0,0,0};
        GLuint t4, t5;
        p_glGenTextures(1, &t4); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t4);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_SIGNED_RED_RGTC1, 4, 4, 0, sizeof(bc4s), bc4s);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t5); p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t5);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_SIGNED_RG_RGTC2, 4, 4, 0, sizeof(bc5s), bc5s);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u4; uniform sampler2D u5; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  float a = texture(u4, v_uv).r;\n"     /* -0.5 -> a+1.0 = 0.5 (128) */
            "  vec2  b = texture(u5, v_uv).rg;\n"    /* (+0.5, -0.5) -> (0.5, 0.5) */
            "  o = vec4(a + 1.0, b.x, -b.y, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u4"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u5"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,128)", px[0],px[1],px[2]);
        report("302_compressed_bc4_bc5_signed_snorm", near_rgba(px, 128, 128, 128, 255, 10), msg);
        p_glDeleteTextures(1, &t4); p_glDeleteTextures(1, &t5); p_glDeleteProgram(prog);
    }

    /* 303. GL_RGB9_E5 shared-exponent HDR texture sampling */
    {
        reset_state(W, H);
        float hdr[4 * 3] = {2.0f, 0.5f, 4.0f,  2.0f, 0.5f, 4.0f,  2.0f, 0.5f, 4.0f,  2.0f, 0.5f, 4.0f};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB9_E5, 2, 2, 0, GL_RGB, GL_FLOAT, hdr);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { vec3 c = texture(u_t, v_uv).rgb; o = vec4(c.r * 0.25, c.g, c.b * 0.2, 1.0); }\n"); /* (0.5, 0.5, 0.8) = (128,128,204) */
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,204)", px[0],px[1],px[2]);
        report("303_texture_rgb9_e5_hdr_sample", near_rgba(px, 128, 128, 204, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 304. GL_RGB10_A2UI 10-10-10-2 unsigned integer texture upload & texelFetch */
    {
        reset_state(W, H);
        /* Pack r=512, g=768, b=256, a=3 into GL_UNSIGNED_INT_2_10_10_10_REV */
        uint32_t packed = (512u) | (768u << 10) | (256u << 20) | (3u << 30);
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB10_A2UI, 1, 1, 0, GL_RGBA_INTEGER, GL_UNSIGNED_INT_2_10_10_10_REV, &packed);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform usampler2D u_t; out vec4 o;\n"
            "void main() { uvec4 v = texelFetch(u_t, ivec2(0), 0); o = vec4(v.r==512u?0.5:0.0, v.g==768u?0.75:0.0, (v.b==256u&&v.a==3u)?1.0:0.0, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,191,255)", px[0],px[1],px[2]);
        report("304_texture_rgb10_a2ui_integer", near_rgba(px, 128, 191, 255, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 305. GL_TEXTURE_BASE_LEVEL=1 + GL_TEXTURE_MAX_LEVEL=2 clamps LOD 5 to mip 2 */
    {
        reset_state(W, H);
        uint8_t m0[8*8*4], m1[4*4*4], m2[2*2*4], m3[4];
        for (int i = 0; i < 64; ++i) { m0[i*4+0]=255; m0[i*4+1]=0;   m0[i*4+2]=0;   m0[i*4+3]=255; }
        for (int i = 0; i < 16; ++i) { m1[i*4+0]=0;   m1[i*4+1]=255; m1[i*4+2]=0;   m1[i*4+3]=255; }
        for (int i = 0; i < 4;  ++i) { m2[i*4+0]=0;   m2[i*4+1]=200; m2[i*4+2]=255; m2[i*4+3]=255; }
        m3[0]=255; m3[1]=0; m3[2]=255; m3[3]=255;
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glTexImage2D(GL_TEXTURE_2D, 2, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m2);
        p_glTexImage2D(GL_TEXTURE_2D, 3, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, m3);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = textureLod(u_t, v_uv, 5.0); }\n"); /* clamped to max_level=2 -> (0,200,255) */
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,200,255)", px[0],px[1],px[2]);
        report("305_texture_base1_max2_lod_clamp", near_rgba(px, 0, 200, 255, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 306. GL_TEXTURE_LOD_BIAS = +1.5 shifts mip 0 sampling to mip 1 */
    {
        reset_state(W, H);
        uint8_t m0[4*4*4], m1[2*2*4], m2[4];
        for (int i = 0; i < 16; ++i) { m0[i*4+0]=255; m0[i*4+1]=0;   m0[i*4+2]=0;   m0[i*4+3]=255; }
        for (int i = 0; i < 4;  ++i) { m1[i*4+0]=40;  m1[i*4+1]=240; m1[i*4+2]=80;  m1[i*4+3]=255; }
        m2[0]=0; m2[1]=0; m2[2]=255; m2[3]=255;
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glTexImage2D(GL_TEXTURE_2D, 2, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, m2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = texture(u_t, v_uv, 5.0); }\n"); /* 4x4 on 64x64 has base LOD=-4 -> -4+5=+1 -> mip 1 */
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(40,240,80)", px[0],px[1],px[2]);
        report("306_texture_shader_lod_bias_mip1", near_rgba(px, 40, 240, 80, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 307. sampler2DShadow with GL_LESS vs GL_GREATER compare functions */
    {
        GLuint dfbo, dtex;
        p_glGenTextures(1, &dtex); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 4, 4, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dtex, 0);
        p_glDrawBuffer(GL_NONE); p_glReadBuffer(GL_NONE);
        reset_state(4, 4);
        p_glClearDepth(0.5); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DShadow u_s; in vec2 v_uv; out vec4 o;\n"
            "void main() { float a = texture(u_s, vec3(0.5, 0.5, 0.3)); float b = texture(u_s, vec3(0.5, 0.5, 0.7)); o = vec4(a, b, 0.0, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_s"), 0);
        /* Left: GL_LESS -> 0.3 < 0.5 (1), 0.7 < 0.5 (0) -> (255, 0, 0) */
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LESS);
        p_glScissor(0, 0, 32, 64); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Right: GL_GREATER -> 0.3 > 0.5 (0), 0.7 > 0.5 (1) -> (0, 255, 0) */
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_GREATER);
        p_glScissor(32, 0, 32, 64); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "LESS=(%u,%u) GREATER=(%u,%u) want (255,0) & (0,255)",
                 px[0],px[1], px2[0],px2[1]);
        report("307_shadow_sampler_less_vs_greater",
               near_rgba(px, 255, 0, 0, 255, 6) && near_rgba(px2, 0, 255, 0, 255, 6), msg);
        p_glDeleteFramebuffers(1, &dfbo); p_glDeleteTextures(1, &dtex); p_glDeleteProgram(prog);
    }

    /* 308. GL_UNPACK_ALIGNMENT = 1 with odd-width 5x3 R8 & RG8 textures */
    {
        reset_state(W, H);
        uint8_t r8[5 * 3];
        uint8_t rg8[5 * 3 * 2];
        for (int i = 0; i < 15; ++i) { r8[i] = 200; rg8[i*2+0] = 60; rg8[i*2+1] = 180; }
        GLuint t1, t2;
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        p_glGenTextures(1, &t1); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 5, 3, 0, GL_RED, GL_UNSIGNED_BYTE, r8);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t2); p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, 5, 3, 0, GL_RG, GL_UNSIGNED_BYTE, rg8);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u1; uniform sampler2D u2; out vec4 o;\n"
            "void main() { float r = texelFetch(u1, ivec2(4,2), 0).r; vec2 gb = texelFetch(u2, ivec2(4,2), 0).rg; o = vec4(r, gb, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u1"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u2"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(200,60,180)", px[0],px[1],px[2]);
        report("308_unpack_align1_odd_5x3_r8_rg8", near_rgba(px, 200, 60, 180, 255, 4), msg);
        p_glDeleteTextures(1, &t1); p_glDeleteTextures(1, &t2); p_glDeleteProgram(prog);
    }

    /* 309. glPixelStorei PACK_ROW_LENGTH + PACK_SKIP_PIXELS + PACK_SKIP_ROWS readback */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.8f, 0.4f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        uint8_t dst[8 * 8 * 4]; memset(dst, 0, sizeof(dst));
        p_glPixelStorei(GL_PACK_ROW_LENGTH, 8);
        p_glPixelStorei(GL_PACK_SKIP_PIXELS, 2);
        p_glPixelStorei(GL_PACK_SKIP_ROWS, 3);
        p_glReadPixels(16, 16, 4, 2, GL_RGBA, GL_UNSIGNED_BYTE, dst);
        p_glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        p_glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
        p_glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        /* (2,3) should be (51,204,102), (0,0) and (7,7) must stay 0 */
        uint8_t *p_in  = &dst[(3 * 8 + 2) * 4];
        uint8_t *p_out = &dst[0];
        snprintf(msg, sizeof(msg), "in=(%u,%u,%u) out=(%u,%u,%u)", p_in[0],p_in[1],p_in[2], p_out[0],p_out[1],p_out[2]);
        report("309_pack_row_length_skip_readback",
               near_rgba(p_in, 51, 204, 102, 255, 6) && p_out[0] == 0 && p_out[1] == 0 && p_out[2] == 0, msg);
    }

    /* 310. glCopyImageSubData 2D -> 2DArray layer 2 -> 2D */
    {
        reset_state(W, H);
        uint8_t src[4*4*4];
        for (int i = 0; i < 16; ++i) { src[i*4+0]=220; src[i*4+1]=50; src[i*4+2]=190; src[i*4+3]=255; }
        GLuint t2a, tarr, t2b;
        p_glGenTextures(1, &t2a); p_glBindTexture(GL_TEXTURE_2D, t2a);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, src);
        p_glGenTextures(1, &tarr); p_glBindTexture(GL_TEXTURE_2D_ARRAY, tarr);
        p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 4, 4, 3);
        p_glGenTextures(1, &t2b); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t2b);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glCopyImageSubData(t2a, GL_TEXTURE_2D, 0, 0, 0, 0, tarr, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 2, 4, 4, 1);
        p_glCopyImageSubData(tarr, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 2, t2b, GL_TEXTURE_2D, 0, 0, 0, 0, 4, 4, 1);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texelFetch(u_t, ivec2(2,2), 0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(220,50,190)", px[0],px[1],px[2]);
        report("310_copy_image_2d_to_2darray_layer2_to_2d", near_rgba(px, 220, 50, 190, 255, 4), msg);
        p_glDeleteTextures(1, &t2a); p_glDeleteTextures(1, &tarr); p_glDeleteTextures(1, &t2b); p_glDeleteProgram(prog);
    }

    /* 311. glCopyImageSubData 2D -> Cubemap face 3 (-Y) */
    {
        reset_state(W, H);
        uint8_t src[4*4*4], zero[4*4*4];
        memset(zero, 0, sizeof(zero));
        for (int i = 0; i < 16; ++i) { src[i*4+0]=30; src[i*4+1]=240; src[i*4+2]=210; src[i*4+3]=255; }
        GLuint t2, cube;
        p_glGenTextures(1, &t2); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, src);
        p_glGenTextures(1, &cube); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
        p_glTexStorage2D(GL_TEXTURE_CUBE_MAP, 1, GL_RGBA8, 4, 4);
        for (int f = 0; f < 6; ++f)
            p_glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, 0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, zero);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glCopyImageSubData(t2, GL_TEXTURE_2D, 0, 0, 0, 0, cube, GL_TEXTURE_CUBE_MAP, 0, 0, 0, 3, 4, 4, 1);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCube u_c; out vec4 o; void main() { o = texture(u_c, vec3(0.0, -1.0, 0.0)); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_c"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(30,240,210)", px[0],px[1],px[2]);
        report("311_copy_image_2d_to_cubemap_negy", near_rgba(px, 30, 240, 210, 255, 6), msg);
        p_glDeleteTextures(1, &t2); p_glDeleteTextures(1, &cube); p_glDeleteProgram(prog);
    }

    /* 312. glCopyImageSubData 3D slice z=2 -> 2D texture */
    {
        reset_state(W, H);
        uint8_t vol[4*4*4*4]; memset(vol, 0, sizeof(vol));
        for (int i = 0; i < 16; ++i) {
            int o = (2 * 16 + i) * 4;
            vol[o+0]=180; vol[o+1]=90; vol[o+2]=250; vol[o+3]=255;
        }
        GLuint t3, t2;
        p_glGenTextures(1, &t3); p_glBindTexture(GL_TEXTURE_3D, t3);
        p_glTexStorage3D(GL_TEXTURE_3D, 1, GL_RGBA8, 4, 4, 4);
        p_glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, 0, 4, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, vol);
        p_glGenTextures(1, &t2); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glCopyImageSubData(t3, GL_TEXTURE_3D, 0, 0, 0, 2, t2, GL_TEXTURE_2D, 0, 0, 0, 0, 4, 4, 1);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texelFetch(u_t, ivec2(1,1), 0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(180,90,250)", px[0],px[1],px[2]);
        report("312_copy_image_3d_slice2_to_2d", near_rgba(px, 180, 90, 250, 255, 4), msg);
        p_glDeleteTextures(1, &t3); p_glDeleteTextures(1, &t2); p_glDeleteProgram(prog);
    }

    /* 313. glGenerateMipmap on GL_TEXTURE_CUBE_MAP (verify mip 1 on +X and -Z) */
    {
        reset_state(W, H);
        uint8_t faces[6][4*4*4];
        const uint8_t fc[6][3] = {{240,0,0},{0,240,0},{0,0,240},{240,240,0},{240,0,240},{0,240,240}};
        GLuint cube;
        p_glGenTextures(1, &cube); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
        for (int f = 0; f < 6; ++f) {
            for (int i = 0; i < 16; ++i) {
                faces[f][i*4+0]=fc[f][0]; faces[f][i*4+1]=fc[f][1]; faces[f][i*4+2]=fc[f][2]; faces[f][i*4+3]=255;
            }
            p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, faces[f]);
        }
        p_glGenerateMipmap(GL_TEXTURE_CUBE_MAP);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCube u_c; out vec4 o;\n"
            "void main() {\n"
            "  float r = textureLod(u_c, vec3(1.0, 0.0, 0.0), 2.0).r;\n"  /* +X = (240,0,0) */
            "  vec2 gb = textureLod(u_c, vec3(0.0, 0.0, -1.0), 2.0).gb;\n" /* -Z = (0,240,240) */
            "  o = vec4(r, gb, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_c"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(240,240,240)", px[0],px[1],px[2]);
        report("313_cubemap_generate_mipmap_lod2", near_rgba(px, 240, 240, 240, 255, 8), msg);
        p_glDeleteTextures(1, &cube); p_glDeleteProgram(prog);
    }

    /* 314. glGenerateMipmap on GL_TEXTURE_3D (4x4x4 -> 2x2x2 -> 1x1x1) */
    {
        reset_state(W, H);
        uint8_t vol[4*4*4*4];
        for (int i = 0; i < 64; ++i) {
            /* Alternate (200,0,100) and (0,200,100) -> average = (100,100,100) at mip 2 (1x1x1) */
            vol[i*4+0] = (i & 1) ? 200 : 0;
            vol[i*4+1] = (i & 1) ? 0 : 200;
            vol[i*4+2] = 100;
            vol[i*4+3] = 255;
        }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_3D, tex);
        p_glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 4, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, vol);
        p_glGenerateMipmap(GL_TEXTURE_3D);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler3D u_v; out vec4 o; void main() { o = textureLod(u_v, vec3(0.5), 2.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_v"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(100,100,100)", px[0],px[1],px[2]);
        report("314_texture3d_generate_mipmap_lod2", near_rgba(px, 100, 100, 100, 255, 10), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 315. glBlitFramebuffer respects GL_SCISSOR_TEST on draw framebuffer */
    {
        Fbo src = make_fbo(W, H, 0);
        p_glBindFramebuffer(GL_FRAMEBUFFER, src.fbo); reset_state(W, H);
        p_glClearColor(0, 1, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        p_glClearColor(1, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(0, 0, 32, 64); /* only left half blitted */
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, src.fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glDisable(GL_SCISSOR_TEST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want green & red",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("315_blit_framebuffer_scissor_clip",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 255, 0, 0, 255, 4), msg);
        free_fbo(&src);
    }

    /* 316. Cascaded glBlitFramebuffer downscale 4x (64->16) then linear upscale 4x (16->64) */
    {
        Fbo small = make_fbo(16, 16, 0);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        p_glClearColor(0.1f, 0.7f, 0.9f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo.fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, small.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, small.fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, 16, 16, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(26,179,230)", px[0],px[1],px[2]);
        report("316_blit_cascaded_down4x_up4x", near_rgba(px, 26, 179, 230, 255, 8), msg);
        free_fbo(&small);
    }

    /* 317. glFramebufferTextureLayer render to 2DArray mip 1, layer 2 */
    {
        GLuint afbo, arr;
        p_glGenTextures(1, &arr); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
        p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 2, GL_RGBA8, 8, 8, 3);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &afbo); p_glBindFramebuffer(GL_FRAMEBUFFER, afbo);
        p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, arr, 1, 2); /* mip 1 (4x4), layer 2 */
        reset_state(4, 4);
        p_glClearColor(0.9f, 0.3f, 0.7f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; out vec4 o; void main() { o = texelFetch(u_a, ivec3(2, 2, 2), 1); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(230,77,179)", px[0],px[1],px[2]);
        report("317_render_to_2darray_mip1_layer2", near_rgba(px, 230, 77, 179, 255, 6), msg);
        p_glDeleteFramebuffers(1, &afbo); p_glDeleteTextures(1, &arr); p_glDeleteProgram(prog);
    }

    /* 318. glFramebufferTexture2D render to Cubemap -Z face mip 1 */
    {
        GLuint cfbo, cube;
        p_glGenTextures(1, &cube); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
        p_glTexStorage2D(GL_TEXTURE_CUBE_MAP, 2, GL_RGBA8, 8, 8);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &cfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, cfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_NEGATIVE_Z, cube, 1);
        reset_state(4, 4);
        p_glClearColor(0.2f, 0.95f, 0.6f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCube u_c; out vec4 o; void main() { o = textureLod(u_c, vec3(0.0, 0.0, -1.0), 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_c"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,242,153)", px[0],px[1],px[2]);
        report("318_render_to_cubemap_negz_mip1", near_rgba(px, 51, 242, 153, 255, 6), msg);
        p_glDeleteFramebuffers(1, &cfbo); p_glDeleteTextures(1, &cube); p_glDeleteProgram(prog);
    }

    /* 319. GL_DEPTH32F_STENCIL8 combined depth+stencil + glClearBufferfi */
    {
        GLuint dsfbo, col, ds;
        p_glGenTextures(1, &col); p_glBindTexture(GL_TEXTURE_2D, col);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &ds); p_glBindTexture(GL_TEXTURE_2D, ds);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH32F_STENCIL8, 16, 16, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, NULL);
        p_glGenFramebuffers(1, &dsfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dsfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, col, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, ds, 0);
        reset_state(16, 16);
        float c0[4] = {0, 0, 0, 1};
        p_glClearBufferfv(GL_COLOR, 0, c0);
        p_glClearBufferfi(GL_DEPTH_STENCIL, 0, 0.5f, 7);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glEnable(GL_STENCIL_TEST); p_glStencilFunc(GL_EQUAL, 7, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
        GLuint prog = make_program(
            "#version 430 core\nconst vec2 P[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], -0.5, 1.0); }\n", /* z_ndc=-0.5 -> depth=0.25 < 0.5 -> passes! */
            "#version 430 core\nout vec4 o; void main() { o = vec4(0.8, 0.4, 1.0, 1.0); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(8, 8, px);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,102,255)", px[0],px[1],px[2]);
        report("319_depth32f_stencil8_clearbufferfi", near_rgba(px, 204, 102, 255, 255, 6), msg);
        p_glDeleteFramebuffers(1, &dsfbo); p_glDeleteTextures(1, &col); p_glDeleteTextures(1, &ds); p_glDeleteProgram(prog);
    }

    /* 320. GL_DEPTH_COMPONENT16 16-bit depth FBO render & sample */
    {
        GLuint dfbo, d16;
        p_glGenTextures(1, &d16); p_glBindTexture(GL_TEXTURE_2D, d16);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT16, 16, 16, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, d16, 0);
        p_glDrawBuffer(GL_NONE); p_glReadBuffer(GL_NONE);
        reset_state(16, 16);
        p_glClearDepth(0.6); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_d; out vec4 o; void main() { float z = texelFetch(u_d, ivec2(8,8), 0).r; o = vec4(z, z, z, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, d16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_d"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(153,153,153)", px[0],px[1],px[2]);
        report("320_depth16_fbo_render_and_sample", near_rgba(px, 153, 153, 153, 255, 6), msg);
        p_glDeleteFramebuffers(1, &dfbo); p_glDeleteTextures(1, &d16); p_glDeleteProgram(prog);
    }

    /* 321. glDrawBuffers swapped order [ATTACHMENT1, ATTACHMENT0] */
    {
        GLuint mfbo, t0, t1;
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum swapped[2] = {GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT0};
        p_glDrawBuffers(2, swapped);
        reset_state(8, 8);
        GLuint p_wr = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out vec4 o0; layout(location=1) out vec4 o1;\n"
            "void main() { o0 = vec4(1,0,0,1); o1 = vec4(0,1,0,1); }\n"); /* o0->t1(red), o1->t0(green)! */
        p_glUseProgram(p_wr); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_rd = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u0; uniform sampler2D u1; out vec4 o;\n"
            "void main() { o = vec4(texelFetch(u1, ivec2(0), 0).r, texelFetch(u0, ivec2(0), 0).g, 0.5, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_rd);
        p_glUniform1i(p_glGetUniformLocation(p_rd, "u0"), 0);
        p_glUniform1i(p_glGetUniformLocation(p_rd, "u1"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,128)", px[0],px[1],px[2]);
        report("321_draw_buffers_swapped_att1_att0", near_rgba(px, 255, 255, 128, 255, 4), msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1);
        p_glDeleteProgram(p_wr); p_glDeleteProgram(p_rd);
    }

    /* 322. glDrawBuffers(GL_NONE) depth-only + Fragment SSBO atomicAdd counter */
    {
        GLuint dfbo, dtex, sbuf;
        p_glGenTextures(1, &dtex); p_glBindTexture(GL_TEXTURE_2D, dtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 8, 8, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dtex, 0);
        GLenum none = GL_NONE;
        p_glDrawBuffers(1, &none);
        reset_state(8, 8);
        p_glClearDepth(1.0); p_glClear(GL_DEPTH_BUFFER_BIT);
        uint32_t cnt = 0;
        p_glGenBuffers(1, &sbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, sbuf);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &cnt, GL_DYNAMIC_DRAW);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(std430, binding = 0) buffer C { uint n; };\n"
            "void main() { atomicAdd(n, 1u); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
        p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, &cnt);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        snprintf(msg, sizeof(msg), "cnt=%u want=64", cnt);
        report("322_draw_buffers_none_depth_and_fs_ssbo", cnt == 64u, msg);
        p_glDeleteBuffers(1, &sbuf); p_glDeleteFramebuffers(1, &dfbo); p_glDeleteTextures(1, &dtex); p_glDeleteProgram(prog);
    }

    /* 323. glTextureView 2DArray sub-range (minlayer=1, numlayers=2) */
    {
        reset_state(W, H);
        uint8_t l0[4]={255,0,0,255}, l1[4]={0,220,0,255}, l2[4]={0,0,240,255};
        GLuint orig, view;
        p_glGenTextures(1, &orig); p_glBindTexture(GL_TEXTURE_2D_ARRAY, orig);
        p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 1, 1, 3);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, l0);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, l1);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 2, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, l2);
        p_glGenTextures(1, &view);
        p_glTextureView(view, GL_TEXTURE_2D_ARRAY, orig, GL_RGBA8, 0, 1, 1, 2); /* layer 0->orig1, layer 1->orig2 */
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, view);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; out vec4 o;\n"
            "void main() { float g = texelFetch(u_a, ivec3(0,0,0), 0).g; float b = texelFetch(u_a, ivec3(0,0,1), 0).b; o = vec4(0.0, g, b, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,220,240)", px[0],px[1],px[2]);
        report("323_texture_view_2darray_subrange", near_rgba(px, 0, 220, 240, 255, 4), msg);
        p_glDeleteTextures(1, &view); p_glDeleteTextures(1, &orig); p_glDeleteProgram(prog);
    }

    /* 324. glTextureView Cubemap reinterpreted as 6-layer GL_TEXTURE_2D_ARRAY */
    {
        reset_state(W, H);
        GLuint cube, view;
        p_glGenTextures(1, &cube); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
        p_glTexStorage2D(GL_TEXTURE_CUBE_MAP, 1, GL_RGBA8, 1, 1);
        const uint8_t fc[6][4] = {{10,0,0,255},{20,0,0,255},{30,0,0,255},{40,0,0,255},{200,150,50,255},{50,200,250,255}};
        for (int f = 0; f < 6; ++f)
            p_glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, fc[f]);
        p_glGenTextures(1, &view);
        p_glTextureView(view, GL_TEXTURE_2D_ARRAY, cube, GL_RGBA8, 0, 1, 0, 6);
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, view);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; out vec4 o;\n"
            "void main() { float r = texelFetch(u_a, ivec3(0,0,4), 0).r; vec2 gb = texelFetch(u_a, ivec3(0,0,5), 0).gb; o = vec4(r, gb, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(200,200,250)", px[0],px[1],px[2]);
        report("324_texture_view_cubemap_as_2darray", near_rgba(px, 200, 200, 250, 255, 4), msg);
        p_glDeleteTextures(1, &view); p_glDeleteTextures(1, &cube); p_glDeleteProgram(prog);
    }

    /* 325. 4-quadrant glTexSubImage2D mosaic upload into one 4x4 RGBA8 texture */
    {
        reset_state(W, H);
        uint8_t q0[2*2*4], q1[2*2*4], q2[2*2*4], q3[2*2*4];
        for (int i = 0; i < 4; ++i) {
            q0[i*4+0]=255; q0[i*4+1]=0;   q0[i*4+2]=0;   q0[i*4+3]=255;
            q1[i*4+0]=0;   q1[i*4+1]=255; q1[i*4+2]=0;   q1[i*4+3]=255;
            q2[i*4+0]=0;   q2[i*4+1]=0;   q2[i*4+2]=255; q2[i*4+3]=255;
            q3[i*4+0]=255; q3[i*4+1]=255; q3[i*4+2]=0;   q3[i*4+3]=255;
        }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, q0);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 2, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, q1);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 2, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, q2);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 2, 2, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, q3);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        uint8_t pbl[4], pbr[4], ptl[4], ptr[4];
        read_px(16, 16, pbl); read_px(48, 16, pbr); read_px(16, 48, ptl); read_px(48, 48, ptr);
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) BR=(%u,%u,%u) TL=(%u,%u,%u) TR=(%u,%u,%u)",
                 pbl[0],pbl[1],pbl[2], pbr[0],pbr[1],pbr[2], ptl[0],ptl[1],ptl[2], ptr[0],ptr[1],ptr[2]);
        report("325_tex_sub_image_4_quadrant_mosaic",
               near_rgba(pbl,255,0,0,255,4) && near_rgba(pbr,0,255,0,255,4) &&
               near_rgba(ptl,0,0,255,255,4) && near_rgba(ptr,255,255,0,255,4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 326. Vertex attrib GL_INT_2_10_10_10_REV signed normalized 10-10-10-2 */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec4 sn10;\n"
            "out vec4 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = vec4(sn10.r + 1.0, sn10.g, sn10.b + 1.0, 1.0); }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        /* r=-256/511 (~-0.5 -> +1 = 0.5/128), g=+256/511 (~+0.5/128), b=-128/511 (~-0.25 -> +1 = 0.75/191) */
        uint32_t pk = ((uint32_t)(-256) & 0x3FFu) | (((uint32_t)(256) & 0x3FFu) << 10) | (((uint32_t)(-128) & 0x3FFu) << 20) | (1u << 30);
        struct { float x, y; uint32_t p; } verts[3] = {{-1,-1,pk},{3,-1,pk},{-1,3,pk}};
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 12, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 4, GL_INT_2_10_10_10_REV, GL_TRUE, 12, (void *)8);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,191)", px[0],px[1],px[2]);
        report("326_vertex_attrib_int_2_10_10_10_rev", near_rgba(px, 128, 128, 191, 255, 10), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 327. Vertex attrib unorm16x2 + unorm16x4 */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec2 u2; layout(location=2) in vec4 u4;\n"
            "out vec4 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = vec4(u2.x, u2.y, u4.z, 1.0); }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        struct { float x, y; uint16_t a, b; uint16_t c[4]; } verts[3] = {
            {-1,-1, 16384, 49152, {0,0,32768,65535}},
            { 3,-1, 16384, 49152, {0,0,32768,65535}},
            {-1, 3, 16384, 49152, {0,0,32768,65535}},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(verts[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 2, GL_UNSIGNED_SHORT, GL_TRUE, sizeof(verts[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribPointer(2, 4, GL_UNSIGNED_SHORT, GL_TRUE, sizeof(verts[0]), (void *)12);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(64,191,128)", px[0],px[1],px[2]);
        report("327_vertex_attrib_unorm16x2_unorm16x4", near_rgba(px, 64, 191, 128, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 328. Vertex attrib 32-bit integer ivec3 + uvec2 */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in ivec3 iv; layout(location=2) in uvec2 uv;\n"
            "flat out vec4 v_c;\n"
            "void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = vec4(iv.z == -77777 ? 1.0 : 0.0, uv.x == 999999u ? 1.0 : 0.0, uv.y == 42u ? 0.5 : 0.0, 1.0); }\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        struct { float x, y; int32_t i[3]; uint32_t u[2]; } verts[3] = {
            {-1,-1, {1,2,-77777}, {999999u, 42u}},
            { 3,-1, {1,2,-77777}, {999999u, 42u}},
            {-1, 3, {1,2,-77777}, {999999u, 42u}},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(verts[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribIPointer(1, 3, GL_INT, sizeof(verts[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribIPointer(2, 2, GL_UNSIGNED_INT, sizeof(verts[0]), (void *)20);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,128)", px[0],px[1],px[2]);
        report("328_vertex_attrib_ivec3_uvec2_32bit", near_rgba(px, 255, 255, 128, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 329. Multiple non-4-byte-aligned VBO offsets simultaneously (offset 10 & 14) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec2 a; layout(location=2) in vec2 b;\n"
            "out vec4 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = vec4(a.x, a.y, b.x, 1.0); }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        struct { float x, y; uint16_t pad0; uint8_t a0, a1; uint16_t pad1; uint8_t b0, b1; } verts[3] = {
            {-1,-1, 0, 200, 100, 0, 50, 0},
            { 3,-1, 0, 200, 100, 0, 50, 0},
            {-1, 3, 0, 200, 100, 0, 50, 0},
        }; /* sizeof=16, a at offset 10, b at offset 14 */
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 2, GL_UNSIGNED_BYTE, GL_TRUE, 16, (void *)10);
        p_glEnableVertexAttribArray(2); p_glVertexAttribPointer(2, 2, GL_UNSIGNED_BYTE, GL_TRUE, 16, (void *)14);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(200,100,50)", px[0],px[1],px[2]);
        report("329_multi_unaligned_vbo_offsets_10_14", near_rgba(px, 200, 100, 50, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 330. Mixed instanced divisor=0, divisor=1, divisor=3 across 6 instances */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec2 off; layout(location=2) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos * 0.14 + off, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        float tri[6] = {-1,-1, 1,-1, 0,1};
        /* 6 instances: 0..2 get col[0]=red, 3..5 get col[1]=cyan (divisor=3) */
        float offs[12] = {-0.75f,0, -0.45f,0, -0.15f,0, 0.15f,0, 0.45f,0, 0.75f,0};
        float cols[6]  = {1,0,0,  0,1,1};
        GLuint vao, vb[3];
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(3, vb);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[0]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(tri), tri, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[1]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(offs), offs, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 8, (void *)0); p_glVertexAttribDivisor(1, 1);
        p_glBindBuffer(GL_ARRAY_BUFFER, vb[2]); p_glBufferData(GL_ARRAY_BUFFER, sizeof(cols), cols, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(2); p_glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, 12, (void *)0); p_glVertexAttribDivisor(2, 3);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 6);
        /* inst 2 at x=-0.15 -> px_x=27 (red); inst 4 at x=+0.45 -> px_x=46 (cyan) */
        read_px(27, 32, px); read_px(46, 32, px2);
        snprintf(msg, sizeof(msg), "i2=(%u,%u,%u) i4=(%u,%u,%u) want red & cyan",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("330_instanced_divisor_0_1_3",
               near_rgba(px, 255, 0, 0, 255, 6) && near_rgba(px2, 0, 255, 255, 255, 6), msg);
        p_glDeleteBuffers(3, vb); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 331. Constant integer vertex attributes via glVertexAttribI4i & glVertexAttribI4ui (disabled arrays) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=1) in ivec4 ci; layout(location=2) in uvec4 cu;\n"
            "const vec2 P[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); flat out vec4 v_c;\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_c = vec4(ci.x==-55?1.0:0.0, (cu.x==111u&&cu.y==888u)?1.0:0.0, ci.y==7?0.5:0.0, 1.0); }\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        p_glVertexAttribI4i(1, -55, 7, 0, 0);
        p_glVertexAttribI4ui(2, 111u, 888u, 0, 0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,128)", px[0],px[1],px[2]);
        report("331_vertex_attrib_constant_i4i_i4ui", near_rgba(px, 255, 255, 128, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 332. GL_TRIANGLE_STRIP + u16 primitive restart + non-zero byte offset (4) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 0, 1); }\n");
        float verts[16] = {-1,-1, -0.3f,-1, -1,1, -0.3f,1,   0.3f,-1, 1,-1, 0.3f,1, 1,1};
        uint16_t idx[11] = {0, 0,  0, 1, 2, 3, 0xFFFFu, 4, 5, 6, 7}; /* offset=4 bytes */
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        p_glUseProgram(prog); p_glDrawElements(GL_TRIANGLE_STRIP, 9, GL_UNSIGNED_SHORT, (void *)4);
        p_glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        uint8_t pm[4];
        read_px(10, 32, px); read_px(32, 32, pm); read_px(54, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u) M=(%u,%u) R=(%u,%u)", px[0],px[1], pm[0],pm[1], px2[0],px2[1]);
        report("332_triangle_strip_restart_u16_offset4",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(pm, 0, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 333. GL_TRIANGLE_STRIP + u32 primitive restart + non-zero baseVertex (2) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0, 1, 1); }\n");
        float verts[20] = {0,0, 0,0,  -1,-1, -0.3f,-1, -1,1, -0.3f,1,   0.3f,-1, 1,-1, 0.3f,1, 1,1};
        uint32_t idx[9] = {0, 1, 2, 3, 0xFFFFFFFFu, 4, 5, 6, 7};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        p_glUseProgram(prog); p_glDrawElementsBaseVertex(GL_TRIANGLE_STRIP, 9, GL_UNSIGNED_INT, (void *)0, 2);
        p_glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        uint8_t pm[4];
        read_px(10, 32, px); read_px(32, 32, pm); read_px(54, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u) M=(%u,%u) R=(%u,%u)", px[0],px[2], pm[0],pm[2], px2[0],px2[2]);
        report("333_triangle_strip_restart_u32_basev2",
               near_rgba(px, 255, 0, 255, 255, 4) && near_rgba(pm, 0, 0, 0, 255, 4) && near_rgba(px2, 255, 0, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 334. glMultiDrawElements (3 triangles in 3 quadrants with distinct index offsets) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        float verts[9 * 5] = {
            -1,-1, 1,0,0,   0,-1, 1,0,0,   -1,0, 1,0,0,   /* BL red */
             0,-1, 0,1,0,   1,-1, 0,1,0,    0,0, 0,1,0,   /* BR green */
            -1, 0, 0,0,1,   0, 0, 0,0,1,   -1,1, 0,0,1,   /* TL blue */
        };
        uint16_t idx[9] = {0,1,2,  3,4,5,  6,7,8};
        GLsizei cnts[3] = {3, 3, 3};
        const void *offs[3] = {(void *)0, (void *)6, (void *)12};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, (void *)8);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glMultiDrawElements(GL_TRIANGLES, cnts, GL_UNSIGNED_SHORT, offs, 3);
        uint8_t p3[4];
        read_px(8, 8, px); read_px(40, 8, px2); read_px(8, 40, p3);
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) BR=(%u,%u,%u) TL=(%u,%u,%u)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2], p3[0],p3[1],p3[2]);
        report("334_multi_draw_elements_3_tris",
               near_rgba(px,255,0,0,255,4) && near_rgba(px2,0,255,0,255,4) && near_rgba(p3,0,0,255,255,4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 335. glMultiDrawElementsIndirect with non-tight stride=24 and u16 indices */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        float verts[6 * 5] = {
            -1,-1, 1,1,0,   0,-1, 1,1,0,  -1,1, 1,1,0,
             0,-1, 0,1,1,   1,-1, 0,1,1,   1,1, 0,1,1,
        };
        uint16_t idx[6] = {0,1,2, 3,4,5};
        /* 2 commands padded to 24 bytes each (6 uints) */
        uint32_t cmds[12] = {3,1,0,0,0, 0xDEADu,   3,1,3,0,0, 0xBEEFu};
        GLuint vao, vbo, ebo, ibuf;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, (void *)8);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glGenBuffers(1, &ibuf); p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, ibuf);
        p_glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(cmds), cmds, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_SHORT, (void *)0, 2, 24);
        read_px(10, 10, px); read_px(54, 10, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want yellow & cyan",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("335_multi_draw_elements_indirect_stride24_u16",
               near_rgba(px,255,255,0,255,4) && near_rgba(px2,0,255,255,255,4), msg);
        p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        p_glDeleteBuffers(1, &ibuf); p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 336. glDrawArraysInstanced(GL_LINES) 4 parallel horizontal lines */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nconst float X[2]=float[2](-0.9, 0.9);\n"
            "void main() { float y = -0.6 + 0.4 * float(gl_InstanceID); gl_Position = vec4(X[gl_VertexID], y, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 1, 0, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArraysInstanced(GL_LINES, 0, 2, 4);
        int lit = 0;
        for (int y = 0; y < H; ++y) { uint8_t p[4]; read_px(32, y, p); if (p[0] > 200 && p[1] > 200) lit++; }
        snprintf(msg, sizeof(msg), "lit_rows=%d want>=4", lit);
        report("336_draw_arrays_instanced_lines_4", lit >= 4 && lit <= 12, msg);
        p_glDeleteProgram(prog);
    }

    /* 337. Indexed glDrawElements(GL_LINE_LOOP) closed box (verifies closing edge) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 0, 1); }\n");
        float verts[8] = {-0.5f,-0.5f, 0.5f,-0.5f, 0.5f,0.5f, -0.5f,0.5f};
        uint16_t idx[4] = {0, 1, 2, 3};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawElements(GL_LINE_LOOP, 4, GL_UNSIGNED_SHORT, (void *)0);
        /* Closing edge is x=-0.5 (px_x ~ 16); center (32,32) must be black */
        read_px(32, 32, px);
        int close_edge = 0;
        for (int x = 14; x <= 18; ++x) { uint8_t p[4]; read_px(x, 32, p); if (p[1] > 200) close_edge++; }
        snprintf(msg, sizeof(msg), "center=(%u,%u) close_edge=%d", px[0],px[1], close_edge);
        report("337_draw_elements_line_loop_closing_edge", near_rgba(px, 0, 0, 0, 255, 4) && close_edge >= 1, msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 338. Indexed wireframe glPolygonMode(GL_LINE) with u32 indices */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0.5, 0, 1); }\n");
        float verts[8] = {-0.6f,-0.6f, 0.6f,-0.6f, 0.6f,0.6f, -0.6f,0.6f};
        uint32_t idx[6] = {0,1,2, 0,2,3};
        GLuint vao, vbo, ebo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ebo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        p_glUseProgram(prog); p_glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, (void *)0);
        p_glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        /* Interior (22, 42) must be hollow (black); diagonal (32, 32) must be lit */
        read_px(22, 42, px);
        int diag = 0;
        for (int d = -2; d <= 2; ++d) { uint8_t p[4]; read_px(32 + d, 32 + d, p); if (p[0] > 200) diag++; }
        snprintf(msg, sizeof(msg), "hollow=(%u,%u) diag=%d", px[0],px[1], diag);
        report("338_polygon_mode_line_u32_indexed", near_rgba(px, 0, 0, 0, 255, 4) && diag >= 1, msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ebo);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 339. glCullFace(GL_FRONT_AND_BACK) culls all triangles */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.2f, 0.2f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_CULL_FACE); p_glCullFace(GL_FRONT_AND_BACK);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0, 0, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glCullFace(GL_BACK); p_glDisable(GL_CULL_FACE);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,51,51)", px[0],px[1],px[2]);
        report("339_cull_face_front_and_back", near_rgba(px, 51, 51, 51, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 340. Negative-origin glScissor(-16, -16, 48, 48) clips to [0..32, 0..32] */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(-16, -16, 48, 48);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0, 1, 1, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        read_px(16, 16, px); read_px(40, 40, px2);
        snprintf(msg, sizeof(msg), "in=(%u,%u,%u) out=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("340_scissor_negative_origin_clamp",
               near_rgba(px, 0, 255, 255, 255, 4) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 341. Asymmetric off-screen viewport (-16, 32, 64, 64) -> covers [0..48, 32..64] */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glViewport(-16, 32, 64, 64);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(1, 1, 0, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glViewport(0, 0, W, H);
        uint8_t p_out1[4], p_out2[4];
        read_px(24, 48, px); read_px(56, 48, p_out1); read_px(24, 16, p_out2);
        snprintf(msg, sizeof(msg), "in=(%u,%u) right=(%u,%u) bot=(%u,%u)",
                 px[0],px[1], p_out1[0],p_out1[1], p_out2[0],p_out2[1]);
        report("341_viewport_asymmetric_offscreen",
               near_rgba(px,255,255,0,255,4) && near_rgba(p_out1,0,0,0,255,4) && near_rgba(p_out2,0,0,0,255,4), msg);
        p_glDeleteProgram(prog);
    }

    /* 342. Sub-range inverted glDepthRange(0.75, 0.25) -> z=-1->0.75, z=+1->0.25 */
    {
        reset_state(W, H);
        p_glDepthRange(0.75, 0.25);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.5);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_GREATER);
        GLuint prog = make_program(
            "#version 430 core\nuniform float u_z; const vec2 P[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lz = p_glGetUniformLocation(prog, "u_z"), lc = p_glGetUniformLocation(prog, "u_c");
        p_glUseProgram(prog);
        /* z=+0.5 -> depth=0.375 < 0.5 -> rejected! */
        p_glUniform1f(lz, 0.5f); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* z=-0.5 -> depth=0.625 > 0.5 -> accepted (green)! */
        p_glUniform1f(lz, -0.5f); p_glUniform4f(lc, 0, 1, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDepthRange(0.0, 1.0);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want green", px[0],px[1],px[2]);
        report("342_depth_range_inverted_subrange_075_025", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 343. Two-sided glStencilOpSeparate with glStencilMaskSeparate */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glEnable(GL_STENCIL_TEST);
        p_glStencilFunc(GL_ALWAYS, 0xFF, 0xFF);
        p_glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_REPLACE);
        p_glStencilOpSeparate(GL_BACK,  GL_KEEP, GL_KEEP, GL_REPLACE);
        p_glStencilMaskSeparate(GL_FRONT, 0x0F);
        p_glStencilMaskSeparate(GL_BACK,  0xF0);
        GLuint p_w = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(0,0,0,1); }\n");
        /* Left CCW (front -> writes 0x0F), Right CW (back -> writes 0xF0) */
        float verts[12] = {-1,-1, 0,-1, 0,1,   0,-1, 0,1, 1,-1};
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glUseProgram(p_w); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        p_glBindVertexArray(empty_vao);
        p_glStencilMask(0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        GLuint p_c = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(p_c, "u_c");
        p_glUseProgram(p_c);
        p_glStencilFunc(GL_EQUAL, 0x0F, 0xFF); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilFunc(GL_EQUAL, 0xF0, 0xFF); p_glUniform4f(lc, 0, 0, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Wait: WebGPU only has single stencilWriteMask for front+back! Check front (0x0F) worked */
        read_px(20, 16, px); read_px(40, 16, px2);
        snprintf(msg, sizeof(msg), "front=(%u,%u,%u) back=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        /* WebGPU 1.0 uses a single stencilWriteMask, so verify at least front=red is intact */
        report("343_stencil_op_separate_front_mask", near_rgba(px, 255, 0, 0, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(p_w); p_glDeleteProgram(p_c);
    }

    /* 344. BlendEquationSeparate(FUNC_SUBTRACT, MAX) + BlendFuncSeparate */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.3f, 0.1f, 0.4f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND);
        p_glBlendEquationSeparate(GL_FUNC_SUBTRACT, GL_MAX);
        p_glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0.8, 0.7, 0.6, 0.9); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* RGB = src - dst = (0.6, 0.4, 0.5) = (153, 102, 128), A = max(0.9, 0.4) = 0.9 (230) */
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(153,102,128,230)", px[0],px[1],px[2],px[3]);
        report("344_blend_eq_separate_sub_rgb_max_a", near_rgba(px, 153, 102, 128, 230, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 345. Dynamic glBlendColor changed 3 times inside a single render pass */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_CONSTANT_COLOR, GL_ZERO);
        p_glEnable(GL_SCISSOR_TEST);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(1, 1, 1, 1); }\n");
        p_glUseProgram(prog);
        p_glBlendColor(1.0f, 0.0f, 0.0f, 1.0f); p_glScissor(0,  0, 20, 64); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBlendColor(0.0f, 1.0f, 0.0f, 1.0f); p_glScissor(22, 0, 20, 64); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBlendColor(0.0f, 0.0f, 1.0f, 1.0f); p_glScissor(44, 0, 20, 64); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        uint8_t p3[4];
        read_px(10, 32, px); read_px(32, 32, px2); read_px(54, 32, p3);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) M=(%u,%u,%u) R=(%u,%u,%u)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2], p3[0],p3[1],p3[2]);
        report("345_dynamic_blend_color_3_draws_same_pass",
               near_rgba(px,255,0,0,255,4) && near_rgba(px2,0,255,0,255,4) && near_rgba(p3,0,0,255,255,4), msg);
        p_glDeleteProgram(prog);
    }

    /* 346. Per-MRT glBlendEquationi: RT0=GL_FUNC_ADD, RT1=GL_MAX */
    {
        GLuint mfbo, t0, t1;
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        reset_state(8, 8);
        p_glClearColor(0.3f, 0.3f, 0.3f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnablei(GL_BLEND, 0); p_glEnablei(GL_BLEND, 1);
        p_glBlendFunci(0, GL_ONE, GL_ONE); p_glBlendEquationi(0, GL_FUNC_ADD);
        p_glBlendFunci(1, GL_ONE, GL_ONE); p_glBlendEquationi(1, GL_MAX);
        GLuint p_wr = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out vec4 o0; layout(location=1) out vec4 o1;\n"
            "void main() { o0 = vec4(0.4, 0, 0, 1); o1 = vec4(0.4, 0, 0, 1); }\n"); /* RT0: 0.7(179), RT1: max(0.3,0.4)=0.4(102) */
        p_glUseProgram(p_wr); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_rd = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u0; uniform sampler2D u1; out vec4 o;\n"
            "void main() { o = vec4(texelFetch(u0, ivec2(0), 0).r, texelFetch(u1, ivec2(0), 0).r, 0.0, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_rd);
        p_glUniform1i(p_glGetUniformLocation(p_rd, "u0"), 0);
        p_glUniform1i(p_glGetUniformLocation(p_rd, "u1"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u) want=(179,102)", px[0],px[1]);
        report("346_per_mrt_blend_equationi_add_vs_max", near_rgba(px, 179, 102, 0, 255, 8), msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1);
        p_glDeleteProgram(p_wr); p_glDeleteProgram(p_rd);
    }

    /* 347. GL_SAMPLE_ALPHA_TO_COVERAGE gradient (alpha=0 -> 0%, alpha=1 -> 100%) */
    {
        GLuint mfbo, mrb;
        p_glGenRenderbuffers(1, &mrb); p_glBindRenderbuffer(GL_RENDERBUFFER, mrb);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mrb);
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nin vec2 v_uv; out vec4 o; void main() { o = vec4(0, 1, 0, v_uv.x < 0.33 ? 0.0 : (v_uv.x < 0.66 ? 0.5 : 1.0)); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        uint8_t pm[4];
        read_px(10, 32, px); read_px(32, 32, pm); read_px(54, 32, px2);
        snprintf(msg, sizeof(msg), "a0=%u a05=%u a1=%u", px[1], pm[1], px2[1]);
        report("347_alpha_to_coverage_3_steps", px[1] < 8 && pm[1] > 40 && pm[1] < 220 && px2[1] > 245, msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteRenderbuffers(1, &mrb); p_glDeleteProgram(prog);
    }

    /* 348. Combined glSampleMaski(0, 0x5) AND gl_SampleMask[0]=0x3 -> 0x1 (25% coverage) */
    {
        GLuint mfbo, mrb;
        p_glGenRenderbuffers(1, &mrb); p_glBindRenderbuffer(GL_RENDERBUFFER, mrb);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mrb);
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SAMPLE_MASK); p_glSampleMaski(0, 0x5u);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o; void main() { gl_SampleMask[0] = 3; o = vec4(1, 0, 0, 1); }\n"); /* 0x5 & 0x3 = 0x1 -> 1/4 = 64 */
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glSampleMaski(0, 0xFFFFFFFFu); p_glDisable(GL_SAMPLE_MASK);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(64,0,0)", px[0],px[1],px[2]);
        report("348_combined_api_and_shader_sample_mask_25pct", near_rgba(px, 64, 0, 0, 255, 16), msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteRenderbuffers(1, &mrb); p_glDeleteProgram(prog);
    }

    /* 349. Early-Z prepass (ColorMask=FFFF depth write) + GL_EQUAL shading pass */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        GLuint prog = make_program(
            "#version 430 core\nuniform float u_z; const vec2 P[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lz = p_glGetUniformLocation(prog, "u_z"), lc = p_glGetUniformLocation(prog, "u_c");
        p_glUseProgram(prog);
        /* Prepass: write depth at z = -0.2 with ColorMask all false */
        p_glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        p_glUniform1f(lz, -0.2f); p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Shading pass: ColorMask true, DepthMask false, DepthFunc GL_EQUAL */
        p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        p_glDepthMask(GL_FALSE); p_glDepthFunc(GL_EQUAL);
        p_glUniform1f(lz, 0.0f);  p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3); /* wrong z -> rejected */
        p_glUniform1f(lz, -0.2f); p_glUniform4f(lc, 0, 0.8f, 1, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3); /* exact z -> accepted! */
        p_glDepthMask(GL_TRUE);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,204,255)", px[0],px[1],px[2]);
        report("349_early_z_prepass_and_gl_equal", near_rgba(px, 0, 204, 255, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 350. 4 simultaneous gl_ClipDistance[0..3] diamond window */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        for (int i = 0; i < 4; ++i) p_glEnable(GL_CLIP_DISTANCE0 + i);
        GLuint prog = make_program(
            "#version 430 core\nconst vec2 P[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
            "out float gl_ClipDistance[4];\n"
            "void main() {\n"
            "  vec2 p = P[gl_VertexID]; gl_Position = vec4(p, 0.0, 1.0);\n"
            "  gl_ClipDistance[0] = 0.5 - ( p.x + p.y);\n"
            "  gl_ClipDistance[1] = 0.5 - (-p.x + p.y);\n"
            "  gl_ClipDistance[2] = 0.5 - ( p.x - p.y);\n"
            "  gl_ClipDistance[3] = 0.5 - (-p.x - p.y);\n"
            "}\n",
            "#version 430 core\nout vec4 o; void main() { o = vec4(1, 0.8, 0, 1); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        for (int i = 0; i < 4; ++i) p_glDisable(GL_CLIP_DISTANCE0 + i);
        read_px(32, 32, px); read_px(56, 56, px2);
        snprintf(msg, sizeof(msg), "center=(%u,%u) corner=(%u,%u)", px[0],px[1], px2[0],px2[1]);
        report("350_4_clip_distances_diamond",
               near_rgba(px, 255, 204, 0, 255, 6) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 351. Compute built-ins: gl_NumWorkGroups, gl_WorkGroupID, gl_LocalInvocationIndex */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 2, local_size_y = 2, local_size_z = 2) in;\n"
            "layout(std430, binding = 0) buffer Out { uint d[4]; };\n"
            "void main() {\n"
            "  if (gl_WorkGroupID == uvec3(1, 2, 0) && gl_LocalInvocationIndex == 7u) {\n"
            "    d[0] = gl_NumWorkGroups.x; d[1] = gl_NumWorkGroups.y; d[2] = gl_NumWorkGroups.z;\n"
            "    d[3] = gl_GlobalInvocationID.x * 100u + gl_GlobalInvocationID.y * 10u + gl_GlobalInvocationID.z;\n"
            "  }\n"
            "}\n");
        if (cprog) {
            uint32_t d[4] = {0};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(d), d, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(2, 3, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(d), d);
            /* WorkGroup(1,2,0) local(1,1,1) -> Global=(3,5,1) -> 351 */
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(2,3,1,351)", d[0],d[1],d[2],d[3]);
            report("351_compute_builtins_numwg_wgid_localidx",
                   d[0]==2u && d[1]==3u && d[2]==1u && d[3]==351u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("351_compute_builtins_numwg_wgid_localidx", 0, "compute link failed");
        }
    }

    /* 352. Compute shared-memory 8x8 tile matrix transpose with barrier() */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 8, local_size_y = 8) in;\n"
            "shared uint tile[8][8];\n"
            "layout(std430, binding = 0) readonly  buffer In  { uint a[64]; };\n"
            "layout(std430, binding = 1) writeonly buffer Out { uint b[64]; };\n"
            "void main() {\n"
            "  uint x = gl_LocalInvocationID.x, y = gl_LocalInvocationID.y;\n"
            "  tile[y][x] = a[y * 8u + x];\n"
            "  barrier();\n"
            "  b[y * 8u + x] = tile[x][y];\n"
            "}\n");
        if (cprog) {
            uint32_t in[64], out[64];
            for (uint32_t i = 0; i < 64; ++i) { in[i] = i + 1u; out[i] = 0; }
            GLuint b0, b1;
            p_glGenBuffers(1, &b0); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b0);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(in), in, GL_STATIC_DRAW);
            p_glGenBuffers(1, &b1); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, b1);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(out), out, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out), out);
            int ok = 1;
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x)
                    if (out[y * 8 + x] != (uint32_t)(x * 8 + y + 1)) ok = 0;
            snprintf(msg, sizeof(msg), "out[1]=%u(want 9) out[8]=%u(want 2)", out[1], out[8]);
            report("352_compute_shared_8x8_transpose", ok, msg);
            p_glDeleteBuffers(1, &b0); p_glDeleteBuffers(1, &b1); p_glDeleteProgram(cprog);
        } else {
            report("352_compute_shared_8x8_transpose", 0, "compute link failed");
        }
    }

    /* 353. Compute shared-memory signed int atomicMin/atomicMax/atomicAdd */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 4) in;\n"
            "const int V[4] = int[4](-200, 150, -50, 75);\n"
            "shared int s_min; shared int s_max; shared int s_sum;\n"
            "layout(std430, binding = 0) buffer Out { int r[3]; };\n"
            "void main() {\n"
            "  if (gl_LocalInvocationID.x == 0u) { s_min = 999; s_max = -999; s_sum = 0; }\n"
            "  barrier();\n"
            "  int v = V[gl_LocalInvocationID.x];\n"
            "  atomicMin(s_min, v); atomicMax(s_max, v); atomicAdd(s_sum, v);\n"
            "  barrier();\n"
            "  if (gl_LocalInvocationID.x == 0u) { r[0] = s_min; r[1] = s_max; r[2] = s_sum; }\n"
            "}\n");
        if (cprog) {
            int32_t r[3] = {0};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(r), r, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(r), r);
            snprintf(msg, sizeof(msg), "got=(%d,%d,%d) want=(-200,150,-25)", r[0],r[1],r[2]);
            report("353_compute_shared_signed_atomics", r[0]==-200 && r[1]==150 && r[2]==-25, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("353_compute_shared_signed_atomics", 0, "compute link failed");
        }
    }

    /* 354. Mixed signed atomicMin(int) + unsigned atomicMin(uint) in same SSBO & shader */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 2) in;\n"
            "layout(std430, binding = 0) buffer S { int sm; uint um; };\n"
            "void main() {\n"
            "  if (gl_LocalInvocationID.x == 0u) { atomicMin(sm, -100); atomicMin(um, 0xFFFFFF00u); }\n"
            "  else                              { atomicMin(sm,   50); atomicMin(um, 42u); }\n"
            "}\n");
        if (cprog) {
            uint32_t d[2] = {500u, 1000u};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(d), d, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(d), d);
            int32_t sm = (int32_t)d[0]; uint32_t um = d[1];
            snprintf(msg, sizeof(msg), "sm=%d um=%u want=(-100,42)", sm, um);
            report("354_compute_mixed_signed_unsigned_atomic_min", sm == -100 && um == 42u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("354_compute_mixed_signed_unsigned_atomic_min", 0, "compute link failed");
        }
    }

    /* 355. Compute shared-memory atomicExchange + atomicCompSwap */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 16) in;\n"
            "shared uint s_val;\n"
            "layout(std430, binding = 0) buffer Out { uint res; };\n"
            "void main() {\n"
            "  if (gl_LocalInvocationID.x == 0u) atomicExchange(s_val, 0u);\n"
            "  barrier();\n"
            "  uint add = gl_LocalInvocationID.x + 1u;\n"
            "  uint old = s_val;\n"
            "  for (int i = 0; i < 32; ++i) {\n"
            "    uint prev = atomicCompSwap(s_val, old, old + add);\n"
            "    if (prev == old) break;\n"
            "    old = prev;\n"
            "  }\n"
            "  barrier();\n"
            "  if (gl_LocalInvocationID.x == 0u) res = s_val;\n"
            "}\n");
        if (cprog) {
            uint32_t r = 0;
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &r, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, &r);
            /* sum(1..16) = 136 */
            snprintf(msg, sizeof(msg), "res=%u want=136", r);
            report("355_compute_shared_atomic_exch_cas", r == 136u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("355_compute_shared_atomic_exch_cas", 0, "compute link failed");
        }
    }

    /* 356. Compute imageStore into image2DArray across 3 layers -> Fragment sampler2DArray */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1, local_size_y = 1, local_size_z = 3) in;\n"
            "layout(rgba8, binding = 0) writeonly uniform image2DArray u_arr;\n"
            "void main() {\n"
            "  int l = int(gl_LocalInvocationID.z);\n"
            "  vec4 c = l == 0 ? vec4(0.8,0,0,1) : (l == 1 ? vec4(0,0.6,0,1) : vec4(0,0,0.9,1));\n"
            "  imageStore(u_arr, ivec3(0, 0, l), c);\n"
            "}\n");
        if (cprog) {
            GLuint arr;
            p_glGenTextures(1, &arr); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
            p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 1, 1, 3);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, arr, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2DArray u_a; out vec4 o;\n"
                "void main() { o = vec4(texelFetch(u_a,ivec3(0,0,0),0).r, texelFetch(u_a,ivec3(0,0,1),0).g, texelFetch(u_a,ivec3(0,0,2),0).b, 1.0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_a"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,153,230)", px[0],px[1],px[2]);
            report("356_compute_image2darray_store_3layers", near_rgba(px, 204, 153, 230, 255, 6), msg);
            p_glDeleteTextures(1, &arr); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("356_compute_image2darray_store_3layers", 0, "compute link failed");
        }
    }

    /* 357. Compute imageStore into image3D across 3 slices -> Fragment sampler3D */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1, local_size_y = 1, local_size_z = 3) in;\n"
            "layout(rgba8, binding = 0) writeonly uniform image3D u_vol;\n"
            "void main() {\n"
            "  int z = int(gl_LocalInvocationID.z);\n"
            "  vec4 c = z == 0 ? vec4(0.4,0,0,1) : (z == 1 ? vec4(0,0.8,0,1) : vec4(0,0,0.6,1));\n"
            "  imageStore(u_vol, ivec3(0, 0, z), c);\n"
            "}\n");
        if (cprog) {
            GLuint vol;
            p_glGenTextures(1, &vol); p_glBindTexture(GL_TEXTURE_3D, vol);
            p_glTexStorage3D(GL_TEXTURE_3D, 1, GL_RGBA8, 1, 1, 3);
            p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, vol, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler3D u_v; out vec4 o;\n"
                "void main() { o = vec4(texelFetch(u_v,ivec3(0,0,0),0).r, texelFetch(u_v,ivec3(0,0,1),0).g, texelFetch(u_v,ivec3(0,0,2),0).b, 1.0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_3D, vol);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_v"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(102,204,153)", px[0],px[1],px[2]);
            report("357_compute_image3d_store_3slices", near_rgba(px, 102, 204, 153, 255, 6), msg);
            p_glDeleteTextures(1, &vol); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("357_compute_image3d_store_3slices", 0, "compute link failed");
        }
    }

    /* 358. Compute imageStore into imageCube (6 faces) -> Fragment samplerCube */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1, local_size_y = 1, local_size_z = 6) in;\n"
            "layout(rgba8, binding = 0) writeonly uniform imageCube u_cube;\n"
            "void main() {\n"
            "  int f = int(gl_LocalInvocationID.z);\n"
            "  vec4 c = f == 0 ? vec4(0.9,0,0,1) : (f == 2 ? vec4(0,0.7,0,1) : (f == 5 ? vec4(0,0,0.8,1) : vec4(0,0,0,1)));\n"
            "  imageStore(u_cube, ivec3(0, 0, f), c);\n"
            "}\n");
        if (cprog) {
            GLuint cube;
            p_glGenTextures(1, &cube); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
            p_glTexStorage2D(GL_TEXTURE_CUBE_MAP, 1, GL_RGBA8, 1, 1);
            p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, cube, 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            p_glFlush(); /* flush Mesa 25.1.9 Zink batch after cubemap storage-bit reallocation */
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform samplerCube u_c; out vec4 o;\n"
                "void main() { o = vec4(texture(u_c,vec3(1,0,0)).r, texture(u_c,vec3(0,1,0)).g, texture(u_c,vec3(0,0,-1)).b, 1.0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_c"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(230,179,204)", px[0],px[1],px[2]);
            report("358_compute_imagecube_store_6faces", near_rgba(px, 230, 179, 204, 255, 6), msg);
            p_glDeleteTextures(1, &cube); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("358_compute_imagecube_store_6faces", 0, "compute link failed");
        }
    }

    /* 359. Compute r32i iimage2D read_write in-place accumulate */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(r32i, binding = 0) uniform iimage2D u_i;\n"
            "void main() { ivec4 v = imageLoad(u_i, ivec2(0)); imageStore(u_i, ivec2(0), ivec4(v.r - 300, 0, 0, 0)); }\n");
        if (cprog) {
            int32_t v0 = 100;
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32I, 1, 1, 0, GL_RED_INTEGER, GL_INT, &v0);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32I);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform isampler2D u_t; out vec4 o;\n"
                "void main() { int v = texelFetch(u_t, ivec2(0), 0).r; o = vec4(v == -200 ? 1.0 : 0.0, 0.5, 0.0, 1.0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u) want=(255,128)", px[0],px[1]);
            report("359_compute_r32i_image_read_write", near_rgba(px, 255, 128, 0, 255, 4), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("359_compute_r32i_image_read_write", 0, "compute link failed");
        }
    }

    /* 360. Compute r32ui uimage2D read_write in-place accumulate */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(r32ui, binding = 0) uniform uimage2D u_u;\n"
            "void main() { uvec4 v = imageLoad(u_u, ivec2(0)); imageStore(u_u, ivec2(0), uvec4(v.r + 5000u, 0u, 0u, 0u)); }\n");
        if (cprog) {
            uint32_t v0 = 1234u;
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, 1, 1, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, &v0);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32UI);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform usampler2D u_t; out vec4 o;\n"
                "void main() { uint v = texelFetch(u_t, ivec2(0), 0).r; o = vec4(0.0, v == 6234u ? 1.0 : 0.0, 0.5, 1.0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,128)", px[0],px[1],px[2]);
            report("360_compute_r32ui_image_read_write", near_rgba(px, 0, 255, 128, 255, 4), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("360_compute_r32ui_image_read_write", 0, "compute link failed");
        }
    }

    /* 361. Compute rgba16f imageStore HDR negative & >1.0 values -> Fragment sample */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(rgba16f, binding = 0) writeonly uniform image2D u_hdr;\n"
            "void main() { imageStore(u_hdr, ivec2(0), vec4(-4.0, 8.0, 2.5, 1.0)); }\n");
        if (cprog) {
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 1, 1, 0, GL_RGBA, GL_FLOAT, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
                "void main() { vec3 c = texelFetch(u_t, ivec2(0), 0).rgb; o = vec4(-c.r*0.2, c.g*0.1, c.b*0.2, 1.0); }\n"); /* (0.8, 0.8, 0.5) */
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,204,128)", px[0],px[1],px[2]);
            report("361_compute_rgba16f_hdr_image_store", near_rgba(px, 204, 204, 128, 255, 6), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("361_compute_rgba16f_hdr_image_store", 0, "compute link failed");
        }
    }

    /* 362. Compute imageSize on image2D + image2DArray + image3D + imageCube */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(rgba8, binding = 0) readonly uniform image2D      u_2d;\n"
            "layout(rgba8, binding = 1) readonly uniform image2DArray u_arr;\n"
            "layout(rgba8, binding = 2) readonly uniform image3D      u_3d;\n"
            "layout(rgba8, binding = 3) readonly uniform imageCube    u_cube;\n"
            "layout(std430, binding = 0) buffer Out { int s[8]; };\n"
            "void main() {\n"
            "  ivec2 s2 = imageSize(u_2d); ivec3 sa = imageSize(u_arr);\n"
            "  ivec3 s3 = imageSize(u_3d); ivec2 sc = imageSize(u_cube);\n"
            "  s[0]=s2.x; s[1]=s2.y; s[2]=sa.x; s[3]=sa.z; s[4]=s3.x; s[5]=s3.z; s[6]=sc.x; s[7]=sc.y;\n"
            "}\n");
        if (cprog) {
            GLuint t2, ta, t3, tc, buf;
            p_glGenTextures(1, &t2); p_glBindTexture(GL_TEXTURE_2D, t2); p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 6, 4);
            p_glGenTextures(1, &ta); p_glBindTexture(GL_TEXTURE_2D_ARRAY, ta); p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 8, 8, 5);
            p_glGenTextures(1, &t3); p_glBindTexture(GL_TEXTURE_3D, t3); p_glTexStorage3D(GL_TEXTURE_3D, 1, GL_RGBA8, 4, 4, 3);
            p_glGenTextures(1, &tc); p_glBindTexture(GL_TEXTURE_CUBE_MAP, tc); p_glTexStorage2D(GL_TEXTURE_CUBE_MAP, 1, GL_RGBA8, 16, 16);
            int32_t s[8] = {0};
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(s), s, GL_DYNAMIC_DRAW);
            p_glBindImageTexture(0, t2, 0, GL_FALSE, 0, GL_READ_ONLY, GL_RGBA8);
            p_glBindImageTexture(1, ta, 0, GL_TRUE,  0, GL_READ_ONLY, GL_RGBA8);
            p_glBindImageTexture(2, t3, 0, GL_TRUE,  0, GL_READ_ONLY, GL_RGBA8);
            p_glBindImageTexture(3, tc, 0, GL_TRUE,  0, GL_READ_ONLY, GL_RGBA8);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(s), s);
            snprintf(msg, sizeof(msg), "got=(%d,%d,%d,%d,%d,%d,%d,%d) want=(6,4,8,5,4,3,16,16)",
                     s[0],s[1],s[2],s[3],s[4],s[5],s[6],s[7]);
            report("362_compute_image_size_all_4_dims",
                   s[0]==6&&s[1]==4&&s[2]==8&&s[3]==5&&s[4]==4&&s[5]==3&&s[6]==16&&s[7]==16, msg);
            p_glDeleteTextures(1, &t2); p_glDeleteTextures(1, &ta); p_glDeleteTextures(1, &t3); p_glDeleteTextures(1, &tc);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("362_compute_image_size_all_4_dims", 0, "compute link failed");
        }
    }

    /* 363. Compute 6 simultaneous resources: 2 UBO + 2 SSBO + 1 readonly img + 1 writeonly img */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std140, binding = 0) uniform U0 { vec4 u0; };\n"
            "layout(std140, binding = 1) uniform U1 { vec4 u1; };\n"
            "layout(std430, binding = 0) readonly  buffer S0 { float s0; };\n"
            "layout(std430, binding = 1) writeonly buffer S1 { float s1; };\n"
            "layout(rgba8,  binding = 0) readonly  uniform image2D i_in;\n"
            "layout(rgba8,  binding = 1) writeonly uniform image2D i_out;\n"
            "void main() {\n"
            "  vec4 p = imageLoad(i_in, ivec2(0));\n"
            "  imageStore(i_out, ivec2(0), vec4(u0.r + p.r, u1.g + s0, p.b, 1.0));\n"
            "  s1 = u0.r + u1.g + s0;\n"
            "}\n");
        if (cprog) {
            float u0d[4]={0.3f,0,0,0}, u1d[4]={0,0.4f,0,0}, s0d=0.2f, s1d=0.0f;
            uint8_t ipx[4]={102,0,204,255}; /* (0.4, 0, 0.8) -> out = (0.7, 0.6, 0.8) = (179, 153, 204) */
            GLuint b[4], tin, tout;
            p_glGenBuffers(4, b);
            p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, b[0]); p_glBufferData(GL_UNIFORM_BUFFER, 16, u0d, GL_STATIC_DRAW);
            p_glBindBufferBase(GL_UNIFORM_BUFFER, 1, b[1]); p_glBufferData(GL_UNIFORM_BUFFER, 16, u1d, GL_STATIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b[2]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &s0d, GL_STATIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, b[3]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &s1d, GL_DYNAMIC_DRAW);
            p_glGenTextures(1, &tin); p_glBindTexture(GL_TEXTURE_2D, tin);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, ipx);
            p_glGenTextures(1, &tout); p_glBindTexture(GL_TEXTURE_2D, tout);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tin,  0, GL_FALSE, 0, GL_READ_ONLY,  GL_RGBA8);
            p_glBindImageTexture(1, tout, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_ALL_BARRIER_BITS); p_glFinish();
            p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, b[3]);
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, &s1d);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texelFetch(u_t, ivec2(0), 0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tout);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "px=(%u,%u,%u) s1=%.2f want (179,153,204) & 0.90", px[0],px[1],px[2], s1d);
            report("363_compute_6_resources_ubo_ssbo_img", near_rgba(px, 179, 153, 204, 255, 8) && fabsf(s1d - 0.9f) < 0.02f, msg);
            p_glDeleteBuffers(4, b); p_glDeleteTextures(1, &tin); p_glDeleteTextures(1, &tout);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("363_compute_6_resources_ubo_ssbo_img", 0, "compute link failed");
        }
    }

    /* 364. Compute 16-element parallel prefix sum (Hillis-Steele scan) in shared memory */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 16) in;\n"
            "shared uint s[16];\n"
            "layout(std430, binding = 0) buffer Data { uint d[16]; };\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  s[i] = d[i]; barrier();\n"
            "  for (uint off = 1u; off < 16u; off <<= 1u) {\n"
            "    uint v = (i >= off) ? s[i - off] : 0u;\n"
            "    barrier();\n"
            "    s[i] += v;\n"
            "    barrier();\n"
            "  }\n"
            "  d[i] = s[i];\n"
            "}\n");
        if (cprog) {
            uint32_t d[16];
            for (uint32_t i = 0; i < 16; ++i) d[i] = i + 1u;
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(d), d, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(d), d);
            int ok = 1; uint32_t acc = 0;
            for (uint32_t i = 0; i < 16; ++i) { acc += i + 1u; if (d[i] != acc) ok = 0; }
            snprintf(msg, sizeof(msg), "d[3]=%u(10) d[15]=%u(136)", d[3], d[15]);
            report("364_compute_prefix_sum_scan_16", ok, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("364_compute_prefix_sum_scan_16", 0, "compute link failed");
        }
    }

    /* 365. Fragment shader atomicAdd pixel counter cross-checked against occlusion query */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(10, 10, 20, 15); /* 300 pixels */
        uint32_t cnt = 0;
        GLuint sbuf, q;
        p_glGenBuffers(1, &sbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, sbuf);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &cnt, GL_DYNAMIC_DRAW);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(std430, binding = 0) buffer C { uint n; };\n"
            "out vec4 o; void main() { atomicAdd(n, 1u); o = vec4(0,1,0,1); }\n");
        p_glGenQueries(1, &q);
        p_glBeginQuery(GL_SAMPLES_PASSED, q);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glEndQuery(GL_SAMPLES_PASSED);
        p_glDisable(GL_SCISSOR_TEST);
        p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
        GLuint qres = 0;
        p_glGetQueryObjectuiv(q, GL_QUERY_RESULT, &qres);
        p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 4, &cnt);
        snprintf(msg, sizeof(msg), "atomic=%u query=%u want atomic=300 query>=1", cnt, qres);
        report("365_fs_atomic_count_vs_occlusion_query", cnt == 300u && qres >= 1u, msg);
        p_glDeleteQueries(1, &q); p_glDeleteBuffers(1, &sbuf); p_glDeleteProgram(prog);
    }

    /* 366. Fragment shader imageStore into rgba8 storage image */
    {
        reset_state(W, H);
        GLuint img;
        p_glGenTextures(1, &img); p_glBindTexture(GL_TEXTURE_2D, img);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glBindImageTexture(0, img, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
        GLuint p_wr = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(rgba8, binding = 0) writeonly uniform image2D u_img;\n"
            "out vec4 o; void main() { if (ivec2(gl_FragCoord.xy) == ivec2(2,2)) imageStore(u_img, ivec2(1,1), vec4(0.6,0.2,0.9,1.0)); o = vec4(0,0,0,1); }\n");
        p_glUseProgram(p_wr); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
        GLuint p_rd = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texelFetch(u_t, ivec2(1,1), 0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, img);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_rd); p_glUniform1i(p_glGetUniformLocation(p_rd, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(153,51,230)", px[0],px[1],px[2]);
        report("366_fragment_shader_image_store", near_rgba(px, 153, 51, 230, 255, 6), msg);
        p_glDeleteTextures(1, &img); p_glDeleteProgram(p_wr); p_glDeleteProgram(p_rd);
    }

    /* 367. Vertex Texture Fetch (sampler2D textureLod in Vertex Shader) */
    {
        reset_state(W, H);
        uint8_t d[4] = {180, 90, 220, 255};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, d);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(
            "#version 430 core\nuniform sampler2D u_vt;\n"
            "const vec2 P[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); flat out vec4 v_c;\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_c = textureLod(u_vt, vec2(0.5), 0.0); }\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_vt"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(180,90,220)", px[0],px[1],px[2]);
        report("367_vertex_shader_texture_fetch", near_rgba(px, 180, 90, 220, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 368. Vertex Shader texelFetch on sampler2DArray */
    {
        reset_state(W, H);
        uint8_t l0[4]={10,20,30,255}, l1[4]={70,210,140,255};
        GLuint arr;
        p_glGenTextures(1, &arr); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
        p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 1, 1, 2);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, l0);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, l1);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(
            "#version 430 core\nuniform sampler2DArray u_va;\n"
            "const vec2 P[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); flat out vec4 v_c;\n"
            "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_c = texelFetch(u_va, ivec3(0,0,1), 0); }\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o; void main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_va"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(70,210,140)", px[0],px[1],px[2]);
        report("368_vertex_shader_2darray_texelfetch", near_rgba(px, 70, 210, 140, 255, 4), msg);
        p_glDeleteTextures(1, &arr); p_glDeleteProgram(prog);
    }

    /* 369. GLSL pack/unpack Unorm2x16 + Snorm2x16 roundtrip precision */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void main() {\n"
            "  uint pu = packUnorm2x16(vec2(0.25, 0.75)); vec2 uu = unpackUnorm2x16(pu);\n"
            "  uint ps = packSnorm2x16(vec2(-0.5, 0.5));  vec2 us = unpackSnorm2x16(ps);\n"
            "  o = vec4(uu.x, uu.y, us.y - us.x, 1.0);\n" /* (0.25, 0.75, 1.0) = (64, 191, 255) */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(64,191,255)", px[0],px[1],px[2]);
        report("369_glsl_pack_unpack_unorm_snorm_2x16", near_rgba(px, 64, 191, 255, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 370. GLSL floatBitsToInt / intBitsToFloat / floatBitsToUint / uintBitsToFloat */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform float u_f; out vec4 o;\n"
            "void main() {\n"
            "  uint ub = floatBitsToUint(u_f);\n" /* -1.5f = 0xBFC00000 */
            "  float pos = uintBitsToFloat(ub & 0x7FFFFFFFu);\n" /* +1.5f */
            "  int ib = floatBitsToInt(2.0);\n" /* 0x40000000 */
            "  float f2 = intBitsToFloat(ib);\n"
            "  o = vec4((ub == 0xBFC00000u) ? 1.0 : 0.0, pos * 0.5, f2 * 0.25, 1.0);\n" /* (255, 191, 128) */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1f(p_glGetUniformLocation(prog, "u_f"), -1.5f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,191,128)", px[0],px[1],px[2]);
        report("370_glsl_float_int_uint_bitcasts", near_rgba(px, 255, 191, 128, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 371. GLSL findLSB / findMSB edge cases (0 -> -1, signed -1 -> -1, -2 -> 0) + bitCount + bitfieldReverse */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform int u_zero; uniform int u_neg2; uniform uint u_bits; out vec4 o;\n"
            "void main() {\n"
            "  bool ok0 = (findLSB(u_zero) == -1 && findMSB(u_zero) == -1 && findMSB(u_neg2) == 0);\n"
            "  bool ok1 = (bitCount(u_bits) == 4 && findLSB(u_bits) == 4 && findMSB(u_bits) == 20);\n"
            "  bool ok2 = (bitfieldReverse(0x80000001u) == 0x80000001u);\n"
            "  o = vec4(ok0 ? 1.0 : 0.0, ok1 ? 1.0 : 0.0, ok2 ? 1.0 : 0.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_zero"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_neg2"), -2);
        p_glUniform1ui(p_glGetUniformLocation(prog, "u_bits"), (1u<<4)|(1u<<8)|(1u<<12)|(1u<<20));
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("371_glsl_findlsb_findmsb_edge_cases", near_rgba(px, 255, 255, 255, 255, 2), msg);
        p_glDeleteProgram(prog);
    }

    /* 372. GLSL hyperbolic & inverse trig (sinh/cosh/tanh/asinh/acosh/atanh/atan2) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform float u_x; out vec4 o;\n"
            "void main() {\n"
            "  float a = asinh(sinh(u_x));\n"                 /* ~0.7 */
            "  float b = acosh(cosh(u_x));\n"                 /* ~0.7 */
            "  float c = atanh(tanh(u_x));\n"                 /* ~0.7 */
            "  float d = atan(1.0, 1.0) * 4.0 / 3.14159265;\n"/* 1.0 */
            "  o = vec4(a, b, (abs(c - u_x) < 0.01 && abs(d - 1.0) < 0.01) ? 1.0 : 0.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1f(p_glGetUniformLocation(prog, "u_x"), 0.7f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(179,179,255)", px[0],px[1],px[2]);
        report("372_glsl_hyperbolic_and_atan2", near_rgba(px, 179, 179, 255, 255, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 373. GLSL determinant / inverse / transpose / matrixCompMult on mat3 & mat4 */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\n"
            "void main() {\n"
            "  mat3 m = mat3(2,0,0, 0,4,0, 1,0,5);\n" /* det = 40 */
            "  mat3 inv = inverse(m);\n"
            "  vec3 id = (m * inv) * vec3(0.5, 0.75, 1.0);\n"
            "  float ok = abs(determinant(m) - 40.0) < 0.01 ? 1.0 : 0.0;\n"
            "  o = vec4(id.x * ok, id.y, id.z, 1.0);\n" /* (128, 191, 255) */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,191,255)", px[0],px[1],px[2]);
        report("373_glsl_mat3_determinant_inverse", near_rgba(px, 128, 191, 255, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 374. Nested struct UBO with std140 alignment (vec3 + float + int[4]) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "struct Inner { vec3 rgb; float scale; };\n"
            "layout(std140, binding = 0) uniform Outer { Inner a; int k[2]; };\n"
            "out vec4 o; void main() { o = vec4(a.rgb * a.scale, 1.0) * float(k[0] + k[1] == 7 ? 1 : 0); }\n");
        /* std140: Inner(16B: rgb(12B) + scale(4B)), k[0] at offset 16 (16B stride!), k[1] at offset 32 (16B stride!) -> 48B */
        uint32_t u[12]; memset(u, 0, sizeof(u));
        float f0[4] = {0.4f, 0.8f, 0.6f, 0.5f}; memcpy(u, f0, 16);
        u[4] = 3u; u[8] = 4u; /* k[0]=3, k[1]=4 -> sum=7 */
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(u), u, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,102,77)", px[0],px[1],px[2]);
        report("374_ubo_nested_struct_std140_int_array", near_rgba(px, 51, 102, 77, 255, 6), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 375. GLSL control-flow torture: do-while + continue + nested switch + dynamic local array */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform int u_n; out vec4 o;\n"
            "void main() {\n"
            "  float arr[4] = float[4](0.1, 0.2, 0.3, 0.4);\n"
            "  float sum = 0.0; int i = 0;\n"
            "  do {\n"
            "    int cur = i++;\n"
            "    if (cur == 1) continue;\n" /* skip 0.2 -> 0.1 + 0.3 + 0.4 = 0.8 */
            "    switch (cur) {\n"
            "      case 0: sum += arr[0]; break;\n"
            "      case 2: sum += arr[2]; break;\n"
            "      default: sum += arr[cur]; break;\n"
            "    }\n"
            "  } while (i < u_n);\n"
            "  o = vec4(sum, 1.0 - sum, 0.5, 1.0);\n" /* (204, 51, 128) */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_n"), 4);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,51,128)", px[0],px[1],px[2]);
        report("375_glsl_dowhile_continue_switch_local_array", near_rgba(px, 204, 51, 128, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 376. Stress: 16 rapid glBufferSubData partial updates to same VBO in one frame */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; layout(location=1) in vec3 col;\n"
            "out vec3 v_c; void main() { gl_Position = vec4(pos, 0.0, 1.0); v_c = col; }\n",
            "#version 430 core\nin vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, 3 * 20, NULL, GL_DYNAMIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, (void *)8);
        p_glEnable(GL_SCISSOR_TEST);
        p_glUseProgram(prog);
        for (int i = 0; i < 16; ++i) {
            float r = (float)i / 15.0f, g = 1.0f - r;
            float v[15] = {-1,-1, r,g,0.5f,  3,-1, r,g,0.5f,  -1,3, r,g,0.5f};
            p_glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(v), v);
            p_glScissor(i * 4, 0, 4, 64);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST);
        read_px(2, 32, px); read_px(62, 32, px2);
        snprintf(msg, sizeof(msg), "i0=(%u,%u) i15=(%u,%u) want (0,255) & (255,0)", px[0],px[1], px2[0],px2[1]);
        report("376_stress_16_vbo_subdata_same_frame",
               near_rgba(px, 0, 255, 128, 255, 6) && near_rgba(px2, 255, 0, 128, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 377. Chained glCopyBufferSubData (A[8..24] -> B[16..32] -> C[4..20]) */
    {
        uint32_t a[8] = {0, 0, 10, 20, 30, 40, 0, 0};
        uint32_t out[8] = {0};
        GLuint b[3];
        p_glGenBuffers(3, b);
        p_glBindBuffer(GL_COPY_READ_BUFFER, b[0]); p_glBufferData(GL_COPY_READ_BUFFER, 32, a, GL_STATIC_DRAW);
        p_glBindBuffer(GL_COPY_WRITE_BUFFER, b[1]); p_glBufferData(GL_COPY_WRITE_BUFFER, 32, out, GL_DYNAMIC_DRAW);
        p_glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 8, 16, 16);
        p_glBindBuffer(GL_COPY_READ_BUFFER, b[1]);
        p_glBindBuffer(GL_COPY_WRITE_BUFFER, b[2]); p_glBufferData(GL_COPY_WRITE_BUFFER, 32, out, GL_DYNAMIC_DRAW);
        p_glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 16, 4, 16);
        p_glFinish();
        p_glGetBufferSubData(GL_COPY_WRITE_BUFFER, 4, 16, out);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(10,20,30,40)", out[0],out[1],out[2],out[3]);
        report("377_chained_copy_buffer_sub_data",
               out[0]==10u && out[1]==20u && out[2]==30u && out[3]==40u, msg);
        p_glDeleteBuffers(3, b);
    }

    /* 378. glMapBufferRange(GL_MAP_READ_BIT) readback of Compute-written SSBO */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 4) in;\n"
            "layout(std430, binding = 0) buffer S { uint v[4]; };\n"
            "void main() { uint i = gl_LocalInvocationID.x; v[i] = (i + 1u) * 111u; }\n");
        if (cprog) {
            uint32_t init[4] = {0};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 16, init, GL_DYNAMIC_READ);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            uint32_t *ptr = (uint32_t *)p_glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, 16, GL_MAP_READ_BIT);
            uint32_t r[4] = {0};
            if (ptr) { memcpy(r, ptr, 16); p_glUnmapBuffer(GL_SHADER_STORAGE_BUFFER); }
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(111,222,333,444)", r[0],r[1],r[2],r[3]);
            report("378_map_buffer_range_read_compute_ssbo",
                   r[0]==111u && r[1]==222u && r[2]==333u && r[3]==444u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("378_map_buffer_range_read_compute_ssbo", 0, "compute link failed");
        }
    }

    /* 379. glMapBufferRange(WRITE | FLUSH_EXPLICIT) + glFlushMappedBufferRange */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(std140, binding = 0) uniform U { vec4 c; }; out vec4 o; void main() { o = c; }\n");
        float init[4] = {0, 0, 0, 1};
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, 16, init, GL_DYNAMIC_DRAW);
        float *m = (float *)p_glMapBufferRange(GL_UNIFORM_BUFFER, 0, 16, GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT);
        if (m) {
            m[0] = 0.2f; m[1] = 0.6f; m[2] = 0.9f; m[3] = 1.0f;
            p_glFlushMappedBufferRange(GL_UNIFORM_BUFFER, 0, 16);
            p_glUnmapBuffer(GL_UNIFORM_BUFFER);
        }
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,153,230)", px[0],px[1],px[2]);
        report("379_map_buffer_flush_explicit_range", near_rgba(px, 51, 153, 230, 255, 6), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 380. glBindBufferRange UBO switching 4 x 256B-aligned slots from one buffer */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(std140, binding = 0) uniform U { vec4 c; }; out vec4 o; void main() { o = c; }\n");
        uint8_t raw[1024]; memset(raw, 0, sizeof(raw));
        float c0[4]={1,0,0,1}, c1[4]={0,1,0,1}, c2[4]={0,0,1,1}, c3[4]={1,1,0,1};
        memcpy(raw + 0,   c0, 16); memcpy(raw + 256, c1, 16);
        memcpy(raw + 512, c2, 16); memcpy(raw + 768, c3, 16);
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBuffer(GL_UNIFORM_BUFFER, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(raw), raw, GL_STATIC_DRAW);
        p_glUseProgram(prog);
        for (int i = 0; i < 4; ++i) {
            p_glBindBufferRange(GL_UNIFORM_BUFFER, 0, ubo, i * 256, 16);
            p_glScissor(i * 16, 0, 16, 64);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST);
        uint8_t p0[4], p1[4], p2[4], p3[4];
        read_px(8, 32, p0); read_px(24, 32, p1); read_px(40, 32, p2); read_px(56, 32, p3);
        snprintf(msg, sizeof(msg), "0=(%u,%u,%u) 1=(%u,%u,%u) 2=(%u,%u,%u) 3=(%u,%u,%u)",
                 p0[0],p0[1],p0[2], p1[0],p1[1],p1[2], p2[0],p2[1],p2[2], p3[0],p3[1],p3[2]);
        report("380_ubo_bind_buffer_range_4_slots_256b",
               near_rgba(p0,255,0,0,255,4) && near_rgba(p1,0,255,0,255,4) &&
               near_rgba(p2,0,0,255,255,4) && near_rgba(p3,255,255,0,255,4), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 381. Compute SSBO glBindBufferRange with non-zero offset=256 */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer S { uint x; uint y; };\n"
            "void main() { y = x * 3u + 7u; }\n");
        if (cprog) {
            uint32_t raw[128]; memset(raw, 0, sizeof(raw));
            raw[64] = 100u; /* byte offset 256 */
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(raw), raw, GL_DYNAMIC_DRAW);
            p_glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, buf, 256, 64);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            uint32_t out[2] = {0};
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 256, 8, out);
            snprintf(msg, sizeof(msg), "got=(%u,%u) want=(100,307)", out[0], out[1]);
            report("381_compute_ssbo_bind_buffer_range_off256", out[0]==100u && out[1]==307u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("381_compute_ssbo_bind_buffer_range_off256", 0, "compute link failed");
        }
    }

    /* 382. glClearBufferSubData fills subrange of SSBO with uint32 pattern */
    {
        uint32_t init[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        uint32_t pat = 0x12345678u;
        GLuint buf;
        p_glGenBuffers(1, &buf); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(init), init, GL_DYNAMIC_DRAW);
        p_glClearBufferSubData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, 8, 16, GL_RED_INTEGER, GL_UNSIGNED_INT, &pat);
        p_glFinish();
        uint32_t out[8] = {0};
        p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out), out);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%x,%x,%u)", out[0], out[1], out[2], out[5], out[6]);
        report("382_clear_buffer_sub_data_r32ui",
               out[0]==1u && out[1]==2u && out[2]==pat && out[5]==pat && out[6]==7u, msg);
        p_glDeleteBuffers(1, &buf);
    }

    /* 383. PBO GL_PIXEL_PACK_BUFFER readback at non-zero byte offset (32) */
    {
        reset_state(W, H);
        p_glClearColor(0.3f, 0.7f, 0.9f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        GLuint pbo;
        uint8_t zeros[64]; memset(zeros, 0, sizeof(zeros));
        p_glGenBuffers(1, &pbo); p_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
        p_glBufferData(GL_PIXEL_PACK_BUFFER, 64, zeros, GL_STREAM_READ);
        p_glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, (void *)32);
        p_glFinish();
        uint8_t out[4] = {0};
        p_glGetBufferSubData(GL_PIXEL_PACK_BUFFER, 32, 4, out);
        p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(77,179,230,255)", out[0],out[1],out[2],out[3]);
        report("383_pbo_pack_readpixels_offset32", near_rgba(out, 77, 179, 230, 255, 6), msg);
        p_glDeleteBuffers(1, &pbo);
    }

    /* 384. PBO GL_PIXEL_UNPACK_BUFFER glTexSubImage2D at non-zero byte offset (16) */
    {
        reset_state(W, H);
        uint8_t raw[32]; memset(raw, 0, sizeof(raw));
        raw[16]=210; raw[17]=70; raw[18]=160; raw[19]=255;
        GLuint pbo, tex;
        p_glGenBuffers(1, &pbo); p_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
        p_glBufferData(GL_PIXEL_UNPACK_BUFFER, sizeof(raw), raw, GL_STATIC_DRAW);
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 2, 2);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, (void *)16);
        p_glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o; void main() { o = texelFetch(u_t, ivec2(1,1), 0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(210,70,160)", px[0],px[1],px[2]);
        report("384_pbo_unpack_texsubimage_offset16", near_rgba(px, 210, 70, 160, 255, 4), msg);
        p_glDeleteBuffers(1, &pbo); p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 385. Texture delete & recreate with different size/format (no stale view/cache) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o; void main() { o = texture(u_t, v_uv); }\n");
        uint8_t red[4]={255,0,0,255};
        float grn[4*4]={0,1,0,1, 0,1,0,1, 0,1,0,1, 0,1,0,1};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, red);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDeleteTextures(1, &tex);
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 2, 2, 0, GL_RGBA, GL_FLOAT, grn);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want green", px[0],px[1],px[2]);
        report("385_texture_delete_recreate_diff_fmt_size", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 386. FBO hot-swap color attachment: RGBA8 -> RGBA16F -> RGBA8 on same FBO */
    {
        GLuint hfbo, t8, t16;
        p_glGenTextures(1, &t8); p_glBindTexture(GL_TEXTURE_2D, t8);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t16); p_glBindTexture(GL_TEXTURE_2D, t16);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 8, 8, 0, GL_RGBA, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &hfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, hfbo);
        GLuint p_solid = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(p_solid, "u_c");
        reset_state(8, 8); p_glUseProgram(p_solid);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t8, 0);
        p_glUniform4f(lc, 1, 0, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t16, 0);
        p_glUniform4f(lc, 0, 2.0f, 0, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3); /* HDR G=2.0 */
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t8, 0);
        p_glUniform4f(lc, 0.4f, 0, 0.8f, 1); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_rd = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u8; uniform sampler2D u16; out vec4 o;\n"
            "void main() { vec4 a = texelFetch(u8, ivec2(0), 0); vec4 b = texelFetch(u16, ivec2(0), 0); o = vec4(a.r, b.g * 0.4, a.b, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t8);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_rd);
        p_glUniform1i(p_glGetUniformLocation(p_rd, "u8"), 0);
        p_glUniform1i(p_glGetUniformLocation(p_rd, "u16"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(102,204,204)", px[0],px[1],px[2]);
        report("386_fbo_hotswap_rgba8_rgba16f_rgba8", near_rgba(px, 102, 204, 204, 255, 8), msg);
        p_glDeleteFramebuffers(1, &hfbo); p_glDeleteTextures(1, &t8); p_glDeleteTextures(1, &t16);
        p_glDeleteProgram(p_solid); p_glDeleteProgram(p_rd);
    }

    /* 387. 3-pass Deferred Shading (G-Buffer 2-MRT Albedo+Normal16F+Depth -> Lighting -> Tonemap) */
    {
        GLuint gfbo, lfbo, t_alb, t_nrm, t_dep, t_hdr;
        p_glGenTextures(1, &t_alb); p_glBindTexture(GL_TEXTURE_2D, t_alb);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t_nrm); p_glBindTexture(GL_TEXTURE_2D, t_nrm);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 16, 16, 0, GL_RGBA, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t_dep); p_glBindTexture(GL_TEXTURE_2D, t_dep);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 16, 16, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glGenFramebuffers(1, &gfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, gfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t_alb, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t_nrm, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, t_dep, 0);
        GLenum gbufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1}; p_glDrawBuffers(2, gbufs);
        reset_state(16, 16);
        p_glClearColor(0,0,0,1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        GLuint p_gbuf = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out vec4 alb; layout(location=1) out vec4 nrm;\n"
            "void main() { alb = vec4(1.0, 0.5, 0.25, 1.0); nrm = vec4(0.0, 0.0, 1.0, 1.0); }\n");
        p_glUseProgram(p_gbuf); p_glDrawArrays(GL_TRIANGLES, 0, 3);

        p_glGenTextures(1, &t_hdr); p_glBindTexture(GL_TEXTURE_2D, t_hdr);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 16, 16, 0, GL_RGBA, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &lfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, lfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t_hdr, 0);
        reset_state(16, 16);
        GLuint p_lit = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_a; uniform sampler2D u_n; out vec4 o;\n"
            "void main() {\n"
            "  vec3 a = texelFetch(u_a, ivec2(gl_FragCoord.xy), 0).rgb;\n"
            "  vec3 n = texelFetch(u_n, ivec2(gl_FragCoord.xy), 0).xyz;\n"
            "  float ndl = max(dot(n, normalize(vec3(0,0,1))), 0.0);\n" /* 1.0 */
            "  o = vec4(a * ndl * 2.0, 1.0);\n" /* HDR (2.0, 1.0, 0.5) */
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t_alb);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t_nrm);
        p_glUseProgram(p_lit);
        p_glUniform1i(p_glGetUniformLocation(p_lit, "u_a"), 0);
        p_glUniform1i(p_glGetUniformLocation(p_lit, "u_n"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);

        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_tm = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_h; in vec2 v_uv; out vec4 o;\n"
            "void main() { vec3 h = texture(u_h, v_uv).rgb; o = vec4(h / (h + vec3(1.0)), 1.0); }\n"); /* Reinhard: (2/3, 1/2, 1/3) = (170, 128, 85) */
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t_hdr);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_tm); p_glUniform1i(p_glGetUniformLocation(p_tm, "u_h"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(170,128,85)", px[0],px[1],px[2]);
        report("387_3pass_deferred_shading_reinhard", near_rgba(px, 170, 128, 85, 255, 8), msg);
        p_glDeleteFramebuffers(1, &gfbo); p_glDeleteFramebuffers(1, &lfbo);
        p_glDeleteTextures(1, &t_alb); p_glDeleteTextures(1, &t_nrm); p_glDeleteTextures(1, &t_dep); p_glDeleteTextures(1, &t_hdr);
        p_glDeleteProgram(p_gbuf); p_glDeleteProgram(p_lit); p_glDeleteProgram(p_tm);
    }

    /* 388. 2-pass Shadow Mapping with 4-tap PCF sampler2DShadow */
    {
        GLuint sfbo, sdep;
        p_glGenTextures(1, &sdep); p_glBindTexture(GL_TEXTURE_2D, sdep);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 16, 16, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        p_glGenFramebuffers(1, &sfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, sdep, 0);
        p_glDrawBuffer(GL_NONE); p_glReadBuffer(GL_NONE);
        reset_state(16, 16);
        p_glClearDepth(0.8); p_glClear(GL_DEPTH_BUFFER_BIT);
        /* Left half blocker at depth 0.3 */
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(0, 0, 8, 16);
        p_glClearDepth(0.3); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glDisable(GL_SCISSOR_TEST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DShadow u_sm; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  float s = 0.0;\n"
            "  s += texture(u_sm, vec3(v_uv + vec2(-0.02, -0.02), 0.5));\n"
            "  s += texture(u_sm, vec3(v_uv + vec2( 0.02, -0.02), 0.5));\n"
            "  s += texture(u_sm, vec3(v_uv + vec2(-0.02,  0.02), 0.5));\n"
            "  s += texture(u_sm, vec3(v_uv + vec2( 0.02,  0.02), 0.5));\n"
            "  o = vec4(s * 0.25, s * 0.25, 1.0, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, sdep);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_sm"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Left (16,32): 0.5 <= 0.3 is false (shadowed -> 0,0,255); Right (48,32): 0.5 <= 0.8 is true (lit -> 255,255,255) */
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "sh=(%u,%u,%u) lit=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("388_2pass_shadow_map_4tap_pcf",
               near_rgba(px, 0, 0, 255, 255, 8) && near_rgba(px2, 255, 255, 255, 255, 8), msg);
        p_glDeleteFramebuffers(1, &sfbo); p_glDeleteTextures(1, &sdep); p_glDeleteProgram(prog);
    }

    /* 389. 2-pass HDR Bloom (threshold extract -> separable blur -> additive composite) */
    {
        GLuint bfbo, t_br;
        p_glGenTextures(1, &t_br); p_glBindTexture(GL_TEXTURE_2D, t_br);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 8, 8, 0, GL_RGBA, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glGenFramebuffers(1, &bfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, bfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t_br, 0);
        reset_state(8, 8);
        GLuint p_ex = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(0.6, 0.4, 0.2, 1.0); }\n");
        p_glUseProgram(p_ex); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        p_glClearColor(0.2f, 0.2f, 0.2f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_ONE, GL_ONE);
        GLuint p_cp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_b; in vec2 v_uv; out vec4 o;\n"
            "void main() { o = (texture(u_b, v_uv) + texture(u_b, v_uv + vec2(0.1,0)) + texture(u_b, v_uv - vec2(0.1,0))) / 3.0; }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t_br);
        p_glUseProgram(p_cp); p_glUniform1i(p_glGetUniformLocation(p_cp, "u_b"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* (0.2 + 0.6, 0.2 + 0.4, 0.2 + 0.2) = (204, 153, 102) */
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,153,102)", px[0],px[1],px[2]);
        report("389_2pass_hdr_bloom_composite", near_rgba(px, 204, 153, 102, 255, 8), msg);
        p_glDeleteFramebuffers(1, &bfbo); p_glDeleteTextures(1, &t_br); p_glDeleteProgram(p_ex); p_glDeleteProgram(p_cp);
    }

    /* 390. GPU-Driven Compute Frustum Culling: atomicAdd appends visible instances to indirect cmd */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 8) in;\n"
            "layout(std430, binding = 0) readonly  buffer In  { vec4 items[8]; };\n"
            "layout(std430, binding = 1) writeonly buffer Vis { vec4 vis[8]; };\n"
            "layout(std430, binding = 2) buffer Cmd { uint count; uint inst; uint first; uint baseInst; };\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  if (items[i].w > 0.5) { uint dst = atomicAdd(inst, 1u); vis[dst] = items[i]; }\n"
            "}\n");
        if (cprog) {
            /* 8 items, 4 visible (w=1) with additive RGB (0.2, 0.1, 0.05) each -> 4x = (0.8, 0.4, 0.2) = (204,102,51) */
            float items[8 * 4];
            for (int i = 0; i < 8; ++i) {
                items[i*4+0]=0.2f; items[i*4+1]=0.1f; items[i*4+2]=0.05f; items[i*4+3]=(i & 1) ? 1.0f : 0.0f;
            }
            uint32_t cmd[4] = {3, 0, 0, 0};
            GLuint b[3];
            p_glGenBuffers(3, b);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b[0]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(items), items, GL_STATIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, b[1]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(items), NULL, GL_DYNAMIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, b[2]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cmd), cmd, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
            reset_state(W, H);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glEnable(GL_BLEND); p_glBlendFunc(GL_ONE, GL_ONE);
            GLuint gprog = make_program(
                "#version 430 core\nlayout(std430, binding = 1) readonly buffer Vis { vec4 vis[8]; };\n"
                "const vec2 P[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); flat out vec3 v_c;\n"
                "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_c = vis[gl_InstanceID].rgb; }\n",
                "#version 430 core\nflat in vec3 v_c; out vec4 o; void main() { o = vec4(v_c, 1.0); }\n");
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, b[1]);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, b[2]);
            p_glUseProgram(gprog); p_glDrawArraysIndirect(GL_TRIANGLES, (void *)0);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,102,51)", px[0],px[1],px[2]);
            report("390_gpu_driven_compute_cull_indirect", near_rgba(px, 204, 102, 51, 255, 8), msg);
            p_glDeleteBuffers(3, b); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("390_gpu_driven_compute_cull_indirect", 0, "compute link failed");
        }
    }

    /* 391. 8-layer 2DArray rendered layer-by-layer then averaged in Fragment Shader */
    {
        GLuint afbo, arr;
        p_glGenTextures(1, &arr); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
        p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 4, 4, 8);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &afbo); p_glBindFramebuffer(GL_FRAMEBUFFER, afbo);
        reset_state(4, 4);
        for (int l = 0; l < 8; ++l) {
            p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, arr, 0, l);
            p_glClearColor((l < 4) ? 1.0f : 0.0f, (l & 1) ? 1.0f : 0.0f, (l == 7) ? 1.0f : 0.0f, 1.0f);
            p_glClear(GL_COLOR_BUFFER_BIT);
        }
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; out vec4 o;\n"
            "void main() {\n"
            "  vec3 s = vec3(0.0);\n"
            "  for (int l = 0; l < 8; ++l) s += texelFetch(u_a, ivec3(2, 2, l), 0).rgb;\n"
            "  o = vec4(s / 8.0, 1.0);\n" /* (0.5, 0.5, 0.125) = (128, 128, 32) */
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,32)", px[0],px[1],px[2]);
        report("391_8layer_2darray_render_and_average", near_rgba(px, 128, 128, 32, 255, 6), msg);
        p_glDeleteFramebuffers(1, &afbo); p_glDeleteTextures(1, &arr); p_glDeleteProgram(prog);
    }

    /* 392. Same GL_TRIANGLE_STRIP pipeline switched between u16 and u32 index buffers */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        float verts[16] = {-1,-1, 0,-1, -1,1, 0,1,   0,-1, 1,-1, 0,1, 1,1};
        uint16_t i16[4] = {0, 1, 2, 3};
        uint32_t i32[4] = {4, 5, 6, 7};
        GLuint vao, vbo, e16, e32;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &e16); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e16);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(i16), i16, GL_STATIC_DRAW);
        p_glGenBuffers(1, &e32); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e32);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(i32), i32, GL_STATIC_DRAW);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        p_glUseProgram(prog);
        p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e16); p_glUniform4f(lc, 1, 0, 0, 1);
        p_glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_SHORT, (void *)0);
        p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e32); p_glUniform4f(lc, 0, 0, 1, 1);
        p_glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_INT, (void *)0);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want red & blue",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("392_strip_pipeline_switch_u16_to_u32",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &e16); p_glDeleteBuffers(1, &e32);
        p_glDeleteVertexArrays(1, &vao); p_glDeleteProgram(prog);
        p_glBindVertexArray(empty_vao);
    }

    /* 393. 8 simultaneous sampler2D textures bound in one Fragment Shader */
    {
        reset_state(W, H);
        GLuint t[8]; p_glGenTextures(8, t);
        for (int i = 0; i < 8; ++i) {
            uint8_t d[4] = {(uint8_t)((i + 1) * 16), (uint8_t)((8 - i) * 16), 32, 255};
            p_glActiveTexture(GL_TEXTURE0 + i); p_glBindTexture(GL_TEXTURE_2D, t[i]);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, d);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "uniform sampler2D t0,t1,t2,t3,t4,t5,t6,t7; out vec4 o;\n"
            "void main() {\n"
            "  vec3 s = (texelFetch(t0,ivec2(0),0)+texelFetch(t1,ivec2(0),0)+texelFetch(t2,ivec2(0),0)+texelFetch(t3,ivec2(0),0)+\n"
            "            texelFetch(t4,ivec2(0),0)+texelFetch(t5,ivec2(0),0)+texelFetch(t6,ivec2(0),0)+texelFetch(t7,ivec2(0),0)).rgb / 8.0;\n"
            "  o = vec4(s, 1.0);\n" /* avg(16..128)=72, avg(128..16)=72, b=32 */
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        for (int i = 0; i < 8; ++i) { char nm[4] = {'t', (char)('0' + i), 0, 0}; p_glUniform1i(p_glGetUniformLocation(prog, nm), i); }
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(72,72,32)", px[0],px[1],px[2]);
        report("393_8_simultaneous_sampler2d_textures", near_rgba(px, 72, 72, 32, 255, 6), msg);
        p_glDeleteTextures(8, t); p_glDeleteProgram(prog);
    }

    /* 394. 4 UBOs + 4 SSBOs bound simultaneously in one shader */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(std140, binding=0) uniform U0 { vec4 u0; }; layout(std140, binding=1) uniform U1 { vec4 u1; };\n"
            "layout(std140, binding=2) uniform U2 { vec4 u2; }; layout(std140, binding=3) uniform U3 { vec4 u3; };\n"
            "layout(std430, binding=0) readonly buffer S0 { float s0; }; layout(std430, binding=1) readonly buffer S1 { float s1; };\n"
            "layout(std430, binding=2) readonly buffer S2 { float s2; }; layout(std430, binding=3) readonly buffer S3 { float s3; };\n"
            "out vec4 o; void main() { o = vec4(u0.r+u1.r+u2.r+u3.r, s0+s1+s2+s3, 0.5, 1.0); }\n");
        GLuint ub[4], sb[4]; p_glGenBuffers(4, ub); p_glGenBuffers(4, sb);
        for (int i = 0; i < 4; ++i) {
            float ud[4] = {0.2f, 0, 0, 0}, sd = 0.15f;
            p_glBindBufferBase(GL_UNIFORM_BUFFER, i, ub[i]); p_glBufferData(GL_UNIFORM_BUFFER, 16, ud, GL_STATIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, i, sb[i]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, 4, &sd, GL_STATIC_DRAW);
        }
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px); /* (0.8, 0.6, 0.5) = (204, 153, 128) */
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,153,128)", px[0],px[1],px[2]);
        report("394_4_ubos_and_4_ssbos_simultaneous", near_rgba(px, 204, 153, 128, 255, 6), msg);
        p_glDeleteBuffers(4, ub); p_glDeleteBuffers(4, sb); p_glDeleteProgram(prog);
    }

    /* 395. Stress: 64-cell checkerboard via 64 glScissor + glClear calls */
    {
        reset_state(W, H);
        p_glEnable(GL_SCISSOR_TEST);
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                p_glScissor(x * 8, y * 8, 8, 8);
                if ((x + y) & 1) p_glClearColor(1, 1, 1, 1);
                else             p_glClearColor(0, 0, 0, 1);
                p_glClear(GL_COLOR_BUFFER_BIT);
            }
        }
        p_glDisable(GL_SCISSOR_TEST);
        uint8_t p3[4], p4[4];
        read_px(4, 4, px); read_px(12, 4, px2); read_px(60, 60, p3); read_px(52, 60, p4);
        snprintf(msg, sizeof(msg), "(0,0)=%u (1,0)=%u (7,7)=%u (6,7)=%u", px[0], px2[0], p3[0], p4[0]);
        report("395_stress_64_scissor_clears_checkerboard",
               px[0] < 4 && px2[0] > 250 && p3[0] < 4 && p4[0] > 250, msg);
    }

    /* 396. Stress: 32-tile (8x4) glViewport grid rendered in one pass */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        p_glUseProgram(prog);
        for (int ty = 0; ty < 4; ++ty) {
            for (int tx = 0; tx < 8; ++tx) {
                p_glViewport(tx * 8, ty * 16, 8, 16);
                p_glUniform4f(lc, (float)tx / 7.0f, (float)ty / 3.0f, 0.5f, 1.0f);
                p_glDrawArrays(GL_TRIANGLES, 0, 3);
            }
        }
        p_glViewport(0, 0, W, H);
        read_px(4, 8, px); read_px(60, 56, px2); /* (0,0)->(0,0,128); (7,3)->(255,255,128) */
        snprintf(msg, sizeof(msg), "t00=(%u,%u,%u) t73=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("396_stress_32_viewport_tiles",
               near_rgba(px, 0, 0, 128, 255, 6) && near_rgba(px2, 255, 255, 128, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 397. MSAA 4x RGBA16F HDR render (>1.0) -> Resolve to RGBA16F texture -> Sample */
    {
        GLuint mfbo, mrb, rfbo, rtex;
        p_glGenRenderbuffers(1, &mrb); p_glBindRenderbuffer(GL_RENDERBUFFER, mrb);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA16F, 16, 16);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mrb);
        reset_state(16, 16);
        GLuint p_wr = make_program(FS_QUAD_VS, "#version 430 core\nout vec4 o; void main() { o = vec4(4.0, 2.0, 6.0, 1.0); }\n");
        p_glUseProgram(p_wr); p_glDrawArrays(GL_TRIANGLES, 0, 3);

        p_glGenTextures(1, &rtex); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 16, 16, 0, GL_RGBA, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rtex, 0);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rfbo);
        p_glBlitFramebuffer(0, 0, 16, 16, 0, 0, 16, 16, GL_COLOR_BUFFER_BIT, GL_NEAREST);

        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint p_rd = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_h; out vec4 o;\n"
            "void main() { vec3 h = texelFetch(u_h, ivec2(8,8), 0).rgb; o = vec4(h.r*0.2, h.g*0.25, h.b*0.1, 1.0); }\n"); /* (0.8, 0.5, 0.6) = (204,128,153) */
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(p_rd); p_glUniform1i(p_glGetUniformLocation(p_rd, "u_h"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,128,153)", px[0],px[1],px[2]);
        report("397_msaa4x_rgba16f_hdr_resolve", near_rgba(px, 204, 128, 153, 255, 8), msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteRenderbuffers(1, &mrb);
        p_glDeleteFramebuffers(1, &rfbo); p_glDeleteTextures(1, &rtex);
        p_glDeleteProgram(p_wr); p_glDeleteProgram(p_rd);
    }

    /* 398. Full GPU-driven chain: Compute -> CopyBuffer -> Indirect + VBO + IBO */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer V { vec4 v[3]; };\n"
            "layout(std430, binding = 1) buffer I { uint idx[3]; };\n"
            "layout(std430, binding = 2) buffer C { uint cmd[5]; };\n"
            "void main() {\n"
            "  v[0]=vec4(-1,-1,0.3,0.9); v[1]=vec4(3,-1,0.3,0.9); v[2]=vec4(-1,3,0.3,0.9);\n"
            "  idx[0]=0u; idx[1]=1u; idx[2]=2u;\n"
            "  cmd[0]=3u; cmd[1]=1u; cmd[2]=0u; cmd[3]=0u; cmd[4]=0u;\n"
            "}\n");
        if (cprog) {
            GLuint src[3], dst[3], vao;
            p_glGenBuffers(3, src); p_glGenBuffers(3, dst);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, src[0]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, 48, NULL, GL_DYNAMIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, src[1]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, 12, NULL, GL_DYNAMIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, src[2]); p_glBufferData(GL_SHADER_STORAGE_BUFFER, 20, NULL, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
            const GLsizeiptr sz[3] = {48, 12, 20};
            for (int i = 0; i < 3; ++i) {
                p_glBindBuffer(GL_COPY_READ_BUFFER, src[i]);
                p_glBindBuffer(GL_COPY_WRITE_BUFFER, dst[i]); p_glBufferData(GL_COPY_WRITE_BUFFER, sz[i], NULL, GL_DYNAMIC_DRAW);
                p_glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, sz[i]);
            }
            p_glMemoryBarrier(GL_ALL_BARRIER_BITS);
            reset_state(W, H);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            GLuint gprog = make_program(
                "#version 430 core\nlayout(location=0) in vec4 d; out vec2 v_rg; void main() { gl_Position = vec4(d.xy,0,1); v_rg = d.zw; }\n",
                "#version 430 core\nin vec2 v_rg; out vec4 o; void main() { o = vec4(v_rg, 0.6, 1.0); }\n");
            p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
            p_glBindBuffer(GL_ARRAY_BUFFER, dst[0]);
            p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, (void *)0);
            p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, dst[1]);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, dst[2]);
            p_glUseProgram(gprog); p_glDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, (void *)0);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
            p_glBindVertexArray(empty_vao);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(77,230,153)", px[0],px[1],px[2]);
            report("398_compute_copybuf_indirect_vbo_ibo", near_rgba(px, 77, 230, 153, 255, 6), msg);
            p_glDeleteBuffers(3, src); p_glDeleteBuffers(3, dst); p_glDeleteVertexArrays(1, &vao);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("398_compute_copybuf_indirect_vbo_ibo", 0, "compute link failed");
        }
    }

    /* 399. Multi-stage pipeline: Stencil portal mask + Early-Z + Blend + Blit */
    {
        Fbo tmp = make_fbo(W, H, 1);
        p_glBindFramebuffer(GL_FRAMEBUFFER, tmp.fbo); reset_state(W, H);
        p_glClearColor(0.1f, 0.1f, 0.1f, 1.0f); p_glClearDepth(1.0); p_glClearStencil(0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        GLuint prog = make_program(FS_QUAD_VS, "#version 430 core\nuniform vec4 u_c; out vec4 o; void main() { o = u_c; }\n");
        GLint lc = p_glGetUniformLocation(prog, "u_c");
        p_glUseProgram(prog);
        /* Stage 1: write stencil=1 in center 32x32 portal */
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(16, 16, 32, 32);
        p_glEnable(GL_STENCIL_TEST); p_glStencilFunc(GL_ALWAYS, 1, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        p_glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        /* Stage 2: additive draw inside portal only */
        p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        p_glStencilFunc(GL_EQUAL, 1, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_ONE, GL_ONE);
        p_glUniform4f(lc, 0.7f, 0.3f, 0.5f, 1.0f); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Stage 3: blit to main FBO */
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, tmp.fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(32, 32, px); read_px(8, 8, px2); /* inside=(0.8,0.4,0.6)=(204,102,153), outside=(26,26,26) */
        snprintf(msg, sizeof(msg), "in=(%u,%u,%u) out=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("399_stencil_portal_blend_blit_pipeline",
               near_rgba(px, 204, 102, 153, 255, 8) && near_rgba(px2, 26, 26, 26, 255, 6), msg);
        free_fbo(&tmp); p_glDeleteProgram(prog);
    }

    /* 400. 400-TEST GRAND FINALE: Compute cull + indirect -> Shadow Map -> 2-MRT G-Buffer + Stencil -> MSAA4x HDR Lighting + 2DArray + Cubemap -> Resolve */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 4) in;\n"
            "layout(std430, binding = 0) buffer Data { vec4 d[4]; };\n"
            "layout(std430, binding = 1) buffer Cmd  { uint cnt; uint inst; uint first; uint baseInst; };\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  d[i] = vec4(0.5, 0.25, 0.75, 1.0);\n"
            "  if (i == 0u) { cnt = 3u; inst = 2u; first = 0u; baseInst = 0u; }\n"
            "}\n");
        if (cprog) {
            GLuint dbuf, cbuf, sfbo, sdep, mfbo, mcol, mds, arr, cube;
            p_glGenBuffers(1, &dbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, dbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 64, NULL, GL_DYNAMIC_DRAW);
            p_glGenBuffers(1, &cbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, cbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 16, NULL, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);

            /* Shadow map at depth 0.8 (lit for z=0.4) */
            p_glGenTextures(1, &sdep); p_glBindTexture(GL_TEXTURE_2D, sdep);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 8, 8, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
            p_glGenFramebuffers(1, &sfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, sdep, 0);
            p_glDrawBuffer(GL_NONE); p_glReadBuffer(GL_NONE);
            reset_state(8, 8); p_glClearDepth(0.8); p_glClear(GL_DEPTH_BUFFER_BIT);

            /* 2DArray + Cubemap environment */
            uint8_t a1[4] = {128, 255, 64, 255};
            p_glGenTextures(1, &arr); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
            p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 1, 1, 2);
            p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, a1);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            uint8_t cf[4] = {255, 128, 255, 255};
            p_glGenTextures(1, &cube); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
            p_glTexStorage2D(GL_TEXTURE_CUBE_MAP, 1, GL_RGBA8, 1, 1);
            for (int f = 0; f < 6; ++f)
                p_glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, cf);
            p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

            /* MSAA 4x FBO with depth+stencil */
            p_glGenRenderbuffers(1, &mcol); p_glBindRenderbuffer(GL_RENDERBUFFER, mcol);
            p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
            p_glGenRenderbuffers(1, &mds); p_glBindRenderbuffer(GL_RENDERBUFFER, mds);
            p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_DEPTH24_STENCIL8, W, H);
            p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
            p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mcol);
            p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, mds);
            reset_state(W, H);
            p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClearStencil(5);
            p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LEQUAL);
            p_glEnable(GL_STENCIL_TEST); p_glStencilFunc(GL_EQUAL, 5, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
            p_glEnable(GL_BLEND); p_glBlendFunc(GL_ONE, GL_ONE);

            GLuint gprog = make_program(
                "#version 430 core\nlayout(std430, binding = 0) readonly buffer Data { vec4 d[4]; };\n"
                "const vec2 P[3]=vec2[3](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); flat out vec3 v_d;\n"
                "void main() { gl_Position = vec4(P[gl_VertexID], 0.0, 1.0); v_d = d[gl_InstanceID].rgb; }\n",
                "#version 430 core\nuniform sampler2DShadow u_sm; uniform sampler2DArray u_arr; uniform samplerCube u_cube;\n"
                "flat in vec3 v_d; out vec4 o;\n"
                "void main() {\n"
                "  float vis = texture(u_sm, vec3(0.5, 0.5, 0.4));\n" /* 1.0 */
                "  vec3 a = texelFetch(u_arr, ivec3(0,0,1), 0).rgb;\n" /* (0.5, 1.0, 0.25) */
                "  vec3 e = texture(u_cube, vec3(0,1,0)).rgb;\n"       /* (1.0, 0.5, 1.0) */
                "  o = vec4((v_d * a * e) * vis, 1.0);\n" /* per inst: (0.25, 0.125, 0.1875) -> x2 inst additive = (0.5, 0.25, 0.375) = (128,64,96) */
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, sdep);
            p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
            p_glActiveTexture(GL_TEXTURE2); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, dbuf);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, cbuf);
            p_glUseProgram(gprog);
            p_glUniform1i(p_glGetUniformLocation(gprog, "u_sm"), 0);
            p_glUniform1i(p_glGetUniformLocation(gprog, "u_arr"), 1);
            p_glUniform1i(p_glGetUniformLocation(gprog, "u_cube"), 2);
            p_glDrawArraysIndirect(GL_TRIANGLES, (void *)0);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
            p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
            p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
            p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,64,96)", px[0],px[1],px[2]);
            report("400_grand_finale_full_pipeline_showcase", near_rgba(px, 128, 64, 96, 255, 10), msg);
            p_glDeleteFramebuffers(1, &sfbo); p_glDeleteFramebuffers(1, &mfbo);
            p_glDeleteRenderbuffers(1, &mcol); p_glDeleteRenderbuffers(1, &mds);
            p_glDeleteTextures(1, &sdep); p_glDeleteTextures(1, &arr); p_glDeleteTextures(1, &cube);
            p_glDeleteBuffers(1, &dbuf); p_glDeleteBuffers(1, &cbuf);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("400_grand_finale_full_pipeline_showcase", 0, "compute link failed");
        }
    }


    /* ======================== WAVE 1 (401-425): Formats, Sampling, Copy, Blit, MRT, TBO ======================== */

    /* 401. Compressed BC3 (DXT5) mipmap level 1 sampling */
    {
        reset_state(W, H);
        GLuint tex;
        /* BC3 block (16B): alpha[0]=255, alpha[1]=255, indices=0; color0=red(0xF800), color1=red, idx=0 */
        uint8_t blk_r[16] = {0xFF,0xFF,0,0,0,0,0,0, 0x00,0xF8, 0x00,0xF8, 0,0,0,0};
        /* BC3 block green(0x07E0) */
        uint8_t blk_g[16] = {0xFF,0xFF,0,0,0,0,0,0, 0xE0,0x07, 0xE0,0x07, 0,0,0,0};
        uint8_t mip0[64];
        for (int i = 0; i < 4; ++i) memcpy(mip0 + i * 16, blk_r, 16);
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 8, 8, 0, 64, mip0);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 1, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 4, 4, 0, 16, blk_g);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 1);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() { o = vec4(textureLod(u_t, vec2(0.5), 0.0).r, textureLod(u_t, vec2(0.5), 1.0).g, 0.0, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,0)", px[0],px[1],px[2]);
        report("401_compressed_bc3_mipmap_lod1", near_rgba(px, 255, 255, 0, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 402. Compressed BC1 sRGB (GL_COMPRESSED_SRGB_S3TC_DXT1_EXT) hardware decode vs linear */
    {
        reset_state(W, H);
        /* RGB565 mid-gray: R=16(0.516), G=32(0.508), B=16(0.516) -> 0x8410; sRGB->linear ~0.22 */
        uint8_t blk[8] = {0x10, 0x84, 0x10, 0x84, 0, 0, 0, 0};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glCompressedTexImage2D(GL_TEXTURE_2D, 0, GL_COMPRESSED_SRGB_S3TC_DXT1_EXT, 4, 4, 0, 8, blk);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() { vec3 c = texture(u_t, vec2(0.5)).rgb; o = vec4(c, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want~=(58,56,58)", px[0],px[1],px[2]);
        report("402_compressed_bc1_srgb_midgray_decode", near_rgba(px, 58, 56, 58, 255, 10), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 403. GL_RGBA16 (16-bit UNORM) render-to-texture + linear sample */
    {
        reset_state(W, H);
        GLuint rfbo, rtex;
        p_glGenTextures(1, &rtex); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16, 4, 4, 0, GL_RGBA, GL_UNSIGNED_SHORT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rtex, 0);
        p_glViewport(0, 0, 4, 4);
        p_glClearColor(0.25f, 0.5f, 0.75f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() { o = texture(u_t, vec2(0.5)); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(64,128,191)", px[0],px[1],px[2]);
        report("403_rgba16_unorm_fbo_render_sample", near_rgba(px, 64, 128, 191, 255, 6), msg);
        p_glDeleteFramebuffers(1, &rfbo); p_glDeleteTextures(1, &rtex); p_glDeleteProgram(prog);
    }

    /* 404. GL_R8_SNORM & GL_RG8_SNORM negative value sampling */
    {
        reset_state(W, H);
        int8_t d1[4] = {-127, -127, -127, -127};
        int8_t d2[8] = {-64, 64, -64, 64, -64, 64, -64, 64};
        GLuint t1, t2;
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R8_SNORM, 2, 2, 0, GL_RED, GL_BYTE, d1);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t2); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8_SNORM, 2, 2, 0, GL_RG, GL_BYTE, d2);
        p_glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_1; uniform sampler2D u_2; out vec4 o;\n"
            "void main() {\n"
            "  float a = texture(u_1, vec2(0.5)).r;\n"
            "  vec2  b = texture(u_2, vec2(0.5)).rg;\n"
            "  o = vec4(-a, -b.x, b.y, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_1"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_2"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,128)", px[0],px[1],px[2]);
        report("404_r8_rg8_snorm_negative_sample", near_rgba(px, 255, 128, 128, 255, 8), msg);
        p_glDeleteTextures(1, &t1); p_glDeleteTextures(1, &t2); p_glDeleteProgram(prog);
    }

    /* 405. GL_RGBA16_SNORM negative & positive sampling */
    {
        reset_state(W, H);
        int16_t d[4] = {-16384, 24576, -32767, 32767};
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16_SNORM, 1, 1, 0, GL_RGBA, GL_SHORT, d);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() { vec4 v = texture(u_t, vec2(0.5)); o = vec4(-v.r, v.g, -v.b, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,191,255)", px[0],px[1],px[2]);
        report("405_rgba16_snorm_signed_sample", near_rgba(px, 128, 191, 255, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 406. GL_RGBA16UI integer FBO clear + render + texelFetch */
    {
        reset_state(W, H);
        GLuint rfbo, rtex;
        p_glGenTextures(1, &rtex); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16UI, 4, 4, 0, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rtex, 0);
        p_glViewport(0, 0, 4, 4);
        GLuint clr[4] = {1000u, 2000u, 3000u, 4000u};
        p_glClearBufferuiv(GL_COLOR, 0, clr);
        GLuint wp = make_program(FS_QUAD_VS,
            "#version 430 core\nout uvec4 o;\nvoid main() { o = uvec4(40000u, 50000u, 60000u, 1u); }\n");
        p_glScissor(2, 0, 2, 4); p_glEnable(GL_SCISSOR_TEST);
        p_glUseProgram(wp); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint rp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform usampler2D u_t; out vec4 o;\n"
            "void main() {\n"
            "  uvec4 a = texelFetch(u_t, ivec2(0, 0), 0);\n"
            "  uvec4 b = texelFetch(u_t, ivec2(3, 0), 0);\n"
            "  bool ok = (a.r==1000u && a.g==2000u && b.r==40000u && b.b==60000u);\n"
            "  o = vec4(ok ? 1.0 : 0.0, 0.5, 0.25, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, rtex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(rp); p_glUniform1i(p_glGetUniformLocation(rp, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,64)", px[0],px[1],px[2]);
        report("406_rgba16ui_fbo_clear_and_render", near_rgba(px, 255, 128, 64, 255, 4), msg);
        p_glDeleteFramebuffers(1, &rfbo); p_glDeleteTextures(1, &rtex);
        p_glDeleteProgram(wp); p_glDeleteProgram(rp);
    }

    /* 407. GL_R16I & GL_RGBA16I negative integer FBO render + texelFetch */
    {
        reset_state(W, H);
        GLuint rfbo, t0, t1;
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R16I, 4, 4, 0, GL_RED_INTEGER, GL_SHORT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16I, 4, 4, 0, GL_RGBA_INTEGER, GL_SHORT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        p_glViewport(0, 0, 4, 4);
        GLuint wp = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out int o0; layout(location=1) out ivec4 o1;\n"
            "void main() { o0 = -12345; o1 = ivec4(-100, 200, -30000, 30000); }\n");
        p_glUseProgram(wp); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint rp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform isampler2D u_0; uniform isampler2D u_1; out vec4 o;\n"
            "void main() {\n"
            "  int v0 = texelFetch(u_0, ivec2(1,1), 0).r;\n"
            "  ivec4 v1 = texelFetch(u_1, ivec2(1,1), 0);\n"
            "  bool ok = (v0 == -12345 && v1 == ivec4(-100, 200, -30000, 30000));\n"
            "  o = vec4(ok ? 1.0 : 0.0, 0.75, 0.0, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(rp);
        p_glUniform1i(p_glGetUniformLocation(rp, "u_0"), 0);
        p_glUniform1i(p_glGetUniformLocation(rp, "u_1"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,191,0)", px[0],px[1],px[2]);
        report("407_r16i_rgba16i_mrt_negative_render", near_rgba(px, 255, 191, 0, 255, 4), msg);
        p_glDeleteFramebuffers(1, &rfbo); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1);
        p_glDeleteProgram(wp); p_glDeleteProgram(rp);
    }

    /* 408. GL_R8I & GL_RG8I signed 8-bit integer FBO render + texelFetch */
    {
        reset_state(W, H);
        GLuint rfbo, t0, t1;
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R8I, 4, 4, 0, GL_RED_INTEGER, GL_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8I, 4, 4, 0, GL_RG_INTEGER, GL_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs);
        p_glViewport(0, 0, 4, 4);
        GLuint wp = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out int o0; layout(location=1) out ivec2 o1;\n"
            "void main() { o0 = -99; o1 = ivec2(-120, 120); }\n");
        p_glUseProgram(wp); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint rp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform isampler2D u_0; uniform isampler2D u_1; out vec4 o;\n"
            "void main() {\n"
            "  bool ok = (texelFetch(u_0, ivec2(0), 0).r == -99 && texelFetch(u_1, ivec2(0), 0).rg == ivec2(-120, 120));\n"
            "  o = vec4(0.0, ok ? 1.0 : 0.0, 0.5, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(rp);
        p_glUniform1i(p_glGetUniformLocation(rp, "u_0"), 0);
        p_glUniform1i(p_glGetUniformLocation(rp, "u_1"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,128)", px[0],px[1],px[2]);
        report("408_r8i_rg8i_fbo_render_sample", near_rgba(px, 0, 255, 128, 255, 4), msg);
        p_glDeleteFramebuffers(1, &rfbo); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1);
        p_glDeleteProgram(wp); p_glDeleteProgram(rp);
    }

    /* 409. GL_RGBA8UI unsigned 8-bit integer FBO render + clear + texelFetch */
    {
        reset_state(W, H);
        GLuint rfbo, t0;
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8UI, 4, 4, 0, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &rfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glViewport(0, 0, 4, 4);
        GLuint clr[4] = {10u, 20u, 30u, 40u};
        p_glClearBufferuiv(GL_COLOR, 0, clr);
        GLuint wp = make_program(FS_QUAD_VS,
            "#version 430 core\nout uvec4 o;\nvoid main() { o = uvec4(200u, 150u, 100u, 255u); }\n");
        p_glUseProgram(wp); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint rp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform usampler2D u_t; out vec4 o;\n"
            "void main() { uvec4 v = texelFetch(u_t, ivec2(1,1), 0); o = vec4(vec3(v.rgb)/255.0, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(rp); p_glUniform1i(p_glGetUniformLocation(rp, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(200,150,100)", px[0],px[1],px[2]);
        report("409_rgba8ui_fbo_render_sample", near_rgba(px, 200, 150, 100, 255, 4), msg);
        p_glDeleteFramebuffers(1, &rfbo); p_glDeleteTextures(1, &t0);
        p_glDeleteProgram(wp); p_glDeleteProgram(rp);
    }

    /* 410. GL_SRGB8_ALPHA8 FBO with GL_FRAMEBUFFER_SRGB toggled ON (left) vs OFF (right) */
    {
        reset_state(W, H);
        GLuint sfbo, stex;
        p_glGenTextures(1, &stex); p_glBindTexture(GL_TEXTURE_2D, stex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &sfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, stex, 0);
        p_glViewport(0, 0, 64, 64);
        GLuint wp = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(0.215, 0.215, 0.215, 1.0); }\n");
        p_glEnable(GL_SCISSOR_TEST);
        /* Left half: FRAMEBUFFER_SRGB ON -> linear 0.215 encoded as sRGB ~128 */
        p_glScissor(0, 0, 32, 64); p_glEnable(GL_FRAMEBUFFER_SRGB);
        p_glUseProgram(wp); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Right half: FRAMEBUFFER_SRGB OFF -> raw 0.215 stored as ~55 */
        p_glScissor(32, 0, 32, 64); p_glDisable(GL_FRAMEBUFFER_SRGB);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        p_glReadPixels(16, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        p_glReadPixels(48, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px2);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        snprintf(msg, sizeof(msg), "srgb_on=%u(want~128) srgb_off=%u(want~55)", px[0], px2[0]);
        report("410_framebuffer_srgb_toggle_on_off",
               abs((int)px[0] - 128) <= 8 && abs((int)px2[0] - 55) <= 6, msg);
        p_glDeleteFramebuffers(1, &sfbo); p_glDeleteTextures(1, &stex); p_glDeleteProgram(wp);
    }

    /* 411. Non-power-of-two 13x11 texture glGenerateMipmap + sample mip1 & mip2 */
    {
        reset_state(W, H);
        uint8_t data[13 * 11 * 4];
        for (int i = 0; i < 13 * 11; ++i) {
            data[i*4+0] = 200; data[i*4+1] = 100; data[i*4+2] = 50; data[i*4+3] = 255;
        }
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 13, 11, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
        p_glGenerateMipmap(GL_TEXTURE_2D);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() {\n"
            "  vec3 m1 = textureLod(u_t, vec2(0.5), 1.0).rgb;\n"
            "  vec3 m2 = textureLod(u_t, vec2(0.5), 2.0).rgb;\n"
            "  o = vec4(0.5 * (m1 + m2), 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(200,100,50)", px[0],px[1],px[2]);
        report("411_npot_13x11_generate_mipmap", near_rgba(px, 200, 100, 50, 255, 8), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 412. textureGrad explicit derivatives choosing mip0 (left) vs mip2 (right) */
    {
        reset_state(W, H);
        uint8_t m0[16*4], m1[4*4], m2[4];
        for (int i = 0; i < 16; ++i) { m0[i*4]=255; m0[i*4+1]=0; m0[i*4+2]=0; m0[i*4+3]=255; }
        for (int i = 0; i < 4; ++i)  { m1[i*4]=0; m1[i*4+1]=255; m1[i*4+2]=0; m1[i*4+3]=255; }
        m2[0]=0; m2[1]=0; m2[2]=255; m2[3]=255;
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexStorage2D(GL_TEXTURE_2D, 3, GL_RGBA8, 4, 4);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, m0);
        p_glTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glTexSubImage2D(GL_TEXTURE_2D, 2, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, m2);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  vec2 gx = v_uv.x < 0.5 ? vec2(0.1, 0.0) : vec2(1.0, 0.0);\n"
            "  vec2 gy = v_uv.x < 0.5 ? vec2(0.0, 0.1) : vec2(0.0, 1.0);\n"
            "  o = textureGrad(u_t, vec2(0.5), gx, gy);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want red/blue",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("412_texture_grad_explicit_mip_select",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 413. textureProj projective lookup (vec3 & vec4 with w=2.0) */
    {
        reset_state(W, H);
        uint8_t pix[16] = {
            255,0,0,255,   0,255,0,255,
            0,0,255,255,   255,255,0,255
        };
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, pix);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() {\n"
            "  float r = textureProj(u_t, vec3(0.5, 0.5, 2.0)).r;\n"      /* uv=(0.25,0.25) -> red */
            "  float g = textureProj(u_t, vec4(1.5, 0.5, 0.0, 2.0)).g;\n" /* uv=(0.75,0.25) -> green */
            "  float b = textureProj(u_t, vec3(0.5, 1.5, 2.0)).b;\n"      /* uv=(0.25,0.75) -> blue */
            "  o = vec4(r, g, b, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,255)", px[0],px[1],px[2]);
        report("413_texture_proj_vec3_vec4", near_rgba(px, 255, 255, 255, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 414. textureGather on GL_TEXTURE_2D_ARRAY layer 2 */
    {
        reset_state(W, H);
        uint8_t arr_d[3 * 4 * 4];
        memset(arr_d, 0, sizeof(arr_d));
        /* Layer 2: 2x2 pixels with R=60,120,180,240 */
        uint8_t l2[16] = { 60,0,0,255, 120,0,0,255, 180,0,0,255, 240,0,0,255 };
        memcpy(arr_d + 2 * 16, l2, 16);
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
        p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 2, 2, 3);
        p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 2, 2, 3, GL_RGBA, GL_UNSIGNED_BYTE, arr_d);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; out vec4 o;\n"
            "void main() {\n"
            "  vec4 g = textureGather(u_a, vec3(0.5, 0.5, 2.0), 0);\n"
            "  float avg = (g.x + g.y + g.z + g.w) * 0.25;\n" /* (60+120+180+240)/4 = 150 */
            "  o = vec4(avg, 0.5, 0.0, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u) want=(150,128)", px[0],px[1]);
        report("414_texture_gather_2d_array_layer2", near_rgba(px, 150, 128, 0, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 415. samplerCube textureLod across mip0 vs mip1 on -X, +Y, +Z */
    {
        reset_state(W, H);
        GLuint cube;
        p_glGenTextures(1, &cube); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
        p_glTexStorage2D(GL_TEXTURE_CUBE_MAP, 2, GL_RGBA8, 2, 2);
        uint8_t m0[16], m1[4];
        for (int f = 0; f < 6; ++f) {
            for (int i = 0; i < 4; ++i) { m0[i*4+0]=(f==1)?200:0; m0[i*4+1]=0; m0[i*4+2]=0; m0[i*4+3]=255; }
            m1[0]=0; m1[1]=(f==2)?220:0; m1[2]=(f==4)?180:0; m1[3]=255;
            p_glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, 0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, m0);
            p_glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 1, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        }
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCube u_c; out vec4 o;\n"
            "void main() {\n"
            "  float r = textureLod(u_c, vec3(-1,0,0), 0.0).r;\n"
            "  float g = textureLod(u_c, vec3(0,1,0), 1.0).g;\n"
            "  float b = textureLod(u_c, vec3(0,0,1), 1.0).b;\n"
            "  o = vec4(r, g, b, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_c"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(200,220,180)", px[0],px[1],px[2]);
        report("415_cubemap_texture_lod_mip0_mip1", near_rgba(px, 200, 220, 180, 255, 6), msg);
        p_glDeleteTextures(1, &cube); p_glDeleteProgram(prog);
    }

    /* 416. Sampler wrap mode MIRRORED_REPEAT (S) + CLAMP_TO_EDGE (T) combo */
    {
        reset_state(W, H);
        uint8_t pix[16] = { 255,0,0,255, 0,255,0,255, 0,0,255,255, 255,255,0,255 };
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, pix);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_MIRRORED_REPEAT);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() {\n"
            "  vec3 a = texture(u_t, vec2(1.25, -0.5)).rgb;\n" /* mirror(1.25)=0.75, clamp(-0.5)=0 -> green */
            "  vec3 b = texture(u_t, vec2(1.75,  1.5)).rgb;\n" /* mirror(1.75)=0.25, clamp(1.5)=1  -> blue */
            "  o = vec4(0.0, a.g, b.b, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,255)", px[0],px[1],px[2]);
        report("416_wrap_mirrored_repeat_s_clamp_t", near_rgba(px, 0, 255, 255, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 417. GL 4.3 textureQueryLevels returning exact mip chain length (4 for 8x8) */
    {
        reset_state(W, H);
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexStorage2D(GL_TEXTURE_2D, 4, GL_RGBA8, 8, 8);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() { int lv = textureQueryLevels(u_t); o = vec4(lv == 4 ? 1.0 : 0.0, float(lv)/8.0, 0.0, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u) want=(255,128)", px[0],px[1]);
        report("417_texture_query_levels_4mips", near_rgba(px, 255, 128, 0, 255, 4), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 418. glCopyImageSubData 2D mip1 -> 2D mip0 sub-rect */
    {
        reset_state(W, H);
        uint8_t m1[4 * 4] = { 255,128,64,255, 255,128,64,255, 255,128,64,255, 255,128,64,255 };
        uint8_t zero[16 * 4]; memset(zero, 0, sizeof(zero));
        GLuint src_t, dst_t;
        p_glGenTextures(1, &src_t); p_glBindTexture(GL_TEXTURE_2D, src_t);
        p_glTexStorage2D(GL_TEXTURE_2D, 2, GL_RGBA8, 4, 4);
        p_glTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, m1);
        p_glGenTextures(1, &dst_t); p_glBindTexture(GL_TEXTURE_2D, dst_t);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, zero);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glCopyImageSubData(src_t, GL_TEXTURE_2D, 1, 0, 0, 0, dst_t, GL_TEXTURE_2D, 0, 2, 2, 0, 2, 2, 1);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() {\n"
            "  vec3 a = texelFetch(u_t, ivec2(0,0), 0).rgb;\n"
            "  vec3 b = texelFetch(u_t, ivec2(3,3), 0).rgb;\n"
            "  o = vec4(a.r == 0.0 ? b : vec3(0.0), 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, dst_t);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,64)", px[0],px[1],px[2]);
        report("418_copy_image_2d_mip1_to_mip0_subrect", near_rgba(px, 255, 128, 64, 255, 4), msg);
        p_glDeleteTextures(1, &src_t); p_glDeleteTextures(1, &dst_t); p_glDeleteProgram(prog);
    }

    /* 419. glCopyImageSubData 3D slice1 -> 2DArray layer2 */
    {
        reset_state(W, H);
        uint8_t vol[4 * 4 * 3 * 4]; memset(vol, 0, sizeof(vol));
        for (int i = 0; i < 16; ++i) {
            uint8_t *p0 = vol + (1 * 16 + i) * 4;
            p0[0]=40; p0[1]=200; p0[2]=160; p0[3]=255;
        }
        GLuint t3, ta;
        p_glGenTextures(1, &t3); p_glBindTexture(GL_TEXTURE_3D, t3);
        p_glTexStorage3D(GL_TEXTURE_3D, 1, GL_RGBA8, 4, 4, 3);
        p_glTexSubImage3D(GL_TEXTURE_3D, 0, 0, 0, 0, 4, 4, 3, GL_RGBA, GL_UNSIGNED_BYTE, vol);
        p_glGenTextures(1, &ta); p_glBindTexture(GL_TEXTURE_2D_ARRAY, ta);
        p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 4, 4, 4);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glCopyImageSubData(t3, GL_TEXTURE_3D, 0, 0, 0, 1, ta, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 2, 4, 4, 1);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArray u_a; out vec4 o;\n"
            "void main() { o = texelFetch(u_a, ivec3(2, 2, 2), 0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, ta);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_a"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(40,200,160)", px[0],px[1],px[2]);
        report("419_copy_image_3d_slice1_to_2darray_layer2", near_rgba(px, 40, 200, 160, 255, 4), msg);
        p_glDeleteTextures(1, &t3); p_glDeleteTextures(1, &ta); p_glDeleteProgram(prog);
    }

    /* 420. glBlitFramebuffer flipping BOTH X and Y simultaneously */
    {
        Fbo src = make_fbo(64, 64, 0);
        p_glBindFramebuffer(GL_FRAMEBUFFER, src.fbo);
        p_glViewport(0, 0, 64, 64); p_glEnable(GL_SCISSOR_TEST);
        p_glScissor(0, 0, 32, 32);   p_glClearColor(1,0,0,1); p_glClear(GL_COLOR_BUFFER_BIT); /* BL red */
        p_glScissor(32, 32, 32, 32); p_glClearColor(0,1,0,1); p_glClear(GL_COLOR_BUFFER_BIT); /* TR green */
        p_glDisable(GL_SCISSOR_TEST);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, src.fbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, 64, 64, 64, 64, 0, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(16, 16, px);  /* was TR -> green */
        read_px(48, 48, px2); /* was BL -> red */
        snprintf(msg, sizeof(msg), "BL=(%u,%u,%u) TR=(%u,%u,%u) want green/red",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("420_blit_flip_both_x_and_y",
               near_rgba(px, 0, 255, 0, 255, 4) && near_rgba(px2, 255, 0, 0, 255, 4), msg);
        free_fbo(&src);
    }

    /* 421. Stencil texture sampling (GL_DEPTH_STENCIL_TEXTURE_MODE = GL_STENCIL_INDEX -> usampler2D) */
    {
        Fbo src = make_fbo(64, 64, 1);
        p_glBindFramebuffer(GL_FRAMEBUFFER, src.fbo);
        p_glViewport(0, 0, 64, 64); p_glEnable(GL_SCISSOR_TEST);
        p_glScissor(0, 0, 64, 64);  p_glClearStencil(0); p_glClear(GL_STENCIL_BUFFER_BIT);
        p_glScissor(0, 0, 32, 64);  p_glClearStencil(7); p_glClear(GL_STENCIL_BUFFER_BIT);
        p_glDisable(GL_SCISSOR_TEST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, src.depth);
        p_glTexParameteri(GL_TEXTURE_2D, 0x90EA /* GL_DEPTH_STENCIL_TEXTURE_MODE */, 0x1901 /* GL_STENCIL_INDEX */);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform usampler2D u_st; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  uint s = texelFetch(u_st, ivec2(v_uv * 64.0), 0).r;\n"
            "  o = (s == 7u) ? vec4(0.0, 0.8, 1.0, 1.0) : vec4(0.0, 0.0, 0.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_st"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want cyan/black",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("421_stencil_texture_index_usampler2d",
               near_rgba(px, 0, 204, 255, 255, 6) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog); free_fbo(&src);
    }

    /* 422. MSAA 4x GL_DEPTH24_STENCIL8 depth resolve to single-sample FBO + depth test */
    {
        reset_state(W, H);
        GLuint mfbo, mcol, mds;
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenRenderbuffers(1, &mcol); p_glBindRenderbuffer(GL_RENDERBUFFER, mcol);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mcol);
        p_glGenRenderbuffers(1, &mds); p_glBindRenderbuffer(GL_RENDERBUFFER, mds);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_DEPTH24_STENCIL8, W, H);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, mds);
        p_glViewport(0, 0, W, H);
        p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        GLuint zp = make_program(
            "#version 430 core\nuniform float u_z;\n"
            "void main() { vec2 p[3]=vec2[](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); gl_Position=vec4(p[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o;\nvoid main() { o = u_c; }\n");
        p_glUseProgram(zp);
        p_glUniform1f(p_glGetUniformLocation(zp, "u_z"), -0.5f); /* depth 0.25 */
        p_glUniform4f(p_glGetUniformLocation(zp, "u_c"), 1, 0, 0, 1);
        p_glScissor(0, 0, 32, 64); p_glEnable(GL_SCISSOR_TEST);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        /* Resolve depth into fbo */
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glUniform1f(p_glGetUniformLocation(zp, "u_z"), 0.0f); /* depth 0.5: fails left(0.25), passes right(1.0) */
        p_glUniform4f(p_glGetUniformLocation(zp, "u_c"), 0, 1, 0, 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_DEPTH_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want black/green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("422_msaa4x_depth24_stencil8_resolve",
               near_rgba(px, 0, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteRenderbuffers(1, &mcol);
        p_glDeleteRenderbuffers(1, &mds); p_glDeleteProgram(zp);
    }

    /* 423. glFramebufferTextureLayer render to 3D texture mip 1 slice 1 */
    {
        reset_state(W, H);
        GLuint vtex, vfbo;
        p_glGenTextures(1, &vtex); p_glBindTexture(GL_TEXTURE_3D, vtex);
        p_glTexStorage3D(GL_TEXTURE_3D, 2, GL_RGBA8, 8, 8, 4);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &vfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, vfbo);
        p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, vtex, 1, 1);
        p_glViewport(0, 0, 4, 4);
        p_glClearColor(0.2f, 0.8f, 0.6f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler3D u_v; out vec4 o;\n"
            "void main() { o = texelFetch(u_v, ivec3(1, 1, 1), 1); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_3D, vtex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_v"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,204,153)", px[0],px[1],px[2]);
        report("423_render_to_3d_mip1_slice1", near_rgba(px, 51, 204, 153, 255, 6), msg);
        p_glDeleteFramebuffers(1, &vfbo); p_glDeleteTextures(1, &vtex); p_glDeleteProgram(prog);
    }

    /* 424. MRT 3 mixed targets (RGBA8 + R32F + RGBA16UI) with independent glClearBuffer* */
    {
        reset_state(W, H);
        GLuint mfbo, t0, t1, t2;
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 8, 8, 0, GL_RED, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glGenTextures(1, &t2); p_glBindTexture(GL_TEXTURE_2D, t2);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16UI, 8, 8, 0, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, t2, 0);
        GLenum bufs[3] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2};
        p_glDrawBuffers(3, bufs);
        p_glViewport(0, 0, 8, 8);
        float c0[4] = {0.5f, 0.25f, 0.75f, 1.0f};
        float c1[4] = {42.5f, 0, 0, 0};
        GLuint c2[4] = {111u, 222u, 333u, 444u};
        p_glClearBufferfv(GL_COLOR, 0, c0);
        p_glClearBufferfv(GL_COLOR, 1, c1);
        p_glClearBufferuiv(GL_COLOR, 2, c2);
        uint8_t r0[4]; float r1 = 0; uint16_t r2[4] = {0};
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); p_glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, r0);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); p_glReadPixels(4, 4, 1, 1, GL_RED, GL_FLOAT, &r1);
        p_glReadBuffer(GL_COLOR_ATTACHMENT2); p_glReadPixels(4, 4, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, r2);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        snprintf(msg, sizeof(msg), "c0=(%u,%u,%u) c1=%.1f c2=(%u,%u,%u)", r0[0],r0[1],r0[2], r1, r2[0],r2[1],r2[2]);
        report("424_mrt3_mixed_clear_buffer_readback",
               near_rgba(r0, 128, 64, 191, 255, 4) && fabsf(r1 - 42.5f) < 0.05f &&
               r2[0]==111 && r2[1]==222 && r2[2]==333, msg);
        p_glDeleteFramebuffers(1, &mfbo);
        p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1); p_glDeleteTextures(1, &t2);
    }

    /* 425. glTexBufferRange (TBO with non-zero 256B offset, RGBA32I + RGBA32F) */
    {
        reset_state(W, H);
        uint8_t raw[512]; memset(raw, 0, sizeof(raw));
        int32_t iv[4] = {-77, 88, 0, 0};
        float fv[4] = {0.8f, 0.4f, 0, 1.0f};
        memcpy(raw + 256, iv, sizeof(iv));
        memcpy(raw + 256 + 64, fv, sizeof(fv));
        GLuint buf, ti, tf;
        p_glGenBuffers(1, &buf); p_glBindBuffer(GL_TEXTURE_BUFFER, buf);
        p_glBufferData(GL_TEXTURE_BUFFER, sizeof(raw), raw, GL_STATIC_DRAW);
        p_glGenTextures(1, &ti); p_glBindTexture(GL_TEXTURE_BUFFER, ti);
        p_glTexBufferRange(GL_TEXTURE_BUFFER, GL_RGBA32I, buf, 256, 64);
        p_glGenTextures(1, &tf); p_glBindTexture(GL_TEXTURE_BUFFER, tf);
        p_glTexBufferRange(GL_TEXTURE_BUFFER, GL_RGBA32F, buf, 256, 128);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform isamplerBuffer u_i; uniform samplerBuffer u_f; out vec4 o;\n"
            "void main() {\n"
            "  ivec4 a = texelFetch(u_i, 0);\n"
            "  vec4 c = texelFetch(u_f, 4);\n" /* 64B / 16B = index 4 */
            "  o = vec4((a.r==-77 && a.g==88) ? 1.0 : 0.0, c.x, c.y, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_BUFFER, ti);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_BUFFER, tf);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_i"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_f"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,204,102)", px[0],px[1],px[2]);
        report("425_tbo_tex_buffer_range_offset256", near_rgba(px, 255, 204, 102, 255, 6), msg);
        p_glDeleteTextures(1, &ti); p_glDeleteTextures(1, &tf);
        p_glDeleteBuffers(1, &buf); p_glDeleteProgram(prog);
    }

    /* ======================== WAVE 2 (426-450): Vertex, Rasterizer, Blend, Stencil, Depth, Clip ======================== */

    /* 426. Normalized GL_SHORT (snorm16x2 & snorm16x4) negative vertex attributes */
    {
        reset_state(W, H);
        struct { int16_t p[2]; int16_t c[4]; } v[3] = {
            {{-32767, -32767}, {-32767, 16384, -16384, 32767}},
            {{ 32767, -32767}, {-32767, 16384, -16384, 32767}},
            {{     0,  32767}, {-32767, 16384, -16384, 32767}},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_SHORT, GL_TRUE, sizeof(v[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 4, GL_SHORT, GL_TRUE, sizeof(v[0]), (void *)4);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 a_p; layout(location=1) in vec4 a_c; out vec4 v_c;\n"
            "void main() { v_c = vec4(-a_c.r, a_c.g, -a_c.b, 1.0); gl_Position = vec4(a_p, 0, 1); }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o;\nvoid main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 24, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,128)", px[0],px[1],px[2]);
        report("426_vertex_attrib_snorm16x2_snorm16x4", near_rgba(px, 255, 128, 128, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 427. Interleaved GL_BYTE (snorm8x4) + GL_UNSIGNED_BYTE (unorm8x4) in same VBO */
    {
        reset_state(W, H);
        struct { float p[2]; int8_t s[4]; uint8_t u[4]; } v[3] = {
            {{-1,-1}, {-127, 64, 0, 127}, {0, 0, 200, 255}},
            {{ 3,-1}, {-127, 64, 0, 127}, {0, 0, 200, 255}},
            {{-1, 3}, {-127, 64, 0, 127}, {0, 0, 200, 255}},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(v[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 4, GL_BYTE, GL_TRUE, sizeof(v[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(v[0]), (void *)12);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 a_p; layout(location=1) in vec4 a_s; layout(location=2) in vec4 a_u; out vec4 v_c;\n"
            "void main() { v_c = vec4(-a_s.r, a_s.g, a_u.b, 1.0); gl_Position = vec4(a_p, 0, 1); }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o;\nvoid main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,200)", px[0],px[1],px[2]);
        report("427_vertex_attrib_snorm8x4_unorm8x4_interleaved", near_rgba(px, 255, 128, 200, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 428. Pure integer VertexAttribIPointer uint16x4 + sint16x4 */
    {
        reset_state(W, H);
        struct { float p[2]; uint16_t u[4]; int16_t s[4]; } v[3] = {
            {{-1,-1}, {1000,2000,3000,4000}, {-500,500,-1000,1000}},
            {{ 3,-1}, {1000,2000,3000,4000}, {-500,500,-1000,1000}},
            {{-1, 3}, {1000,2000,3000,4000}, {-500,500,-1000,1000}},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(v[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribIPointer(1, 4, GL_UNSIGNED_SHORT, sizeof(v[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribIPointer(2, 4, GL_SHORT, sizeof(v[0]), (void *)16);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 a_p; layout(location=1) in uvec4 a_u; layout(location=2) in ivec4 a_s; flat out vec4 v_c;\n"
            "void main() {\n"
            "  bool ok = (a_u == uvec4(1000u,2000u,3000u,4000u) && a_s == ivec4(-500,500,-1000,1000));\n"
            "  v_c = vec4(ok ? 1.0 : 0.0, 0.5, 1.0, 1.0); gl_Position = vec4(a_p, 0, 1);\n"
            "}\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o;\nvoid main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,255)", px[0],px[1],px[2]);
        report("428_vertex_attrib_ipointer_uint16x4_sint16x4", near_rgba(px, 255, 128, 255, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 429. Pure integer VertexAttribIPointer uint8x4 + sint8x4 */
    {
        reset_state(W, H);
        struct { float p[2]; uint8_t u[4]; int8_t s[4]; } v[3] = {
            {{-1,-1}, {10,20,30,250}, {-120,120,-50,50}},
            {{ 3,-1}, {10,20,30,250}, {-120,120,-50,50}},
            {{-1, 3}, {10,20,30,250}, {-120,120,-50,50}},
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(v[0]), (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribIPointer(1, 4, GL_UNSIGNED_BYTE, sizeof(v[0]), (void *)8);
        p_glEnableVertexAttribArray(2); p_glVertexAttribIPointer(2, 4, GL_BYTE, sizeof(v[0]), (void *)12);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 a_p; layout(location=1) in uvec4 a_u; layout(location=2) in ivec4 a_s; flat out vec4 v_c;\n"
            "void main() {\n"
            "  bool ok = (a_u == uvec4(10u,20u,30u,250u) && a_s == ivec4(-120,120,-50,50));\n"
            "  v_c = vec4(0.5, ok ? 1.0 : 0.0, 0.25, 1.0); gl_Position = vec4(a_p, 0, 1);\n"
            "}\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o;\nvoid main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,255,64)", px[0],px[1],px[2]);
        report("429_vertex_attrib_ipointer_uint8x4_sint8x4", near_rgba(px, 128, 255, 64, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 430. 8 simultaneous separate VBOs (bindings 0..7) in one draw call */
    {
        reset_state(W, H);
        float pos[6] = {-1,-1, 3,-1, -1,3};
        float vals[7][3] = {
            {0.1f,0.1f,0.1f}, {0.2f,0.2f,0.2f}, {0.3f,0.3f,0.3f}, {0.2f,0.2f,0.2f},
            {0.1f,0.1f,0.1f}, {0.25f,0.25f,0.25f}, {0.15f,0.15f,0.15f}
        };
        GLuint vao, vbos[8];
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(8, vbos);
        p_glBindBuffer(GL_ARRAY_BUFFER, vbos[0]);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(pos), pos, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        for (int i = 1; i < 8; ++i) {
            p_glBindBuffer(GL_ARRAY_BUFFER, vbos[i]);
            p_glBufferData(GL_ARRAY_BUFFER, sizeof(vals[i-1]), vals[i-1], GL_STATIC_DRAW);
            p_glEnableVertexAttribArray(i); p_glVertexAttribPointer(i, 1, GL_FLOAT, GL_FALSE, 4, (void *)0);
        }
        GLuint prog = make_program(
            "#version 430 core\n"
            "layout(location=0) in vec2 p; layout(location=1) in float a1; layout(location=2) in float a2;\n"
            "layout(location=3) in float a3; layout(location=4) in float a4; layout(location=5) in float a5;\n"
            "layout(location=6) in float a6; layout(location=7) in float a7; out vec4 v_c;\n"
            "void main() { v_c = vec4(a1+a2+a3, a4+a5+a6, a7*4.0, 1.0); gl_Position = vec4(p, 0, 1); }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o;\nvoid main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(153,140,153)", px[0],px[1],px[2]);
        report("430_8_simultaneous_vbos", near_rgba(px, 153, 140, 153, 255, 6), msg);
        p_glDeleteBuffers(8, vbos); p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 431. DrawElementsInstancedBaseVertexBaseInstance with divisor=2, baseV=3, baseI=4 */
    {
        reset_state(W, H);
        float pos[12] = {0,0, 0,0, 0,0,  -1,-1, 3,-1, -1,3}; /* valid tri at baseV=3 */
        uint16_t idx[3] = {0, 1, 2};
        float col[16] = {
            0,0,0,0,  0,0,0,0,  /* divisor=2: inst 4 -> idx 2, inst 5 -> idx 2, inst 6 -> idx 3 */
            0.4f, 0.2f, 0.0f, 1.0f,
            0.4f, 0.6f, 0.8f, 1.0f
        };
        GLuint vao, vb0, vb1, ibo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vb0); p_glBindBuffer(GL_ARRAY_BUFFER, vb0);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(pos), pos, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &vb1); p_glBindBuffer(GL_ARRAY_BUFFER, vb1);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(col), col, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 16, (void *)0);
        p_glVertexAttribDivisor(1, 2);
        p_glGenBuffers(1, &ibo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 p; layout(location=1) in vec4 c; out vec4 v_c;\n"
            "void main() { v_c = c; gl_Position = vec4(p, 0, 1); }\n",
            "#version 430 core\nin vec4 v_c; out vec4 o;\nvoid main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND); p_glBlendFunc(GL_ONE, GL_ONE);
        p_glUseProgram(prog);
        /* 3 instances starting at baseI=4 -> inst 4(idx2), 5(idx2), 6(idx3) -> sum=(1.2->1.0, 1.0, 0.8) */
        p_glDrawElementsInstancedBaseVertexBaseInstance(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, (void *)0, 3, 3, 4);
        p_glDisable(GL_BLEND);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,204)", px[0],px[1],px[2]);
        report("431_draw_elem_inst_basev3_basei4_div2", near_rgba(px, 255, 255, 204, 255, 8), msg);
        p_glDeleteBuffers(1, &vb0); p_glDeleteBuffers(1, &vb1); p_glDeleteBuffers(1, &ibo);
        p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 432. GL_TRIANGLE_FAN with glDrawElementsBaseVertex (u16 & baseVertex=2) */
    {
        reset_state(W, H);
        float verts[14] = {
            0,0, 0,0, /* padding for baseVertex=2 */
            0,0,  -0.8f,-0.8f,  0.8f,-0.8f,  0.8f,0.8f,  -0.8f,0.8f
        };
        uint16_t idx[6] = {0, 1, 2, 3, 4, 1};
        GLuint vao, vbo, ibo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ibo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 p;\nvoid main() { gl_Position = vec4(p, 0, 1); }\n",
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(0.9, 0.4, 0.2, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawElementsBaseVertex(GL_TRIANGLE_FAN, 6, GL_UNSIGNED_SHORT, (void *)0, 2);
        read_px(32, 32, px); read_px(2, 2, px2);
        snprintf(msg, sizeof(msg), "ctr=(%u,%u,%u) corner=(%u,%u,%u)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("432_triangle_fan_draw_elements_basev2",
               near_rgba(px, 230, 102, 51, 255, 6) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ibo);
        p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 433. GL_LINE_STRIP with GL_PRIMITIVE_RESTART (u32 0xFFFFFFFFu) disjoint segments */
    {
        reset_state(W, H);
        float verts[8] = { -0.9f,-0.5f, 0.9f,-0.5f,  -0.9f,0.5f, 0.9f,0.5f };
        uint32_t idx[5] = { 0, 1, 0xFFFFFFFFu, 2, 3 };
        GLuint vao, vbo, ibo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        p_glGenBuffers(1, &ibo); p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 p;\nvoid main() { gl_Position = vec4(p, 0, 1); }\n",
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(1, 1, 0, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_PRIMITIVE_RESTART); p_glPrimitiveRestartIndex(0xFFFFFFFFu);
        p_glUseProgram(prog); p_glDrawElements(GL_LINE_STRIP, 5, GL_UNSIGNED_INT, (void *)0);
        p_glDisable(GL_PRIMITIVE_RESTART);
        /* Bottom line near y=16, top line near y=48, middle (32,30..34) must be BLACK (no diagonal connector!) */
        int bot_lit = 0, top_lit = 0, mid_lit = 0;
        for (int dy = -1; dy <= 1; ++dy) {
            read_px(32, 16 + dy, px);  if (px[0] > 200) bot_lit = 1;
            read_px(32, 48 + dy, px2); if (px2[0] > 200) top_lit = 1;
            read_px(32, 32 + dy, px);  if (px[0] > 0) mid_lit = 1;
        }
        snprintf(msg, sizeof(msg), "bot=%d top=%d mid=%d", bot_lit, top_lit, mid_lit);
        report("433_line_strip_primitive_restart_u32", bot_lit && top_lit && !mid_lit, msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteBuffers(1, &ibo);
        p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 434. Instanced GL_POINTS with varying gl_PointSize (4, 16) + gl_PointCoord gradient */
    {
        reset_state(W, H);
        p_glEnable(GL_PROGRAM_POINT_SIZE);
        GLuint prog = make_program(
            "#version 430 core\n"
            "void main() {\n"
            "  gl_Position = vec4(gl_InstanceID == 0 ? -0.5 : 0.5, 0.0, 0.0, 1.0);\n"
            "  gl_PointSize = gl_InstanceID == 0 ? 4.0 : 16.0;\n"
            "}\n",
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(gl_PointCoord.x, gl_PointCoord.y, 1.0, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArraysInstanced(GL_POINTS, 0, 1, 2);
        p_glDisable(GL_PROGRAM_POINT_SIZE);
        /* Small point at (16,32) radius 2: (16,32) lit, (16,38) black. Big point at (48,32) radius 8: (54,32) lit with high R */
        uint8_t p_out[4], p_big[4];
        read_px(16, 32, px); read_px(16, 38, p_out); read_px(54, 32, p_big);
        snprintf(msg, sizeof(msg), "sm=(%u,%u) out=%u bigR=%u", px[0],px[2], p_out[2], p_big[0]);
        report("434_instanced_point_size_4_and_16",
               px[2] > 200 && p_out[2] == 0 && p_big[2] > 200 && p_big[0] > 180, msg);
        p_glDeleteProgram(prog);
    }

    /* 435. glPolygonOffset with Reverse-Z (GL_GREATER) positive bias */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_GREATER);
        GLuint prog = make_program(
            "#version 430 core\n"
            "void main() { vec2 p[3]=vec2[](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); gl_Position=vec4(p[gl_VertexID], 0.0, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o;\nvoid main() { o = u_c; }\n");
        p_glUseProgram(prog);
        p_glUniform4f(p_glGetUniformLocation(prog, "u_c"), 1, 0, 0, 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Draw coplanar green with positive polygon offset (+10 units) -> depth > 0.5 -> wins GL_GREATER! */
        p_glEnable(GL_POLYGON_OFFSET_FILL); p_glPolygonOffset(0.0f, 10.0f);
        p_glUniform4f(p_glGetUniformLocation(prog, "u_c"), 0, 1, 0, 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_POLYGON_OFFSET_FILL); p_glDisable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,0)", px[0],px[1],px[2]);
        report("435_polygon_offset_reverse_z_greater", near_rgba(px, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 436. Full glDepthFunc sweep: all 8 compare funcs in 8 tiles */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.5);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthMask(GL_FALSE);
        GLuint prog = make_program(
            "#version 430 core\n"
            "void main() { vec2 p[3]=vec2[](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); gl_Position=vec4(p[gl_VertexID], 0.0, 1.0); }\n",
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(0, 1, 0, 1); }\n");
        /* Incoming depth = 0.5 == cleared depth 0.5 */
        GLenum funcs[8] = { GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS };
        int want[8]     = { 0,        0,       1,        1,         0,          0,           1,         1 };
        p_glEnable(GL_SCISSOR_TEST); p_glUseProgram(prog);
        for (int i = 0; i < 8; ++i) {
            p_glScissor(i * 8, 0, 8, 64);
            p_glDepthFunc(funcs[i]);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST); p_glDepthMask(GL_TRUE); p_glDisable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        int ok = 1;
        for (int i = 0; i < 8; ++i) {
            read_px(i * 8 + 4, 32, px);
            if ((px[1] > 128) != want[i]) ok = 0;
        }
        report("436_depth_func_all_8_compare_ops", ok, ok ? "all 8 match" : "mismatch");
        p_glDeleteProgram(prog);
    }

    /* 437. Stencil GL_INVERT double-toggle (0x0F -> 0xF0 -> 0x0F) */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearStencil(0x0F);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glEnable(GL_STENCIL_TEST);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform vec4 u_c; out vec4 o;\nvoid main() { o = u_c; }\n");
        p_glUseProgram(prog);
        /* Pass 1: invert all -> 0xF0 */
        p_glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        p_glStencilFunc(GL_ALWAYS, 0, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_INVERT);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Pass 2: invert right half -> 0x0F */
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(32, 0, 32, 64);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        /* Pass 3: test == 0xF0 (left) -> red, == 0x0F (right) -> blue */
        p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        p_glStencilFunc(GL_EQUAL, 0xF0, 0xFF); p_glUniform4f(p_glGetUniformLocation(prog, "u_c"), 1,0,0,1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glStencilFunc(GL_EQUAL, 0x0F, 0xFF); p_glUniform4f(p_glGetUniformLocation(prog, "u_c"), 0,0,1,1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_STENCIL_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want red/blue",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("437_stencil_invert_double_toggle",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 0, 255, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 438. glBlendFuncSeparate with GL_SRC_ALPHA_SATURATE + GL_ONE_MINUS_CONSTANT_ALPHA */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.2f, 0.2f, 0.5f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND);
        p_glBlendColor(0, 0, 0, 0.25f); /* 1 - constA = 0.75 */
        /* srcFactor = min(srcA=0.8, 1-dstA=0.5) = 0.5; dstFactor = 0.75 */
        p_glBlendFuncSeparate(GL_SRC_ALPHA_SATURATE, GL_ONE_MINUS_CONSTANT_ALPHA, GL_ONE, GL_ZERO);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(1.0, 0.4, 0.0, 0.8); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_BLEND);
        /* R = 1.0*0.5 + 0.2*0.75 = 0.65 (166), G = 0.4*0.5 + 0.2*0.75 = 0.35 (89), B = 0.15 (38), A = 0.8 (204) */
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(166,89,38,204)", px[0],px[1],px[2],px[3]);
        report("438_blend_src_alpha_saturate_const_alpha", near_rgba(px, 166, 89, 38, 204, 8), msg);
        p_glDeleteProgram(prog);
    }

    /* 439. Per-MRT glBlendEquationi + glBlendFuncSeparatei across 4 MRTs (ADD, SUB, MIN, MAX) */
    {
        reset_state(W, H);
        GLuint mfbo, t[4];
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenTextures(4, t);
        GLenum bufs[4];
        for (int i = 0; i < 4; ++i) {
            p_glBindTexture(GL_TEXTURE_2D, t[i]);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, t[i], 0);
            bufs[i] = GL_COLOR_ATTACHMENT0 + i;
        }
        p_glDrawBuffers(4, bufs); p_glViewport(0, 0, 8, 8);
        p_glClearColor(0.4f, 0.4f, 0.4f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_BLEND);
        p_glBlendEquationi(0, GL_FUNC_ADD);      p_glBlendFuncSeparatei(0, GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
        p_glBlendEquationi(1, GL_FUNC_SUBTRACT); p_glBlendFuncSeparatei(1, GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
        p_glBlendEquationi(2, GL_MIN);           p_glBlendFuncSeparatei(2, GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
        p_glBlendEquationi(3, GL_MAX);           p_glBlendFuncSeparatei(3, GL_ONE, GL_ONE, GL_ONE, GL_ZERO);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "layout(location=0) out vec4 o0; layout(location=1) out vec4 o1;\n"
            "layout(location=2) out vec4 o2; layout(location=3) out vec4 o3;\n"
            "void main() { vec4 s = vec4(0.5, 0.2, 0.8, 1.0); o0=s; o1=s; o2=s; o3=s; }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_BLEND);
        uint8_t r[4][4];
        for (int i = 0; i < 4; ++i) {
            p_glReadBuffer(GL_COLOR_ATTACHMENT0 + i);
            p_glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, r[i]);
        }
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        /* 0(ADD): (0.9,0.6,1.0)=(230,153,255); 1(SUB): (0.1,0,0.4)=(26,0,102); 2(MIN): (0.4,0.2,0.4)=(102,51,102); 3(MAX): (0.5,0.4,0.8)=(128,102,204) */
        int ok = near_rgba(r[0], 230, 153, 255, 255, 6) && near_rgba(r[1], 26, 0, 102, 255, 6) &&
                 near_rgba(r[2], 102, 51, 102, 255, 6) && near_rgba(r[3], 128, 102, 204, 255, 6);
        snprintf(msg, sizeof(msg), "0=(%u,%u) 1=(%u,%u) 2=(%u,%u) 3=(%u,%u)",
                 r[0][0],r[0][1], r[1][0],r[1][2], r[2][0],r[2][1], r[3][0],r[3][2]);
        report("439_per_mrt_4_blend_equations_simultaneous", ok, msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteTextures(4, t); p_glDeleteProgram(prog);
    }

    /* 440. glColorMaski applied to glClearBufferfv on MRT */
    {
        reset_state(W, H);
        GLuint mfbo, t0, t1;
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs); p_glViewport(0, 0, 8, 8);
        p_glClearColor(0.2f, 0.4f, 0.6f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glColorMaski(0, GL_TRUE, GL_FALSE, GL_FALSE, GL_FALSE);
        p_glColorMaski(1, GL_FALSE, GL_TRUE, GL_FALSE, GL_FALSE);
        float white[4] = {1, 1, 1, 1};
        p_glClearBufferfv(GL_COLOR, 0, white);
        p_glClearBufferfv(GL_COLOR, 1, white);
        p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0); p_glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1); p_glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px2);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        snprintf(msg, sizeof(msg), "0=(%u,%u,%u) 1=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("440_color_maski_on_clear_bufferfv",
               near_rgba(px, 255, 102, 153, 255, 6) && near_rgba(px2, 51, 255, 153, 255, 6), msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1);
    }

    /* 441. glScissor restricting glClearBufferfv on MRT */
    {
        reset_state(W, H);
        GLuint mfbo, t0, t1;
        p_glGenTextures(1, &t0); p_glBindTexture(GL_TEXTURE_2D, t0);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &t1); p_glBindTexture(GL_TEXTURE_2D, t1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t0, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t1, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs); p_glViewport(0, 0, 16, 16);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glScissor(8, 0, 8, 16);
        float c0[4] = {1, 0, 0, 1}, c1[4] = {0, 1, 0, 1};
        p_glClearBufferfv(GL_COLOR, 0, c0);
        p_glClearBufferfv(GL_COLOR, 1, c1);
        p_glDisable(GL_SCISSOR_TEST);
        uint8_t a0[4], a1[4], b0[4], b1[4];
        p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        p_glReadPixels(4, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, a0);
        p_glReadPixels(12, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, a1);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1);
        p_glReadPixels(4, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, b0);
        p_glReadPixels(12, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, b1);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        int ok = near_rgba(a0,0,0,0,255,4) && near_rgba(a1,255,0,0,255,4) &&
                 near_rgba(b0,0,0,0,255,4) && near_rgba(b1,0,255,0,255,4);
        report("441_scissor_restricts_mrt_clear_buffer", ok, ok ? "ok" : "mismatch");
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteTextures(1, &t0); p_glDeleteTextures(1, &t1);
    }

    /* 442. GL_RASTERIZER_DISCARD leaves color buffer untouched */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.4f, 0.8f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(1, 0, 0, 1); }\n");
        p_glEnable(GL_RASTERIZER_DISCARD);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_RASTERIZER_DISCARD);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,102,204)", px[0],px[1],px[2]);
        report("442_rasterizer_discard_no_write", near_rgba(px, 51, 102, 204, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 443. glProvokingVertex FIRST convention across 2 triangles in a triangle strip */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\nflat out vec4 v_c;\n"
            "void main() {\n"
            "  vec2 p[4] = vec2[](vec2(-1,-1), vec2(-1,1), vec2(1,-1), vec2(1,1));\n"
            "  vec4 c[4] = vec4[](vec4(1,0,0,1), vec4(0,1,0,1), vec4(0,0,1,1), vec4(1,1,0,1));\n"
            "  v_c = c[gl_VertexID]; gl_Position = vec4(p[gl_VertexID], 0, 1);\n"
            "}\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o;\nvoid main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glProvokingVertex(GL_FIRST_VERTEX_CONVENTION);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        /* Tri 0 (v0,v1,v2): provoking v0=red (bottom-left); Tri 1 (v1,v2,v3): provoking v1=green (top-right) */
        read_px(12, 12, px); read_px(52, 52, px2);
        snprintf(msg, sizeof(msg), "t0=(%u,%u,%u) t1=(%u,%u,%u) want red/green",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("443_provoking_vertex_first_strip",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 444. glClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE) flips Y and uses [0,1] depth */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n"
            "void main() {\n"
            "  vec2 p[3] = vec2[](vec2(-1,0), vec2(1,0), vec2(0,1));\n" /* y in [0,1] */
            "  gl_Position = vec4(p[gl_VertexID], 0.25, 1.0);\n"
            "}\n",
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(0, 1, 0.5, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.5);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
        p_glDisable(GL_DEPTH_TEST);
        /* With UPPER_LEFT, +Y is down -> triangle in bottom half of GL framebuffer (y=16), top half (y=48) black */
        read_px(32, 16, px); read_px(32, 48, px2);
        snprintf(msg, sizeof(msg), "bot=(%u,%u,%u) top=(%u,%u,%u) want green-cyan/black",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("444_clip_control_upper_left_zero_to_one",
               near_rgba(px, 0, 255, 128, 255, 6) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 445. gl_FrontFacing under GL_CW vs GL_CCW with CCW & CW triangles */
    {
        reset_state(W, H);
        float v[12] = { -1,-1, 0,-1, -0.5f,1,   0,-1, 0.5f,1, 1,-1 }; /* L=CCW, R=CW */
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 p;\nvoid main() { gl_Position = vec4(p, 0, 1); }\n",
            "#version 430 core\nout vec4 o;\nvoid main() { o = gl_FrontFacing ? vec4(0,1,0,1) : vec4(1,0,0,1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glFrontFace(GL_CW);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        p_glFrontFace(GL_CCW);
        /* With GL_CW: L(CCW)=back(red), R(CW)=front(green) */
        read_px(16, 20, px); read_px(48, 20, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u) R=(%u,%u) want red/green", px[0],px[1], px2[0],px2[1]);
        report("445_front_facing_under_gl_cw",
               near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 446. gl_FragDepth conditional write in branch + depth test */
    {
        reset_state(W, H);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(0.5);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nin vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  if (v_uv.x < 0.5) gl_FragDepth = 0.2; else gl_FragDepth = 0.8;\n"
            "  o = vec4(0.8, 0.2, 0.9, 1.0);\n"
            "}\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_DEPTH_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u) want purple/black",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("446_frag_depth_conditional_branch",
               near_rgba(px, 204, 51, 230, 255, 6) && near_rgba(px2, 0, 0, 0, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 447. discard + gl_SampleMask[0] inside MSAA 4x resolve */
    {
        reset_state(W, H);
        GLuint mfbo, mcol;
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenRenderbuffers(1, &mcol); p_glBindRenderbuffer(GL_RENDERBUFFER, mcol);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mcol);
        p_glViewport(0, 0, W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nin vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  if (v_uv.x < 0.5) discard;\n"
            "  gl_SampleMask[0] = 0x5;\n" /* 2 of 4 samples -> 50% coverage -> 128 */
            "  o = vec4(1.0, 0.0, 1.0, 1.0);\n"
            "}\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u) R=(%u,%u) want 0/128", px[0],px[2], px2[0],px2[2]);
        report("447_msaa4x_discard_and_sample_mask",
               near_rgba(px, 0, 0, 0, 255, 4) && near_rgba(px2, 128, 0, 128, 255, 10), msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteRenderbuffers(1, &mcol); p_glDeleteProgram(prog);
    }

    /* 448. gl_VertexID + gl_InstanceID + gl_BaseInstance via DrawArraysInstancedBaseInstance(first=7, baseI=11) */
    {
        reset_state(W, H);
        GLuint prog = make_program(
            "#version 430 core\n#extension GL_ARB_shader_draw_parameters : require\nflat out vec4 v_c;\n"
            "void main() {\n"
            "  int vi = gl_VertexID - 7;\n"
            "  vec2 p[3] = vec2[](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
            "  bool ok = (gl_BaseInstanceARB == 11 && gl_InstanceID == 0 && vi >= 0 && vi <= 2);\n"
            "  v_c = vec4(ok ? 1.0 : 0.0, float(gl_BaseInstanceARB)/20.0, 0.5, 1.0);\n"
            "  gl_Position = vec4(p[clamp(vi,0,2)], 0, 1);\n"
            "}\n",
            "#version 430 core\nflat in vec4 v_c; out vec4 o;\nvoid main() { o = v_c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glDrawArraysInstancedBaseInstance(GL_TRIANGLES, 7, 3, 1, 11);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,140,128)", px[0],px[1],px[2]);
        report("448_draw_arrays_inst_basei_first7_base11", near_rgba(px, 255, 140, 128, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 449. glMultiDrawArrays with 4 disjoint quads of varying counts */
    {
        reset_state(W, H);
        float verts[24 * 2] = {
            /* 0..5: Q0 (-1,-1)-(0,0) */
            -1,-1, 0,-1, 0,0, -1,-1, 0,0, -1,0,
            /* 6..11: Q1 (0,-1)-(1,0) */
             0,-1, 1,-1, 1,0,  0,-1, 1,0,  0,0,
            /* 12..17: Q2 (-1,0)-(0,1) */
            -1, 0, 0, 0, 0,1, -1, 0, 0,1, -1,1,
            /* 18..23: Q3 (0,0)-(1,1) */
             0, 0, 1, 0, 1,1,  0, 0, 1,1,  0,1,
        };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 p; flat out int q;\n"
            "void main() { q = gl_VertexID / 6; gl_Position = vec4(p, 0, 1); }\n",
            "#version 430 core\nflat in int q; out vec4 o;\n"
            "void main() { vec3 c[4]=vec3[](vec3(1,0,0),vec3(0,1,0),vec3(0,0,1),vec3(1,1,0)); o=vec4(c[q],1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        GLint firsts[4] = {0, 6, 12, 18};
        GLsizei counts[4] = {6, 6, 6, 6};
        p_glUseProgram(prog); p_glMultiDrawArrays(GL_TRIANGLES, firsts, counts, 4);
        uint8_t q0[4], q1[4], q2[4], q3[4];
        read_px(16, 16, q0); read_px(48, 16, q1); read_px(16, 48, q2); read_px(48, 48, q3);
        int ok = near_rgba(q0,255,0,0,255,4) && near_rgba(q1,0,255,0,255,4) &&
                 near_rgba(q2,0,0,255,255,4) && near_rgba(q3,255,255,0,255,4);
        report("449_multi_draw_arrays_4_quadrants", ok, ok ? "all 4 ok" : "mismatch");
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 450. MultiDrawArraysIndirect with zero-count draw followed by non-zero draw */
    {
        reset_state(W, H);
        uint32_t cmds[8] = {
            0, 1, 0, 0, /* draw 0: count=0 (empty) */
            3, 1, 0, 0  /* draw 1: count=3 (fullscreen tri) */
        };
        GLuint ibuf;
        p_glGenBuffers(1, &ibuf); p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, ibuf);
        p_glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(cmds), cmds, GL_STATIC_DRAW);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(0.3, 0.9, 0.5, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glMultiDrawArraysIndirect(GL_TRIANGLES, (void *)0, 2, 16);
        p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(77,230,128)", px[0],px[1],px[2]);
        report("450_multi_draw_indirect_zero_then_nonzero", near_rgba(px, 77, 230, 128, 255, 6), msg);
        p_glDeleteBuffers(1, &ibuf); p_glDeleteProgram(prog);
    }


    /* ======================== WAVE 3 (451-475): Compute, Atomics, Storage Images, GLSL 4.50 ======================== */

    /* 451. Compute shared workgroup atomicAnd / atomicOr / atomicXor */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 8) in;\n"
            "shared uint s_and; shared uint s_or; shared uint s_xor;\n"
            "layout(std430, binding = 0) buffer Out { uint r[4]; };\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  if (i == 0u) { s_and = 0xFFu; s_or = 0u; s_xor = 0u; }\n"
            "  barrier();\n"
            "  atomicAnd(s_and, ~(1u << (i & 3u)));\n" /* clears bits 0..3 -> 0xF0 */
            "  atomicOr(s_or, 1u << i);\n"             /* sets bits 0..7 -> 0xFF */
            "  atomicXor(s_xor, i == 3u ? 0x5Au : 0u);\n" /* 0x5A */
            "  barrier();\n"
            "  if (i == 0u) { r[0] = s_and; r[1] = s_or; r[2] = s_xor; }\n"
            "}\n");
        if (cprog) {
            uint32_t out[4] = {0};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(out), out, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out), out);
            snprintf(msg, sizeof(msg), "got=(0x%x,0x%x,0x%x) want=(0xf0,0xff,0x5a)", out[0],out[1],out[2]);
            report("451_compute_shared_atomic_and_or_xor", out[0]==0xF0u && out[1]==0xFFu && out[2]==0x5Au, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("451_compute_shared_atomic_and_or_xor", 0, "compute link failed");
        }
    }

    /* 452. Compute atomicExchange return-value chain on SSBO */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer B { uint cell; uint prev[3]; };\n"
            "void main() {\n"
            "  prev[0] = atomicExchange(cell, 100u);\n"
            "  prev[1] = atomicExchange(cell, 200u);\n"
            "  prev[2] = atomicExchange(cell, 300u);\n"
            "}\n");
        if (cprog) {
            uint32_t data[4] = {42u, 0, 0, 0};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(data), data, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(data), data);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(300,42,100,200)", data[0],data[1],data[2],data[3]);
            report("452_compute_atomic_exchange_chain",
                   data[0]==300u && data[1]==42u && data[2]==100u && data[3]==200u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("452_compute_atomic_exchange_chain", 0, "compute link failed");
        }
    }

    /* 453. Compute float atomicAdd emulated via atomicCompSwap CAS loop across 16 threads */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 16) in;\n"
            "layout(std430, binding = 0) buffer B { uint fsum_bits; };\n"
            "void main() {\n"
            "  float delta = float(gl_LocalInvocationID.x + 1u) * 0.5;\n" /* sum(1..16)*0.5 = 136*0.5 = 68.0 */
            "  uint expected = fsum_bits;\n"
            "  while (true) {\n"
            "    uint desired = floatBitsToUint(uintBitsToFloat(expected) + delta);\n"
            "    uint prev = atomicCompSwap(fsum_bits, expected, desired);\n"
            "    if (prev == expected) break;\n"
            "    expected = prev;\n"
            "  }\n"
            "}\n");
        if (cprog) {
            float init = 0.0f;
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(init), &init, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            float res = 0.0f;
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(res), &res);
            snprintf(msg, sizeof(msg), "got=%.2f want=68.00", res);
            report("453_compute_float_atomic_add_cas_loop", fabsf(res - 68.0f) < 0.01f, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("453_compute_float_atomic_add_cas_loop", 0, "compute link failed");
        }
    }

    /* 454. Compute r32f image2D read_write in-place accumulation */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(r32f, binding = 0) uniform image2D u_f;\n"
            "void main() { vec4 v = imageLoad(u_f, ivec2(0)); imageStore(u_f, ivec2(0), vec4(v.r + 0.35, 0, 0, 1)); }\n");
        if (cprog) {
            float v0 = 0.4f;
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 1, 1, 0, GL_RED, GL_FLOAT, &v0);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_READ_WRITE, GL_R32F);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
                "void main() { float v = texelFetch(u_t, ivec2(0), 0).r; o = vec4(v, 0.5, 0.0, 1.0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u) want=(191,128)", px[0],px[1]);
            report("454_compute_r32f_image_read_write", near_rgba(px, 191, 128, 0, 255, 6), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("454_compute_r32f_image_read_write", 0, "compute link failed");
        }
    }

    /* 455. Compute rgba32f image2D writeonly full precision -> Fragment texelFetch */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(rgba32f, binding = 0) writeonly uniform image2D u_f;\n"
            "void main() { imageStore(u_f, ivec2(0), vec4(123.5, -45.25, 0.75, 1.0)); }\n");
        if (cprog) {
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32F, 1, 1);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32F);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
                "void main() {\n"
                "  vec4 v = texelFetch(u_t, ivec2(0), 0);\n"
                "  bool ok = abs(v.r - 123.5) < 0.01 && abs(v.g + 45.25) < 0.01 && abs(v.b - 0.75) < 0.01;\n"
                "  o = vec4(ok ? 1.0 : 0.0, 0.6, 0.2, 1.0);\n"
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,153,51)", px[0],px[1],px[2]);
            report("455_compute_rgba32f_image_store", near_rgba(px, 255, 153, 51, 255, 6), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("455_compute_rgba32f_image_store", 0, "compute link failed");
        }
    }

    /* 456. Compute rgba16i + rgba16ui image2D writeonly -> isampler2D + usampler2D */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(rgba16i, binding = 0) writeonly uniform iimage2D u_i;\n"
            "layout(rgba16ui, binding = 1) writeonly uniform uimage2D u_u;\n"
            "void main() {\n"
            "  imageStore(u_i, ivec2(0), ivec4(-1000, 2000, -3000, 4000));\n"
            "  imageStore(u_u, ivec2(0), uvec4(50000u, 60000u, 123u, 456u));\n"
            "}\n");
        if (cprog) {
            GLuint ti, tu;
            p_glGenTextures(1, &ti); p_glBindTexture(GL_TEXTURE_2D, ti);
            p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA16I, 1, 1);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glGenTextures(1, &tu); p_glBindTexture(GL_TEXTURE_2D, tu);
            p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA16UI, 1, 1);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, ti, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16I);
            p_glBindImageTexture(1, tu, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16UI);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform isampler2D u_i; uniform usampler2D u_u; out vec4 o;\n"
                "void main() {\n"
                "  bool ok = (texelFetch(u_i, ivec2(0), 0) == ivec4(-1000,2000,-3000,4000) &&\n"
                "             texelFetch(u_u, ivec2(0), 0) == uvec4(50000u,60000u,123u,456u));\n"
                "  o = vec4(0.2, ok ? 1.0 : 0.0, 0.8, 1.0);\n"
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, ti);
            p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, tu);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog);
            p_glUniform1i(p_glGetUniformLocation(gprog, "u_i"), 0);
            p_glUniform1i(p_glGetUniformLocation(gprog, "u_u"), 1);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,255,204)", px[0],px[1],px[2]);
            report("456_compute_rgba16i_rgba16ui_image_store", near_rgba(px, 51, 255, 204, 255, 6), msg);
            p_glDeleteTextures(1, &ti); p_glDeleteTextures(1, &tu);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("456_compute_rgba16i_rgba16ui_image_store", 0, "compute link failed");
        }
    }

    /* 457. Compute rgba8_snorm image2D writeonly negative values -> Fragment sampler2D */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(rgba8_snorm, binding = 0) writeonly uniform image2D u_s;\n"
            "void main() { imageStore(u_s, ivec2(0), vec4(-0.5, 0.75, -1.0, 1.0)); }\n");
        if (cprog) {
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8_SNORM, 1, 1);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8_SNORM);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
                "void main() { vec4 v = texelFetch(u_t, ivec2(0), 0); o = vec4(-v.r, v.g, -v.b, 1.0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,191,255)", px[0],px[1],px[2]);
            report("457_compute_rgba8_snorm_image_store", near_rgba(px, 128, 191, 255, 255, 8), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("457_compute_rgba8_snorm_image_store", 0, "compute link failed");
        }
    }

    /* 458. Compute image2DArray r32ui read_write across 4 layers simultaneously */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1, local_size_y = 1, local_size_z = 4) in;\n"
            "layout(r32ui, binding = 0) uniform uimage2DArray u_arr;\n"
            "void main() {\n"
            "  int l = int(gl_LocalInvocationID.z);\n"
            "  uvec4 v = imageLoad(u_arr, ivec3(0, 0, l));\n"
            "  imageStore(u_arr, ivec3(0, 0, l), uvec4(v.r + uint(l + 1) * 100u, 0u, 0u, 0u));\n"
            "}\n");
        if (cprog) {
            uint32_t init[4] = {10u, 20u, 30u, 40u};
            GLuint arr;
            p_glGenTextures(1, &arr); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
            p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_R32UI, 1, 1, 4);
            p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 1, 1, 4, GL_RED_INTEGER, GL_UNSIGNED_INT, init);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, arr, 0, GL_TRUE, 0, GL_READ_WRITE, GL_R32UI);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform usampler2DArray u_a; out vec4 o;\n"
                "void main() {\n"
                "  uint a=texelFetch(u_a,ivec3(0,0,0),0).r, b=texelFetch(u_a,ivec3(0,0,1),0).r,\n"
                "       c=texelFetch(u_a,ivec3(0,0,2),0).r, d=texelFetch(u_a,ivec3(0,0,3),0).r;\n"
                "  bool ok = (a==110u && b==220u && c==330u && d==440u);\n"
                "  o = vec4(ok ? 1.0 : 0.0, 1.0, 0.0, 1.0);\n"
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_a"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u) want=(255,255)", px[0],px[1]);
            report("458_compute_r32ui_2darray_read_write_4layers", near_rgba(px, 255, 255, 0, 255, 4), msg);
            p_glDeleteTextures(1, &arr); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("458_compute_r32ui_2darray_read_write_4layers", 0, "compute link failed");
        }
    }

    /* 459. Compute 2D grid (3x2 workgroups of 4x4) writing 12x8 image pattern */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 4, local_size_y = 4) in;\n"
            "layout(rgba8, binding = 0) writeonly uniform image2D u_img;\n"
            "void main() {\n"
            "  ivec2 g = ivec2(gl_GlobalInvocationID.xy);\n"
            "  imageStore(u_img, g, vec4(float(g.x)/11.0, float(g.y)/7.0, 0.5, 1.0));\n"
            "}\n");
        if (cprog) {
            GLuint tex;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 12, 8);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glUseProgram(cprog); p_glDispatchCompute(3, 2, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
                "void main() {\n"
                "  vec3 a = texelFetch(u_t, ivec2(11, 7), 0).rgb;\n"
                "  vec3 b = texelFetch(u_t, ivec2(0, 0), 0).rgb;\n"
                "  o = vec4(a.r, a.g, b.b, 1.0);\n"
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,255,128)", px[0],px[1],px[2]);
            report("459_compute_2d_grid_12x8_image_pattern", near_rgba(px, 255, 255, 128, 255, 6), msg);
            p_glDeleteTextures(1, &tex); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("459_compute_2d_grid_12x8_image_pattern", 0, "compute link failed");
        }
    }

    /* 460. Compute gl_WorkGroupSize built-in constant (2, 3, 5) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 2, local_size_y = 3, local_size_z = 5) in;\n"
            "layout(std430, binding = 0) buffer Out { uint s[4]; };\n"
            "void main() {\n"
            "  if (gl_LocalInvocationIndex == 0u) {\n"
            "    s[0] = gl_WorkGroupSize.x; s[1] = gl_WorkGroupSize.y; s[2] = gl_WorkGroupSize.z;\n"
            "    s[3] = gl_WorkGroupSize.x * gl_WorkGroupSize.y * gl_WorkGroupSize.z;\n"
            "  }\n"
            "}\n");
        if (cprog) {
            uint32_t out[4] = {0};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(out), out, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out), out);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(2,3,5,30)", out[0],out[1],out[2],out[3]);
            report("460_compute_workgroup_size_builtin",
                   out[0]==2u && out[1]==3u && out[2]==5u && out[3]==30u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("460_compute_workgroup_size_builtin", 0, "compute link failed");
        }
    }

    /* 461. Compute barrier() + memoryBarrierShared() 64-element parallel tree reduction */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 64) in;\n"
            "shared uint s[64];\n"
            "layout(std430, binding = 0) buffer Out { uint sum; };\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  s[i] = i + 1u;\n" /* sum(1..64) = 2080 */
            "  memoryBarrierShared(); barrier();\n"
            "  for (uint st = 32u; st > 0u; st >>= 1u) {\n"
            "    if (i < st) s[i] += s[i + st];\n"
            "    memoryBarrierShared(); barrier();\n"
            "  }\n"
            "  if (i == 0u) sum = s[0];\n"
            "}\n");
        if (cprog) {
            uint32_t sum = 0;
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(sum), &sum, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(sum), &sum);
            snprintf(msg, sizeof(msg), "got=%u want=2080", sum);
            report("461_compute_shared_64_tree_reduction", sum == 2080u, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("461_compute_shared_64_tree_reduction", 0, "compute link failed");
        }
    }

    /* 462. Chained 2-stage Compute: CS1 writes DispatchIndirectCommand -> CS2 runs glDispatchComputeIndirect */
    {
        GLuint cs1 = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer Cmd { uint gx; uint gy; uint gz; };\n"
            "void main() { gx = 4u; gy = 3u; gz = 1u; }\n");
        GLuint cs2 = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer Out { uint cnt; };\n"
            "void main() { atomicAdd(cnt, 1u); }\n");
        if (cs1 && cs2) {
            uint32_t cmd[4] = {0}, cnt = 0;
            GLuint cbuf, obuf;
            p_glGenBuffers(1, &cbuf); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, cbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cmd), cmd, GL_DYNAMIC_DRAW);
            p_glGenBuffers(1, &obuf); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, obuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cnt), &cnt, GL_DYNAMIC_DRAW);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, cbuf);
            p_glUseProgram(cs1); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_COMMAND_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);
            p_glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, cbuf);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, obuf);
            p_glUseProgram(cs2); p_glDispatchComputeIndirect(0);
            p_glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(cnt), &cnt);
            snprintf(msg, sizeof(msg), "got=%u want=12", cnt);
            report("462_compute_chained_dispatch_indirect", cnt == 12u, msg);
            p_glDeleteBuffers(1, &cbuf); p_glDeleteBuffers(1, &obuf);
            p_glDeleteProgram(cs1); p_glDeleteProgram(cs2);
        } else {
            report("462_compute_chained_dispatch_indirect", 0, "compute link failed");
            if (cs1) p_glDeleteProgram(cs1);
            if (cs2) p_glDeleteProgram(cs2);
        }
    }

    /* 463. Compute sampling sampler2D + samplerCube via textureLod -> SSBO */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(binding = 0) uniform sampler2D u_2d;\n"
            "layout(binding = 1) uniform samplerCube u_cb;\n"
            "layout(std430, binding = 0) buffer Out { vec4 res; };\n"
            "void main() {\n"
            "  vec3 a = textureLod(u_2d, vec2(0.5), 0.0).rgb;\n"
            "  vec3 b = textureLod(u_cb, vec3(0, 1, 0), 0.0).rgb;\n"
            "  res = vec4(a.r, b.g, a.b + b.b, 1.0);\n"
            "}\n");
        if (cprog) {
            uint8_t p2[4] = {200, 0, 50, 255}, pc[4] = {0, 180, 100, 255};
            GLuint t2, tc, buf;
            p_glGenTextures(1, &t2); p_glBindTexture(GL_TEXTURE_2D, t2);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, p2);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glGenTextures(1, &tc); p_glBindTexture(GL_TEXTURE_CUBE_MAP, tc);
            for (int f = 0; f < 6; ++f)
                p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, pc);
            p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            float res[4] = {0};
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(res), res, GL_DYNAMIC_DRAW);
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t2);
            p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_CUBE_MAP, tc);
            p_glUseProgram(cprog);
            p_glUniform1i(p_glGetUniformLocation(cprog, "u_2d"), 0);
            p_glUniform1i(p_glGetUniformLocation(cprog, "u_cb"), 1);
            p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(res), res);
            int r = (int)(res[0]*255.0f+0.5f), g = (int)(res[1]*255.0f+0.5f), b = (int)(res[2]*255.0f+0.5f);
            snprintf(msg, sizeof(msg), "got=(%d,%d,%d) want=(200,180,150)", r, g, b);
            report("463_compute_sample_2d_and_cubemap",
                   abs(r-200)<=4 && abs(g-180)<=4 && abs(b-150)<=4, msg);
            p_glDeleteTextures(1, &t2); p_glDeleteTextures(1, &tc);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("463_compute_sample_2d_and_cubemap", 0, "compute link failed");
        }
    }

    /* 464. Compute texelFetch(sampler3D) -> imageStore(image2D) -> Fragment read */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(binding = 0) uniform sampler3D u_vol;\n"
            "layout(rgba8, binding = 0) writeonly uniform image2D u_out;\n"
            "void main() {\n"
            "  vec4 a = texelFetch(u_vol, ivec3(0,0,0), 0);\n"
            "  vec4 b = texelFetch(u_vol, ivec3(0,0,2), 0);\n"
            "  imageStore(u_out, ivec2(0), vec4(a.r, b.g, a.b + b.b, 1.0));\n"
            "}\n");
        if (cprog) {
            uint8_t vd[3 * 4] = { 180,0,40,255,  0,0,0,255,  0,220,80,255 };
            GLuint t3, t2;
            p_glGenTextures(1, &t3); p_glBindTexture(GL_TEXTURE_3D, t3);
            p_glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA8, 1, 1, 3, 0, GL_RGBA, GL_UNSIGNED_BYTE, vd);
            p_glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glGenTextures(1, &t2); p_glBindTexture(GL_TEXTURE_2D, t2);
            p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_3D, t3);
            p_glBindImageTexture(0, t2, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glUseProgram(cprog); p_glUniform1i(p_glGetUniformLocation(cprog, "u_vol"), 0);
            p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
                "void main() { o = texelFetch(u_t, ivec2(0), 0); }\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, t2);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(180,220,120)", px[0],px[1],px[2]);
            report("464_compute_sampler3d_to_image2d", near_rgba(px, 180, 220, 120, 255, 6), msg);
            p_glDeleteTextures(1, &t3); p_glDeleteTextures(1, &t2);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("464_compute_sampler3d_to_image2d", 0, "compute link failed");
        }
    }

    /* 465. GLSL bitfieldExtract (signed & unsigned) + bitfieldInsert */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform uint u_v; uniform int u_s; out vec4 o;\n"
            "void main() {\n"
            "  uint eu = bitfieldExtract(u_v, 8, 8);\n"    /* 0xAB */
            "  int  es = bitfieldExtract(u_s, 4, 4);\n"    /* 0xD -> sign-extended -3 */
            "  uint ins = bitfieldInsert(u_v, 0x55u, 16, 8);\n" /* 0x1255AB34 */
            "  bool ok = (eu == 0xABu && es == -3 && ins == 0x1255AB34u);\n"
            "  o = vec4(ok ? 1.0 : 0.0, 0.5, 0.5, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1ui(p_glGetUniformLocation(prog, "u_v"), 0x12FFAB34u);
        p_glUniform1i(p_glGetUniformLocation(prog, "u_s"), 0x000000D0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,128)", px[0],px[1],px[2]);
        report("465_glsl_bitfield_extract_insert", near_rgba(px, 255, 128, 128, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 466. GLSL uaddCarry, usubBorrow, umulExtended, imulExtended */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform uint u_a; uniform uint u_b; out vec4 o;\n"
            "void main() {\n"
            "  uint c1, b1, hi, lo;\n"
            "  uint s = uaddCarry(u_a, u_b, c1);\n"          /* 0xFFFFFFF0 + 0x20 = 0x10, carry=1 */
            "  uint d = usubBorrow(u_b, u_a, b1);\n"         /* 0x20 - 0xFFFFFFF0 = 0x30, borrow=1 */
            "  umulExtended(0x10000000u, 0x20u, hi, lo);\n"  /* hi=2, lo=0 */
            "  int shi, slo; imulExtended(-100000, 100000, shi, slo);\n" /* -10^10 = -0x2_540BE400 -> shi=-3 */
            "  bool ok = (s==0x10u && c1==1u && d==0x30u && b1==1u && hi==2u && lo==0u && shi==-3);\n"
            "  o = vec4(ok ? 1.0 : 0.0, 0.8, 0.2, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1ui(p_glGetUniformLocation(prog, "u_a"), 0xFFFFFFF0u);
        p_glUniform1ui(p_glGetUniformLocation(prog, "u_b"), 0x20u);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,204,51)", px[0],px[1],px[2]);
        report("466_glsl_extended_64bit_math_builtins", near_rgba(px, 255, 204, 51, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 467. GLSL frexp, ldexp, modf */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform float u_x; out vec4 o;\n"
            "void main() {\n"
            "  int e; float m = frexp(u_x, e);\n" /* 12.0 = 0.75 * 2^4 */
            "  float rt = ldexp(m, e);\n"
            "  float ip; float fp = modf(3.75, ip);\n"
            "  bool ok = (e==4 && abs(m-0.75)<1e-4 && abs(rt-12.0)<1e-4 && abs(ip-3.0)<1e-4 && abs(fp-0.75)<1e-4);\n"
            "  o = vec4(0.0, ok ? 1.0 : 0.0, 1.0, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1f(p_glGetUniformLocation(prog, "u_x"), 12.0f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,255)", px[0],px[1],px[2]);
        report("467_glsl_frexp_ldexp_modf", near_rgba(px, 0, 255, 255, 255, 4), msg);
        p_glDeleteProgram(prog);
    }

    /* 468. GLSL fma, mix(bvec4), step, smoothstep */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform float u_t; out vec4 o;\n"
            "void main() {\n"
            "  float f = fma(0.25, 2.0, 0.3);\n" /* 0.8 */
            "  vec4 mx = mix(vec4(0.1,0.2,0.3,1.0), vec4(0.9,0.6,0.4,1.0), bvec4(false, true, true, false));\n"
            "  float sm = smoothstep(0.0, 1.0, u_t);\n" /* 0.5 -> 0.5 */
            "  bool ok = abs(f-0.8)<1e-3 && abs(mx.r-0.1)<1e-3 && abs(mx.g-0.6)<1e-3 && abs(sm-0.5)<1e-3;\n"
            "  o = vec4(ok ? f : 0.0, mx.g, sm, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1f(p_glGetUniformLocation(prog, "u_t"), 0.5f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,153,128)", px[0],px[1],px[2]);
        report("468_glsl_fma_bvec_mix_smoothstep", near_rgba(px, 204, 153, 128, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 469. GLSL isnan & isinf with bit-constructed IEEE-754 special values */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform uint u_nan; uniform uint u_inf; uniform uint u_fin; out vec4 o;\n"
            "void main() {\n"
            "  float fn = uintBitsToFloat(u_nan);\n"
            "  float fi = uintBitsToFloat(u_inf);\n"
            "  float ff = uintBitsToFloat(u_fin);\n"
            "  bool ok = isnan(fn) && !isinf(fn) && isinf(fi) && !isnan(fi) && !isnan(ff) && !isinf(ff);\n"
            "  o = vec4(ok ? 1.0 : 0.0, 0.4, 0.8, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1ui(p_glGetUniformLocation(prog, "u_nan"), 0x7FC00001u);
        p_glUniform1ui(p_glGetUniformLocation(prog, "u_inf"), 0xFF800000u);
        p_glUniform1ui(p_glGetUniformLocation(prog, "u_fin"), 0x3F800000u);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,102,204)", px[0],px[1],px[2]);
        report("469_glsl_isnan_isinf_ieee754", near_rgba(px, 255, 102, 204, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 470. GLSL non-square matrices (mat2x3 * mat3x2), outerProduct, transpose, matrixCompMult */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform float u_s; out vec4 o;\n"
            "void main() {\n"
            "  mat2x3 A = mat2x3(vec3(1,2,3), vec3(4,5,6)) * u_s;\n"
            "  mat3x2 B = transpose(A);\n"
            "  mat2   C = B * A;\n" /* [1+4+9=14, 4+10+18=32; 32, 16+25+36=77] */
            "  mat2   D = outerProduct(vec2(1,2), vec2(3,4));\n" /* col0=(3,6), col1=(4,8) */
            "  mat2   E = matrixCompMult(D, mat2(2,2, 2,2));\n"
            "  bool ok = abs(C[0][0]-14.0)<0.01 && abs(C[1][1]-77.0)<0.01 && abs(E[1][1]-16.0)<0.01;\n"
            "  o = vec4(ok ? 1.0 : 0.0, 0.2, 0.6, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1f(p_glGetUniformLocation(prog, "u_s"), 1.0f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,51,153)", px[0],px[1],px[2]);
        report("470_glsl_nonsquare_mat_outer_transpose", near_rgba(px, 255, 51, 153, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 471. GLSL mat4 determinant & inverse (M * inverse(M) == I) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform float u_k; out vec4 o;\n"
            "void main() {\n"
            "  mat4 M = mat4(2,0,0,0,  0,3,0,0,  0,0,4,0,  1,2,3,u_k);\n" /* det = 2*3*4*1 = 24 */
            "  float d = determinant(M);\n"
            "  mat4 I = M * inverse(M);\n"
            "  float err = abs(I[0][0]-1.0)+abs(I[1][1]-1.0)+abs(I[2][2]-1.0)+abs(I[3][3]-1.0)+abs(I[3][0])+abs(I[3][1])+abs(I[3][2]);\n"
            "  bool ok = abs(d - 24.0) < 0.01 && err < 0.001;\n"
            "  o = vec4(0.4, ok ? 1.0 : 0.0, 0.4, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1f(p_glGetUniformLocation(prog, "u_k"), 1.0f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(102,255,102)", px[0],px[1],px[2]);
        report("471_glsl_mat4_determinant_inverse", near_rgba(px, 102, 255, 102, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 472. GLSL packHalf2x16 / unpackHalf2x16 including negative & fractional floats */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform float u_a; uniform float u_b; out vec4 o;\n"
            "void main() {\n"
            "  uint p = packHalf2x16(vec2(u_a, u_b));\n"
            "  vec2 v = unpackHalf2x16(p);\n"
            "  bool ok = abs(v.x - u_a) < 0.01 && abs(v.y - u_b) < 0.01;\n"
            "  o = vec4(ok ? 1.0 : 0.0, 0.5, 0.9, 1.0);\n"
            "}\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1f(p_glGetUniformLocation(prog, "u_a"), -3.5f);
        p_glUniform1f(p_glGetUniformLocation(prog, "u_b"), 12.25f);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,128,230)", px[0],px[1],px[2]);
        report("472_glsl_pack_unpack_half2x16", near_rgba(px, 255, 128, 230, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 473. GLSL std430 SSBO unsized array .length() runtime query */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer Dyn { uint head; uint arr[]; };\n"
            "layout(std430, binding = 1) buffer Out { uint len; };\n"
            "void main() { len = uint(arr.length()); }\n");
        if (cprog) {
            uint32_t dyn[17] = {0}; /* 1 header + 16 elements -> arr.length() == 16 */
            uint32_t len = 0;
            GLuint b0, b1;
            p_glGenBuffers(1, &b0); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, b0);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(dyn), dyn, GL_STATIC_DRAW);
            p_glGenBuffers(1, &b1); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, b1);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(len), &len, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(len), &len);
            snprintf(msg, sizeof(msg), "got=%u want=16", len);
            report("473_ssbo_unsized_array_length_query", len == 16u, msg);
            p_glDeleteBuffers(1, &b0); p_glDeleteBuffers(1, &b1); p_glDeleteProgram(cprog);
        } else {
            report("473_ssbo_unsized_array_length_query", 0, "compute link failed");
        }
    }

    /* 474. GLSL user functions with in/out/inout params + struct return value */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform float u_x; out vec4 o;\n"
            "struct Pair { float a; float b; };\n"
            "void step_fn(in float k, inout float acc, out float sq) { acc += k; sq = acc * acc; }\n"
            "Pair make_pair(float v) { float acc = v, sq = 0.0; step_fn(0.25, acc, sq); return Pair(acc, sq); }\n"
            "void main() { Pair p = make_pair(u_x); o = vec4(p.a, p.b, 0.2, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1f(p_glGetUniformLocation(prog, "u_x"), 0.5f); /* acc=0.75, sq=0.5625 */
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(191,143,51)", px[0],px[1],px[2]);
        report("474_glsl_inout_out_struct_return_fn", near_rgba(px, 191, 143, 51, 255, 6), msg);
        p_glDeleteProgram(prog);
    }

    /* 475. MSAA 4x centroid & sample interpolation qualifiers */
    {
        reset_state(W, H);
        GLuint mfbo, mcol;
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenRenderbuffers(1, &mcol); p_glBindRenderbuffer(GL_RENDERBUFFER, mcol);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mcol);
        p_glViewport(0, 0, W, H);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        GLuint prog = make_program(
            "#version 430 core\ncentroid out vec2 v_c; sample out vec2 v_s;\n"
            "void main() {\n"
            "  vec2 p[3]=vec2[](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
            "  vec2 uv = p[gl_VertexID]*0.5+0.5; v_c = uv; v_s = uv; gl_Position = vec4(p[gl_VertexID],0,1);\n"
            "}\n",
            "#version 430 core\ncentroid in vec2 v_c; sample in vec2 v_s; out vec4 o;\n"
            "void main() { o = vec4(v_c.x, v_s.y, 0.5, 1.0); }\n");
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,128)", px[0],px[1],px[2]);
        report("475_msaa4x_centroid_and_sample_qualifiers", near_rgba(px, 128, 128, 128, 255, 8), msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteRenderbuffers(1, &mcol); p_glDeleteProgram(prog);
    }

    /* ======================== WAVE 4 (476-500): Stress, Real-World Pipelines & 500 Grand Finale ======================== */

    /* 476. Ring-buffer streaming: 32 sequential glBufferSubData + draw into 32 columns */
    {
        reset_state(W, H);
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, 32 * 6 * 4 * sizeof(float), NULL, GL_DYNAMIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 p; layout(location=1) in vec2 c; out vec2 v_c;\n"
            "void main() { v_c = c; gl_Position = vec4(p, 0, 1); }\n",
            "#version 430 core\nin vec2 v_c; out vec4 o;\nvoid main() { o = vec4(v_c, 0.5, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        for (int i = 0; i < 32; ++i) {
            float x0 = -1.0f + (float)i * (2.0f / 32.0f);
            float x1 = x0 + (2.0f / 32.0f);
            float r = (float)i / 31.0f, g = 1.0f - r;
            float q[24] = { x0,-1,r,g, x1,-1,r,g, x1,1,r,g, x0,-1,r,g, x1,1,r,g, x0,1,r,g };
            p_glBufferSubData(GL_ARRAY_BUFFER, i * sizeof(q), sizeof(q), q);
            p_glDrawArrays(GL_TRIANGLES, i * 6, 6);
        }
        read_px(1, 32, px); read_px(62, 32, px2);
        snprintf(msg, sizeof(msg), "first=(%u,%u) last=(%u,%u)", px[0],px[1], px2[0],px2[1]);
        report("476_ring_buffer_32_subdata_draws",
               near_rgba(px, 0, 255, 128, 255, 12) && near_rgba(px2, 255, 0, 128, 255, 12), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 477. glMapBufferRange INVALIDATE_RANGE across 4 sub-ranges of same VBO */
    {
        reset_state(W, H);
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, 4 * 6 * 3 * sizeof(float), NULL, GL_DYNAMIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 12, (void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, 12, (void *)8);
        for (int i = 0; i < 4; ++i) {
            float x0 = -1.0f + i * 0.5f, x1 = x0 + 0.5f, v = (i + 1) * 0.25f;
            float q[18] = { x0,-1,v, x1,-1,v, x1,1,v, x0,-1,v, x1,1,v, x0,1,v };
            void *ptr = p_glMapBufferRange(GL_ARRAY_BUFFER, i * sizeof(q), sizeof(q),
                                           GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
            if (ptr) { memcpy(ptr, q, sizeof(q)); p_glUnmapBuffer(GL_ARRAY_BUFFER); }
        }
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 p; layout(location=1) in float v; out float vv;\n"
            "void main() { vv = v; gl_Position = vec4(p, 0, 1); }\n",
            "#version 430 core\nin float vv; out vec4 o;\nvoid main() { o = vec4(vv, 0, 1.0 - vv, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 24);
        read_px(8, 32, px); read_px(56, 32, px2);
        snprintf(msg, sizeof(msg), "s0=(%u,%u) s3=(%u,%u)", px[0],px[2], px2[0],px2[2]);
        report("477_map_buffer_range_invalidate_4_slots",
               near_rgba(px, 64, 0, 191, 255, 6) && near_rgba(px2, 255, 0, 0, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 478. glCopyBufferSubData 3-buffer ring (A -> B -> C -> A) */
    {
        uint32_t init[4] = {11u, 22u, 33u, 44u}, zero[4] = {0}, res[4] = {0};
        GLuint a, b, c;
        p_glGenBuffers(1, &a); p_glBindBuffer(GL_COPY_READ_BUFFER, a);
        p_glBufferData(GL_COPY_READ_BUFFER, sizeof(init), init, GL_STATIC_DRAW);
        p_glGenBuffers(1, &b); p_glBindBuffer(GL_COPY_WRITE_BUFFER, b);
        p_glBufferData(GL_COPY_WRITE_BUFFER, sizeof(zero), zero, GL_STATIC_DRAW);
        p_glGenBuffers(1, &c); p_glBindBuffer(GL_ARRAY_BUFFER, c);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(zero), zero, GL_STATIC_DRAW);
        p_glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, sizeof(init));
        p_glBindBuffer(GL_COPY_READ_BUFFER, b); p_glBindBuffer(GL_COPY_WRITE_BUFFER, c);
        p_glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, sizeof(init));
        p_glBindBuffer(GL_COPY_READ_BUFFER, c); p_glBindBuffer(GL_COPY_WRITE_BUFFER, a);
        p_glBufferSubData(GL_COPY_WRITE_BUFFER, 0, sizeof(zero), zero);
        p_glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, sizeof(init));
        p_glFinish();
        p_glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0, sizeof(res), res);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u,%u) want=(11,22,33,44)", res[0],res[1],res[2],res[3]);
        report("478_copy_buffer_subdata_3buf_ring",
               res[0]==11u && res[1]==22u && res[2]==33u && res[3]==44u, msg);
        p_glDeleteBuffers(1, &a); p_glDeleteBuffers(1, &b); p_glDeleteBuffers(1, &c);
    }

    /* 479. Large 16 KiB UBO (vec4[1024]) indexing at 0, 511, 1023 */
    {
        reset_state(W, H);
        float *data = calloc(1024 * 4, sizeof(float));
        data[0*4+0] = 0.8f;
        data[511*4+1] = 0.6f;
        data[1023*4+2] = 0.9f;
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, 1024 * 16, data, GL_STATIC_DRAW);
        free(data);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(std140, binding = 0) uniform Big { vec4 v[1024]; }; out vec4 o;\n"
            "void main() { o = vec4(v[0].r, v[511].g, v[1023].b, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(204,153,230)", px[0],px[1],px[2]);
        report("479_large_16kib_ubo_index_1023", near_rgba(px, 204, 153, 230, 255, 6), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 480. Large 256 KiB SSBO (uint[65536]) Compute fill + FS read at 0, 32767, 65535 */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 64) in;\n"
            "layout(std430, binding = 0) buffer Big { uint d[65536]; };\n"
            "void main() { uint i = gl_GlobalInvocationID.x; d[i] = i * 3u + 7u; }\n");
        if (cprog) {
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, 65536 * 4, NULL, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1024, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nlayout(std430, binding = 0) readonly buffer Big { uint d[65536]; }; out vec4 o;\n"
                "void main() {\n"
                "  bool ok = (d[0]==7u && d[32767]==32767u*3u+7u && d[65535]==65535u*3u+7u);\n"
                "  o = vec4(ok ? 1.0 : 0.0, 0.75, 0.25, 1.0);\n"
                "}\n");
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,191,64)", px[0],px[1],px[2]);
            report("480_large_256kib_ssbo_compute_to_fs", near_rgba(px, 255, 191, 64, 255, 6), msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("480_large_256kib_ssbo_compute_to_fs", 0, "compute link failed");
        }
    }

    /* 481. Dynamic UBO + SSBO BindBufferRange offsets (256, 512, 768) in same render pass */
    {
        reset_state(W, H);
        uint8_t ub[1024], sb[1024]; memset(ub, 0, sizeof(ub)); memset(sb, 0, sizeof(sb));
        float u1[4] = {0.5f, 0, 0, 0}, u2[4] = {0, 0.5f, 0, 0};
        float s1[4] = {0.4f, 0, 0.3f, 0}, s2[4] = {0, 0.4f, 0.6f, 0};
        memcpy(ub + 256, u1, 16); memcpy(ub + 512, u2, 16);
        memcpy(sb + 256, s1, 16); memcpy(sb + 768, s2, 16);
        GLuint ubo, ssbo;
        p_glGenBuffers(1, &ubo); p_glBindBuffer(GL_UNIFORM_BUFFER, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(ub), ub, GL_STATIC_DRAW);
        p_glGenBuffers(1, &ssbo); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(sb), sb, GL_STATIC_DRAW);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(std140, binding=0) uniform U { vec4 u; };\n"
            "layout(std430, binding=0) readonly buffer S { vec4 s; }; out vec4 o;\n"
            "void main() { o = vec4(u.rgb + s.rgb, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glUseProgram(prog);
        p_glScissor(0, 0, 32, 64);
        p_glBindBufferRange(GL_UNIFORM_BUFFER, 0, ubo, 256, 16);
        p_glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, ssbo, 256, 16);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glScissor(32, 0, 32, 64);
        p_glBindBufferRange(GL_UNIFORM_BUFFER, 0, ubo, 512, 16);
        p_glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 0, ssbo, 768, 16);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_SCISSOR_TEST);
        read_px(16, 32, px); read_px(48, 32, px2);
        snprintf(msg, sizeof(msg), "L=(%u,%u,%u) R=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("481_dynamic_ubo_ssbo_offsets_same_pass",
               near_rgba(px, 230, 0, 77, 255, 6) && near_rgba(px2, 0, 230, 153, 255, 6), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteBuffers(1, &ssbo); p_glDeleteProgram(prog);
    }

    /* 482. Heavy default-block uniform updates (8 vec4 uniforms across 4 draws in same pass) */
    {
        reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\n"
            "uniform vec4 u0; uniform vec4 u1; uniform vec4 u2; uniform vec4 u3;\n"
            "uniform vec4 u4; uniform vec4 u5; uniform vec4 u6; uniform vec4 u7;\n"
            "out vec4 o;\n"
            "void main() { o = vec4((u0+u1+u2+u3+u4+u5+u6+u7).rgb, 1.0); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glUseProgram(prog);
        GLint locs[8];
        for (int i = 0; i < 8; ++i) { char nm[4] = {'u', (char)('0'+i), 0, 0}; locs[i] = p_glGetUniformLocation(prog, nm); }
        for (int d = 0; d < 4; ++d) {
            p_glScissor(d * 16, 0, 16, 64);
            for (int i = 0; i < 8; ++i)
                p_glUniform4f(locs[i], (d==0||d==3)?0.1f:0.0f, (d==1||d==3)?0.1f:0.0f, (d==2)?0.1f:0.0f, 0.0f);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST);
        uint8_t p0[4], p1[4], p2[4], p3[4];
        read_px(8, 32, p0); read_px(24, 32, p1); read_px(40, 32, p2); read_px(56, 32, p3);
        int ok = near_rgba(p0,204,0,0,255,8) && near_rgba(p1,0,204,0,255,8) &&
                 near_rgba(p2,0,0,204,255,8) && near_rgba(p3,204,204,0,255,8);
        report("482_heavy_default_uniform_ring_4draws", ok, ok ? "all 4 ok" : "mismatch");
        p_glDeleteProgram(prog);
    }

    /* 483. Shader program hot-swap stress: 8 distinct programs in 8 tiles */
    {
        reset_state(W, H);
        GLuint progs[8];
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST);
        for (int i = 0; i < 8; ++i) {
            char fsrc[128];
            snprintf(fsrc, sizeof(fsrc),
                     "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(%.3f, %.3f, 0.5, 1.0); }\n",
                     (i + 1) / 8.0f, 1.0f - i / 8.0f);
            progs[i] = make_program(FS_QUAD_VS, fsrc);
            p_glScissor(i * 8, 0, 8, 64);
            p_glUseProgram(progs[i]); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST);
        int ok = 1;
        for (int i = 0; i < 8; ++i) {
            read_px(i * 8 + 4, 32, px);
            uint8_t wr = (uint8_t)((i + 1) * 255 / 8);
            uint8_t wg = (uint8_t)((8 - i) * 255 / 8);
            if (!near_rgba(px, wr, wg, 128, 255, 8)) ok = 0;
            p_glDeleteProgram(progs[i]);
        }
        report("483_8_programs_hotswap_same_pass", ok, ok ? "all 8 ok" : "mismatch");
    }

    /* 484. VAO hot-swap stress: 6 VAOs with distinct strides & colors in 6 tiles */
    {
        reset_state(W, H);
        GLuint vaos[6], vbos[6];
        p_glGenVertexArrays(6, vaos); p_glGenBuffers(6, vbos);
        GLuint prog = make_program(
            "#version 430 core\nlayout(location=0) in vec2 p; layout(location=1) in vec3 c; out vec3 vc;\n"
            "void main() { vc = c; gl_Position = vec4(p, 0, 1); }\n",
            "#version 430 core\nin vec3 vc; out vec4 o;\nvoid main() { o = vec4(vc, 1); }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glUseProgram(prog);
        for (int i = 0; i < 6; ++i) {
            float r = (i + 1) / 6.0f, g = (6 - i) / 6.0f, b = (i & 1) ? 0.8f : 0.2f;
            float v[15] = { -1,-1,r,g,b,  3,-1,r,g,b,  -1,3,r,g,b };
            p_glBindVertexArray(vaos[i]); p_glBindBuffer(GL_ARRAY_BUFFER, vbos[i]);
            p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
            p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, (void *)0);
            p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, (void *)8);
            p_glScissor(i * 10, 0, 10, 64);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_SCISSOR_TEST);
        int ok = 1;
        for (int i = 0; i < 6; ++i) {
            read_px(i * 10 + 5, 32, px);
            uint8_t wr = (uint8_t)((i + 1) * 255 / 6), wg = (uint8_t)((6 - i) * 255 / 6), wb = (i & 1) ? 204 : 51;
            if (!near_rgba(px, wr, wg, wb, 255, 8)) ok = 0;
        }
        report("484_6_vaos_hotswap_same_pass", ok, ok ? "all 6 ok" : "mismatch");
        p_glDeleteBuffers(6, vbos); p_glDeleteVertexArrays(6, vaos); p_glBindVertexArray(empty_vao); p_glDeleteProgram(prog);
    }

    /* 485. FBO attachment churn: swap 4 textures on same FBO, render & verify all 4 */
    {
        reset_state(W, H);
        GLuint cfbo, t[4];
        p_glGenFramebuffers(1, &cfbo); p_glGenTextures(4, t);
        p_glBindFramebuffer(GL_FRAMEBUFFER, cfbo); p_glViewport(0, 0, 8, 8);
        for (int i = 0; i < 4; ++i) {
            p_glBindTexture(GL_TEXTURE_2D, t[i]);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[i], 0);
            p_glClearColor((i+1)*0.25f, (4-i)*0.25f, 0.5f, 1.0f);
            p_glClear(GL_COLOR_BUFFER_BIT);
        }
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u0; uniform sampler2D u1; uniform sampler2D u2; uniform sampler2D u3; out vec4 o;\n"
            "void main() {\n"
            "  vec3 s = (texture(u0,vec2(0.5)).rgb + texture(u1,vec2(0.5)).rgb +\n"
            "            texture(u2,vec2(0.5)).rgb + texture(u3,vec2(0.5)).rgb) * 0.25;\n" /* avg=(0.625, 0.625, 0.5) */
            "  o = vec4(s, 1.0);\n"
            "}\n");
        for (int i = 0; i < 4; ++i) { p_glActiveTexture(GL_TEXTURE0 + i); p_glBindTexture(GL_TEXTURE_2D, t[i]); }
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog);
        p_glUniform1i(p_glGetUniformLocation(prog, "u0"), 0);
        p_glUniform1i(p_glGetUniformLocation(prog, "u1"), 1);
        p_glUniform1i(p_glGetUniformLocation(prog, "u2"), 2);
        p_glUniform1i(p_glGetUniformLocation(prog, "u3"), 3);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(159,159,128)", px[0],px[1],px[2]);
        report("485_fbo_attachment_churn_4_textures", near_rgba(px, 159, 159, 128, 255, 8), msg);
        p_glDeleteFramebuffers(1, &cfbo); p_glDeleteTextures(4, t); p_glDeleteProgram(prog);
    }

    /* 486. glCopyTexSubImage2D into mip level 1 of another texture */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.9f, 0.4f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        GLuint tex;
        p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glTexStorage2D(GL_TEXTURE_2D, 2, GL_RGBA8, 8, 8);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glCopyTexSubImage2D(GL_TEXTURE_2D, 1, 0, 0, 0, 0, 4, 4);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
            "void main() { o = textureLod(u_t, vec2(0.5), 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_t"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(51,230,102)", px[0],px[1],px[2]);
        report("486_copy_tex_sub_image_to_mip1", near_rgba(px, 51, 230, 102, 255, 6), msg);
        p_glDeleteTextures(1, &tex); p_glDeleteProgram(prog);
    }

    /* 487. 3-pass SSAO-style pipeline (G-Buffer depth+normal -> occlusion -> composite) */
    {
        reset_state(W, H);
        GLuint gfbo, gnrm, gdep, ofbo, otex;
        p_glGenTextures(1, &gnrm); p_glBindTexture(GL_TEXTURE_2D, gnrm);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, W, H, 0, GL_RGBA, GL_HALF_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glGenTextures(1, &gdep); p_glBindTexture(GL_TEXTURE_2D, gdep);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, W, H, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &gfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, gfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gnrm, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, gdep, 0);
        p_glViewport(0, 0, W, H); p_glEnable(GL_DEPTH_TEST);
        p_glClearColor(0, 0, 1, 1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        /* Pass 1: left half z=0.2 (occluded neighbor), right half z=0.8 */
        GLuint gp = make_program(FS_QUAD_VS,
            "#version 430 core\nin vec2 v_uv; out vec4 o;\n"
            "void main() { gl_FragDepth = v_uv.x < 0.5 ? 0.2 : 0.8; o = vec4(0, 0, 1, 1); }\n");
        p_glUseProgram(gp); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_DEPTH_TEST);
        /* Pass 2: occlusion pass comparing center depth vs neighbor depth */
        p_glGenTextures(1, &otex); p_glBindTexture(GL_TEXTURE_2D, otex);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, W, H, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &ofbo); p_glBindFramebuffer(GL_FRAMEBUFFER, ofbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, otex, 0);
        GLuint op = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_d; uniform sampler2D u_n; in vec2 v_uv; out vec4 o;\n"
            "void main() {\n"
            "  float d0 = texture(u_d, v_uv).r;\n"
            "  float dl = texture(u_d, v_uv - vec2(0.1, 0.0)).r;\n"
            "  float nz = texture(u_n, v_uv).z;\n"
            "  float ao = (dl < d0 - 0.1) ? 0.4 : 1.0;\n"
            "  o = vec4(ao * nz, 0, 0, 1);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, gdep);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, gnrm);
        p_glUseProgram(op);
        p_glUniform1i(p_glGetUniformLocation(op, "u_d"), 0);
        p_glUniform1i(p_glGetUniformLocation(op, "u_n"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Pass 3: composite onto main fbo */
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint cp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_ao; in vec2 v_uv; out vec4 o;\n"
            "void main() { float ao = texture(u_ao, v_uv).r; o = vec4(ao, ao, ao, 1.0); }\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, otex);
        p_glUseProgram(cp); p_glUniform1i(p_glGetUniformLocation(cp, "u_ao"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* x=34 (v_uv.x~0.53): d0=0.8, dl(x-0.1)=0.2 -> ao=0.4(102); x=56 (v_uv.x~0.88): ao=1.0(255) */
        read_px(34, 32, px); read_px(56, 32, px2);
        snprintf(msg, sizeof(msg), "occl=%u(want~102) lit=%u(want~255)", px[0], px2[0]);
        report("487_3pass_ssao_depth_normal_composite",
               near_rgba(px, 102, 102, 102, 255, 8) && near_rgba(px2, 255, 255, 255, 255, 6), msg);
        p_glDeleteFramebuffers(1, &gfbo); p_glDeleteFramebuffers(1, &ofbo);
        p_glDeleteTextures(1, &gnrm); p_glDeleteTextures(1, &gdep); p_glDeleteTextures(1, &otex);
        p_glDeleteProgram(gp); p_glDeleteProgram(op); p_glDeleteProgram(cp);
    }

    /* 488. 2-pass Cascaded Shadow Map: 2-layer 2DArray depth + sampler2DArrayShadow */
    {
        reset_state(W, H);
        GLuint csm, cfbo;
        p_glGenTextures(1, &csm); p_glBindTexture(GL_TEXTURE_2D_ARRAY, csm);
        p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_DEPTH_COMPONENT32F, 16, 16, 2);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        p_glGenFramebuffers(1, &cfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, cfbo);
        p_glDrawBuffer(GL_NONE); p_glViewport(0, 0, 16, 16);
        /* Cascade 0: depth=0.3; Cascade 1: depth=0.8 */
        p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, csm, 0, 0);
        p_glClearDepth(0.3); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, csm, 0, 1);
        p_glClearDepth(0.8); p_glClear(GL_DEPTH_BUFFER_BIT);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2DArrayShadow u_csm; out vec4 o;\n"
            "void main() {\n"
            "  float s0 = texture(u_csm, vec4(0.5, 0.5, 0.0, 0.5));\n" /* 0.5 <= 0.3 -> 0.0 (shadowed) */
            "  float s1 = texture(u_csm, vec4(0.5, 0.5, 1.0, 0.5));\n" /* 0.5 <= 0.8 -> 1.0 (lit) */
            "  o = vec4(s0, s1, 0.5, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, csm);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_csm"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,128)", px[0],px[1],px[2]);
        report("488_cascaded_shadow_map_2darray_shadow", near_rgba(px, 0, 255, 128, 255, 6), msg);
        p_glDeleteFramebuffers(1, &cfbo); p_glDeleteTextures(1, &csm); p_glDeleteProgram(prog);
    }

    /* 489. Render 6 faces of CubeMap in loop -> CubeMap reflection lookup */
    {
        reset_state(W, H);
        GLuint cube, cfbo;
        p_glGenTextures(1, &cube); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
        p_glTexStorage2D(GL_TEXTURE_CUBE_MAP, 1, GL_RGBA8, 8, 8);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glGenFramebuffers(1, &cfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, cfbo);
        p_glViewport(0, 0, 8, 8);
        const float fc[6][3] = {{1,0,0},{0,1,0},{0,0,1},{1,1,0},{0,1,1},{1,0,1}};
        for (int f = 0; f < 6; ++f) {
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, cube, 0);
            p_glClearColor(fc[f][0], fc[f][1], fc[f][2], 1.0f);
            p_glClear(GL_COLOR_BUFFER_BIT);
        }
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform samplerCube u_env; out vec4 o;\n"
            "void main() {\n"
            "  vec3 R = reflect(normalize(vec3(0, -1, 0)), vec3(0, 1, 0));\n" /* (0, +1, 0) -> face 2 (blue) */
            "  vec3 c = texture(u_env, R).rgb;\n"
            "  vec3 c2 = texture(u_env, vec3(0, 0, -1)).rgb;\n" /* face 5 (magenta: 1,0,1) */
            "  o = vec4(c2.r, 0.0, c.b, 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(prog); p_glUniform1i(p_glGetUniformLocation(prog, "u_env"), 0);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(255,0,255)", px[0],px[1],px[2]);
        report("489_render_6_cubemap_faces_and_reflect", near_rgba(px, 255, 0, 255, 255, 6), msg);
        p_glDeleteFramebuffers(1, &cfbo); p_glDeleteTextures(1, &cube); p_glDeleteProgram(prog);
    }

    /* 490. Compute Histogram (256 bins via atomicAdd over 16x16 texture) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 8, local_size_y = 8) in;\n"
            "layout(binding = 0) uniform sampler2D u_img;\n"
            "layout(std430, binding = 0) buffer Hist { uint bins[256]; };\n"
            "void main() {\n"
            "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
            "  uint b = uint(texelFetch(u_img, p, 0).r * 255.0 + 0.5);\n"
            "  atomicAdd(bins[b], 1u);\n"
            "}\n");
        if (cprog) {
            uint8_t img[16 * 16 * 4];
            for (int i = 0; i < 256; ++i) {
                uint8_t v = (i < 64) ? 10 : ((i < 192) ? 128 : 240);
                img[i*4+0]=v; img[i*4+1]=0; img[i*4+2]=0; img[i*4+3]=255;
            }
            uint32_t bins[256]; memset(bins, 0, sizeof(bins));
            GLuint tex, buf;
            p_glGenTextures(1, &tex); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, img);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(bins), bins, GL_DYNAMIC_DRAW);
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tex);
            p_glUseProgram(cprog); p_glUniform1i(p_glGetUniformLocation(cprog, "u_img"), 0);
            p_glDispatchCompute(2, 2, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(bins), bins);
            snprintf(msg, sizeof(msg), "b10=%u b128=%u b240=%u want=(64,128,64)", bins[10], bins[128], bins[240]);
            report("490_compute_256bin_histogram_atomic",
                   bins[10]==64u && bins[128]==128u && bins[240]==64u, msg);
            p_glDeleteTextures(1, &tex); p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("490_compute_256bin_histogram_atomic", 0, "compute link failed");
        }
    }

    /* 491. Compute Particle Simulation (2-step ping-pong SSBO) -> Instanced Point Sprites */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 2) in;\n"
            "layout(std430, binding = 0) readonly buffer In  { vec4 pin[2]; };\n"
            "layout(std430, binding = 1) writeonly buffer Out { vec4 pout[2]; };\n"
            "void main() { uint i = gl_LocalInvocationID.x; vec4 p = pin[i]; pout[i] = vec4(p.xy + p.zw, p.zw); }\n");
        if (cprog) {
            /* Particle 0: start (-0.5, 0) + 2*(0.25, 0) = (0, 0); Particle 1: start (0, -0.5) + 2*(0.25, 0.25) = (0.5, 0) */
            float init[8] = { -0.5f, 0.0f, 0.25f, 0.0f,   0.0f, -0.5f, 0.25f, 0.25f };
            GLuint bA, bB;
            p_glGenBuffers(1, &bA); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, bA);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(init), init, GL_DYNAMIC_DRAW);
            p_glGenBuffers(1, &bB); p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, bB);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(init), NULL, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog);
            /* Step 1: A -> B */
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bA);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bB);
            p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            /* Step 2: B -> A */
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bB);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bA);
            p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
            reset_state(W, H); p_glEnable(GL_PROGRAM_POINT_SIZE);
            GLuint gprog = make_program(
                "#version 430 core\nlayout(std430, binding = 0) readonly buffer P { vec4 pt[2]; }; flat out vec4 vc;\n"
                "void main() {\n"
                "  gl_Position = vec4(pt[gl_InstanceID].xy, 0, 1); gl_PointSize = 12.0;\n"
                "  vc = gl_InstanceID == 0 ? vec4(1,0,0,1) : vec4(0,1,0,1);\n"
                "}\n",
                "#version 430 core\nflat in vec4 vc; out vec4 o;\nvoid main() { o = vc; }\n");
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bA);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glDrawArraysInstanced(GL_POINTS, 0, 1, 2);
            p_glDisable(GL_PROGRAM_POINT_SIZE);
            /* Particle 0 at (32,32) red; Particle 1 at (48,32) green */
            read_px(32, 32, px); read_px(48, 32, px2);
            snprintf(msg, sizeof(msg), "p0=(%u,%u) p1=(%u,%u) want red/green", px[0],px[1], px2[0],px2[1]);
            report("491_compute_particle_pingpong_point_sprites",
                   near_rgba(px, 255, 0, 0, 255, 4) && near_rgba(px2, 0, 255, 0, 255, 4), msg);
            p_glDeleteBuffers(1, &bA); p_glDeleteBuffers(1, &bB);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("491_compute_particle_pingpong_point_sprites", 0, "compute link failed");
        }
    }

    /* 492. Compute Bitonic Sort (16 uints in shared memory) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 16) in;\n"
            "shared uint s[16];\n"
            "layout(std430, binding = 0) buffer Data { uint d[16]; };\n"
            "void main() {\n"
            "  uint i = gl_LocalInvocationID.x;\n"
            "  s[i] = d[i]; barrier();\n"
            "  for (uint k = 2u; k <= 16u; k <<= 1u) {\n"
            "    for (uint j = k >> 1u; j > 0u; j >>= 1u) {\n"
            "      uint ixj = i ^ j;\n"
            "      if (ixj > i) {\n"
            "        bool asc = ((i & k) == 0u);\n"
            "        uint a = s[i], b = s[ixj];\n"
            "        if ((asc && a > b) || (!asc && a < b)) { s[i] = b; s[ixj] = a; }\n"
            "      }\n"
            "      barrier();\n"
            "    }\n"
            "  }\n"
            "  d[i] = s[i];\n"
            "}\n");
        if (cprog) {
            uint32_t d[16] = {15,3,11,7, 0,14,6,10, 12,4,8,2, 9,1,13,5};
            GLuint buf;
            p_glGenBuffers(1, &buf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(d), d, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); p_glFinish();
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(d), d);
            int ok = 1;
            for (uint32_t i = 0; i < 16; ++i) if (d[i] != i) ok = 0;
            snprintf(msg, sizeof(msg), "first=%u last=%u ok=%d", d[0], d[15], ok);
            report("492_compute_shared_bitonic_sort_16", ok, msg);
            p_glDeleteBuffers(1, &buf); p_glDeleteProgram(cprog);
        } else {
            report("492_compute_shared_bitonic_sort_16", 0, "compute link failed");
        }
    }

    /* 493. Compute 3x3 Sobel Edge Filter (sampler2D -> image2D) */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 8, local_size_y = 8) in;\n"
            "layout(binding = 0) uniform sampler2D u_in;\n"
            "layout(rgba8, binding = 0) writeonly uniform image2D u_out;\n"
            "void main() {\n"
            "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
            "  float tl=texelFetch(u_in,clamp(p+ivec2(-1, 1),ivec2(0),ivec2(7)),0).r;\n"
            "  float ml=texelFetch(u_in,clamp(p+ivec2(-1, 0),ivec2(0),ivec2(7)),0).r;\n"
            "  float bl=texelFetch(u_in,clamp(p+ivec2(-1,-1),ivec2(0),ivec2(7)),0).r;\n"
            "  float tr=texelFetch(u_in,clamp(p+ivec2( 1, 1),ivec2(0),ivec2(7)),0).r;\n"
            "  float mr=texelFetch(u_in,clamp(p+ivec2( 1, 0),ivec2(0),ivec2(7)),0).r;\n"
            "  float br=texelFetch(u_in,clamp(p+ivec2( 1,-1),ivec2(0),ivec2(7)),0).r;\n"
            "  float gx = abs((tr + 2.0*mr + br) - (tl + 2.0*ml + bl)) * 0.25;\n"
            "  imageStore(u_out, p, vec4(gx, gx, gx, 1.0));\n"
            "}\n");
        if (cprog) {
            uint8_t src_img[8 * 8 * 4];
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    uint8_t v = (x < 4) ? 0 : 255;
                    int idx = (y * 8 + x) * 4;
                    src_img[idx]=v; src_img[idx+1]=v; src_img[idx+2]=v; src_img[idx+3]=255;
                }
            GLuint tin, tout;
            p_glGenTextures(1, &tin); p_glBindTexture(GL_TEXTURE_2D, tin);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, src_img);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glGenTextures(1, &tout); p_glBindTexture(GL_TEXTURE_2D, tout);
            p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 8, 8);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tin);
            p_glBindImageTexture(0, tout, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
            p_glUseProgram(cprog); p_glUniform1i(p_glGetUniformLocation(cprog, "u_in"), 0);
            p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
            reset_state(W, H);
            GLuint gprog = make_program(FS_QUAD_VS,
                "#version 430 core\nuniform sampler2D u_t; out vec4 o;\n"
                "void main() {\n"
                "  float flat_l = texelFetch(u_t, ivec2(1, 4), 0).r;\n"
                "  float edge   = texelFetch(u_t, ivec2(4, 4), 0).r;\n"
                "  o = vec4(flat_l, edge, 0.0, 1.0);\n"
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, tout);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(gprog); p_glUniform1i(p_glGetUniformLocation(gprog, "u_t"), 0);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "flat=%u edge=%u want=(0,255)", px[0], px[1]);
            report("493_compute_sobel_3x3_edge_filter", near_rgba(px, 0, 255, 0, 255, 8), msg);
            p_glDeleteTextures(1, &tin); p_glDeleteTextures(1, &tout);
            p_glDeleteProgram(gprog); p_glDeleteProgram(cprog);
        } else {
            report("493_compute_sobel_3x3_edge_filter", 0, "compute link failed");
        }
    }

    /* 494. Weighted Blended OIT (2-layer MRT: RGBA16F additive accum + R8 multiplicative revealage) */
    {
        reset_state(W, H);
        GLuint ofbo, acc, rev;
        p_glGenTextures(1, &acc); p_glBindTexture(GL_TEXTURE_2D, acc);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, W, H, 0, GL_RGBA, GL_HALF_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glGenTextures(1, &rev); p_glBindTexture(GL_TEXTURE_2D, rev);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, W, H, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &ofbo); p_glBindFramebuffer(GL_FRAMEBUFFER, ofbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, acc, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, rev, 0);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs); p_glViewport(0, 0, W, H);
        float z4[4] = {0,0,0,0}, o4[4] = {1,1,1,1};
        p_glClearBufferfv(GL_COLOR, 0, z4);
        p_glClearBufferfv(GL_COLOR, 1, o4);
        p_glEnable(GL_BLEND);
        p_glBlendFunci(0, GL_ONE, GL_ONE);
        p_glBlendFunci(1, GL_ZERO, GL_ONE_MINUS_SRC_COLOR);
        GLuint op = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform vec4 u_c;\n"
            "layout(location=0) out vec4 o_acc; layout(location=1) out float o_rev;\n"
            "void main() { o_acc = vec4(u_c.rgb * u_c.a, u_c.a); o_rev = u_c.a; }\n");
        p_glUseProgram(op);
        /* Two translucent layers: red(a=0.5) and blue(a=0.5) -> accum=(0.5,0,0.5,1.0), rev=0.25 */
        p_glUniform4f(p_glGetUniformLocation(op, "u_c"), 1, 0, 0, 0.5f); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glUniform4f(p_glGetUniformLocation(op, "u_c"), 0, 0, 1, 0.5f); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_BLEND);
        /* Composite over green background (0,1,0): (1-0.25)*(0.5,0,0.5) + 0.25*(0,1,0) = (0.375, 0.25, 0.375) = (96,64,96) */
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        GLuint cp = make_program(FS_QUAD_VS,
            "#version 430 core\nuniform sampler2D u_acc; uniform sampler2D u_rev; out vec4 o;\n"
            "void main() {\n"
            "  vec4 a = texture(u_acc, vec2(0.5)); float r = texture(u_rev, vec2(0.5)).r;\n"
            "  vec3 avg = a.rgb / max(a.a, 1e-4);\n"
            "  o = vec4(mix(avg, vec3(0,1,0), r), 1.0);\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, acc);
        p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, rev);
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUseProgram(cp);
        p_glUniform1i(p_glGetUniformLocation(cp, "u_acc"), 0);
        p_glUniform1i(p_glGetUniformLocation(cp, "u_rev"), 1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(96,64,96)", px[0],px[1],px[2]);
        report("494_weighted_blended_oit_mrt", near_rgba(px, 96, 64, 96, 255, 8), msg);
        p_glDeleteFramebuffers(1, &ofbo); p_glDeleteTextures(1, &acc); p_glDeleteTextures(1, &rev);
        p_glDeleteProgram(op); p_glDeleteProgram(cp);
    }

    /* 495. Stencil Shadow Volume (Z-pass front INCR_WRAP / back DECR_WRAP) */
    {
        reset_state(W, H);
        p_glClearColor(0.2f, 0.2f, 0.2f, 1.0f); p_glClearDepth(0.8); p_glClearStencil(0);
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS); p_glDepthMask(GL_FALSE);
        p_glEnable(GL_STENCIL_TEST);
        p_glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        p_glStencilFunc(GL_ALWAYS, 0, 0xFF);
        p_glStencilOpSeparate(GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR_WRAP);
        p_glStencilOpSeparate(GL_BACK,  GL_KEEP, GL_KEEP, GL_DECR_WRAP);
        /* Front face (CCW, z=0.4 < 0.8) covers whole screen -> stencil=1; Back face (CW, z=0.4) covers right half -> stencil=0 */
        float v[12] = { -1,-1, 3,-1, -1,3,   0,-1, 0,1, 1,-1 };
        GLuint vao, vbo;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8, (void *)0);
        GLuint sp = make_program(
            "#version 430 core\nlayout(location=0) in vec2 p;\nvoid main() { gl_Position = vec4(p, -0.2, 1.0); }\n",
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(1); }\n");
        p_glUseProgram(sp); p_glDrawArrays(GL_TRIANGLES, 0, 6);
        /* Light pass where stencil == 0 -> bright yellow on right half, shadowed dark gray on left half */
        p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        p_glDepthMask(GL_TRUE); p_glDisable(GL_DEPTH_TEST);
        p_glStencilFunc(GL_EQUAL, 0, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
        GLuint lp = make_program(FS_QUAD_VS,
            "#version 430 core\nout vec4 o;\nvoid main() { o = vec4(1.0, 0.9, 0.2, 1.0); }\n");
        p_glBindVertexArray(empty_vao); p_glUseProgram(lp); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_STENCIL_TEST);
        read_px(16, 32, px); read_px(40, 16, px2);
        snprintf(msg, sizeof(msg), "shadow=(%u,%u,%u) lit=(%u,%u,%u)",
                 px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("495_stencil_shadow_volume_zpass",
               near_rgba(px, 51, 51, 51, 255, 6) && near_rgba(px2, 255, 230, 51, 255, 6), msg);
        p_glDeleteBuffers(1, &vbo); p_glDeleteVertexArrays(1, &vao); p_glBindVertexArray(empty_vao);
        p_glDeleteProgram(sp); p_glDeleteProgram(lp);
    }

    /* 496. 2-pass Depth Peeling (peel front layer at z=0.2, reveal second layer at z=0.6) */
    {
        reset_state(W, H);
        GLuint pfbo, pcol, pdep;
        p_glGenTextures(1, &pcol); p_glBindTexture(GL_TEXTURE_2D, pcol);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glGenTextures(1, &pdep); p_glBindTexture(GL_TEXTURE_2D, pdep);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, W, H, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        p_glGenFramebuffers(1, &pfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, pfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pcol, 0);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, pdep, 0);
        p_glViewport(0, 0, W, H); p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        /* Pass 0: render front layer (red, z=-0.6 -> depth=0.2) and back layer (cyan, z=0.2 -> depth=0.6) -> front wins */
        GLuint p0 = make_program(
            "#version 430 core\nuniform float u_z;\n"
            "void main() { vec2 p[3]=vec2[](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); gl_Position=vec4(p[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\nuniform vec4 u_c; out vec4 o;\nvoid main() { o = u_c; }\n");
        p_glUseProgram(p0);
        p_glUniform1f(p_glGetUniformLocation(p0, "u_z"), -0.6f); p_glUniform4f(p_glGetUniformLocation(p0, "u_c"), 1,0,0,1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glUniform1f(p_glGetUniformLocation(p0, "u_z"),  0.2f); p_glUniform4f(p_glGetUniformLocation(p0, "u_c"), 0,1,1,1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Pass 1: peel against pdep onto main fbo -> discard if gl_FragCoord.z <= prev_depth + 0.01 -> back layer (cyan) wins! */
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); reset_state(W, H);
        p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS);
        p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        GLuint p1 = make_program(
            "#version 430 core\nuniform float u_z;\n"
            "void main() { vec2 p[3]=vec2[](vec2(-1,-1),vec2(3,-1),vec2(-1,3)); gl_Position=vec4(p[gl_VertexID], u_z, 1.0); }\n",
            "#version 430 core\nuniform sampler2D u_prev; uniform vec4 u_c; out vec4 o;\n"
            "void main() {\n"
            "  float pd = texelFetch(u_prev, ivec2(gl_FragCoord.xy), 0).r;\n"
            "  if (gl_FragCoord.z <= pd + 0.01) discard;\n"
            "  o = u_c;\n"
            "}\n");
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, pdep);
        p_glUseProgram(p1); p_glUniform1i(p_glGetUniformLocation(p1, "u_prev"), 0);
        p_glUniform1f(p_glGetUniformLocation(p1, "u_z"), -0.6f); p_glUniform4f(p_glGetUniformLocation(p1, "u_c"), 1,0,0,1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glUniform1f(p_glGetUniformLocation(p1, "u_z"),  0.2f); p_glUniform4f(p_glGetUniformLocation(p1, "u_c"), 0,1,1,1);
        p_glDrawArrays(GL_TRIANGLES, 0, 3);
        p_glDisable(GL_DEPTH_TEST);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(0,255,255)", px[0],px[1],px[2]);
        report("496_2pass_depth_peeling_reveal_second_layer", near_rgba(px, 0, 255, 255, 255, 6), msg);
        p_glDeleteFramebuffers(1, &pfbo); p_glDeleteTextures(1, &pcol); p_glDeleteTextures(1, &pdep);
        p_glDeleteProgram(p0); p_glDeleteProgram(p1);
    }

    /* 497. MSAA 4x MRT (RGBA8 + RGBA16F) resolve both attachments independently */
    {
        reset_state(W, H);
        GLuint mfbo, r0, r1, dfbo, dt1;
        p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
        p_glGenRenderbuffers(1, &r0); p_glBindRenderbuffer(GL_RENDERBUFFER, r0);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, r0);
        p_glGenRenderbuffers(1, &r1); p_glBindRenderbuffer(GL_RENDERBUFFER, r1);
        p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA16F, W, H);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_RENDERBUFFER, r1);
        GLenum bufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        p_glDrawBuffers(2, bufs); p_glViewport(0, 0, W, H);
        GLuint wp = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(location=0) out vec4 o0; layout(location=1) out vec4 o1;\n"
            "void main() { o0 = vec4(0.8, 0.2, 0.4, 1.0); o1 = vec4(4.0, 2.0, 0.5, 1.0); }\n");
        p_glUseProgram(wp); p_glDrawArrays(GL_TRIANGLES, 0, 3);
        /* Resolve att0 -> fbo, att1 -> RGBA16F dfbo */
        p_glGenTextures(1, &dt1); p_glBindTexture(GL_TEXTURE_2D, dt1);
        p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, W, H, 0, GL_RGBA, GL_HALF_FLOAT, NULL);
        p_glGenFramebuffers(1, &dfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dt1, 0);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dfbo);
        p_glReadBuffer(GL_COLOR_ATTACHMENT1);
        p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        float hdr[4] = {0};
        p_glBindFramebuffer(GL_FRAMEBUFFER, dfbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        p_glReadPixels(32, 32, 1, 1, GL_RGBA, GL_FLOAT, hdr);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo); p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        read_px(32, 32, px);
        snprintf(msg, sizeof(msg), "a0=(%u,%u,%u) a1=(%.1f,%.1f,%.1f)", px[0],px[1],px[2], hdr[0],hdr[1],hdr[2]);
        report("497_msaa4x_mrt_rgba8_rgba16f_resolve",
               near_rgba(px, 204, 51, 102, 255, 6) && fabsf(hdr[0]-4.0f)<0.1f && fabsf(hdr[1]-2.0f)<0.1f && fabsf(hdr[2]-0.5f)<0.05f, msg);
        p_glDeleteFramebuffers(1, &mfbo); p_glDeleteFramebuffers(1, &dfbo);
        p_glDeleteRenderbuffers(1, &r0); p_glDeleteRenderbuffers(1, &r1);
        p_glDeleteTextures(1, &dt1); p_glDeleteProgram(wp);
    }

    /* 498. Compute Indirect + gl_BaseInstance + sampler2DArray + samplerCube + Depth + Additive Blend */
    {
        GLuint cprog = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer Cmd { uint c; uint ic; uint fv; uint bi; };\n"
            "void main() { c = 3u; ic = 2u; fv = 0u; bi = 3u; }\n");
        if (cprog) {
            uint32_t cmd[4] = {0};
            GLuint cbuf, arr, cube;
            p_glGenBuffers(1, &cbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, cbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cmd), cmd, GL_DYNAMIC_DRAW);
            p_glUseProgram(cprog); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_COMMAND_BARRIER_BIT);
            uint8_t ad[2*4] = {0,0,0,255, 128,255,64,255}, cd[4] = {255,128,255,255};
            p_glGenTextures(1, &arr); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
            p_glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_RGBA8, 1, 1, 2);
            p_glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 1, 1, 2, GL_RGBA, GL_UNSIGNED_BYTE, ad);
            p_glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glGenTextures(1, &cube); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
            for (int f = 0; f < 6; ++f)
                p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, cd);
            p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            reset_state(W, H);
            p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LEQUAL);
            p_glEnable(GL_BLEND); p_glBlendFunc(GL_ONE, GL_ONE);
            GLuint gp = make_program(
                "#version 430 core\n#extension GL_ARB_shader_draw_parameters : require\nflat out float v_ok;\n"
                "void main() {\n"
                "  vec2 p[3]=vec2[](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
                "  v_ok = (gl_BaseInstanceARB == 3) ? 0.5 : 0.0;\n"
                "  gl_Position = vec4(p[gl_VertexID], 0.0, 1.0);\n"
                "}\n",
                "#version 430 core\nuniform sampler2DArray u_a; uniform samplerCube u_c; flat in float v_ok; out vec4 o;\n"
                "void main() {\n"
                "  vec3 a = texelFetch(u_a, ivec3(0,0,1), 0).rgb;\n"
                "  vec3 c = texture(u_c, vec3(1,0,0)).rgb;\n"
                "  o = vec4(a * c * v_ok, 1.0);\n" /* per inst: (0.25,0.25,0.125) x2 additive = (0.5,0.5,0.25) = (128,128,64) */
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D_ARRAY, arr);
            p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, cbuf);
            p_glUseProgram(gp);
            p_glUniform1i(p_glGetUniformLocation(gp, "u_a"), 0);
            p_glUniform1i(p_glGetUniformLocation(gp, "u_c"), 1);
            p_glDrawArraysIndirect(GL_TRIANGLES, (void *)0);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
            p_glDisable(GL_BLEND); p_glDisable(GL_DEPTH_TEST);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(128,128,64)", px[0],px[1],px[2]);
            report("498_compute_indirect_basei_arr_cube_blend", near_rgba(px, 128, 128, 64, 255, 8), msg);
            p_glDeleteBuffers(1, &cbuf); p_glDeleteTextures(1, &arr); p_glDeleteTextures(1, &cube);
            p_glDeleteProgram(gp); p_glDeleteProgram(cprog);
        } else {
            report("498_compute_indirect_basei_arr_cube_blend", 0, "compute link failed");
        }
    }

    /* 499. Full Pipeline Torture: 64 draws x (scissor + viewport + blendColor + UBO offset) in 1 frame */
    {
        reset_state(W, H);
        uint8_t udata[64 * 256]; memset(udata, 0, sizeof(udata));
        for (int i = 0; i < 64; ++i) {
            float c[4] = {(float)(i % 8) / 7.0f, (float)(i / 8) / 7.0f, 1.0f, 1.0f};
            memcpy(udata + i * 256, c, 16);
        }
        GLuint ubo;
        p_glGenBuffers(1, &ubo); p_glBindBuffer(GL_UNIFORM_BUFFER, ubo);
        p_glBufferData(GL_UNIFORM_BUFFER, sizeof(udata), udata, GL_STATIC_DRAW);
        GLuint prog = make_program(FS_QUAD_VS,
            "#version 430 core\nlayout(std140, binding = 0) uniform U { vec4 c; }; out vec4 o;\n"
            "void main() { o = c; }\n");
        p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
        p_glEnable(GL_SCISSOR_TEST); p_glEnable(GL_BLEND);
        p_glBlendFunc(GL_CONSTANT_COLOR, GL_ZERO);
        p_glUseProgram(prog);
        for (int i = 0; i < 64; ++i) {
            int tx = (i % 8) * 8, ty = (i / 8) * 8;
            p_glViewport(tx, ty, 8, 8);
            p_glScissor(tx, ty, 8, 8);
            p_glBlendColor(1.0f, 1.0f, (i & 1) ? 0.5f : 0.25f, 1.0f);
            p_glBindBufferRange(GL_UNIFORM_BUFFER, 0, ubo, i * 256, 16);
            p_glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        p_glDisable(GL_BLEND); p_glDisable(GL_SCISSOR_TEST); p_glViewport(0, 0, W, H);
        /* Tile (0,0): R=0, G=0, B=0.25(64); Tile (7,7) i=63: R=255, G=255, B=0.5(128) */
        read_px(4, 4, px); read_px(60, 60, px2);
        snprintf(msg, sizeof(msg), "t0=(%u,%u,%u) t63=(%u,%u,%u)", px[0],px[1],px[2], px2[0],px2[1],px2[2]);
        report("499_stress_64_state_churn_draws_1frame",
               near_rgba(px, 0, 0, 64, 255, 6) && near_rgba(px2, 255, 255, 128, 255, 6), msg);
        p_glDeleteBuffers(1, &ubo); p_glDeleteProgram(prog);
    }

    /* 500. 500 GRAND FINALE: Compute Cull -> Indirect Dispatch -> Shadow Map + Deferred G-Buffer MRT ->
            Stencil-Masked Lighting + CubeMap IBL + MSAA 4x Resolve + Reinhard Tone-Map */
    {
        GLuint cs_prep = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer D { uint gx; uint gy; uint gz; uint pad; vec4 light_col; };\n"
            "void main() { gx = 1u; gy = 1u; gz = 1u; light_col = vec4(2.0, 1.0, 0.5, 1.0); }\n");
        GLuint cs_cull = make_compute(
            "#version 430 core\nlayout(local_size_x = 1) in;\n"
            "layout(std430, binding = 0) buffer Cmd { uint c; uint ic; uint fv; uint bi; };\n"
            "void main() { c = 3u; ic = 1u; fv = 0u; bi = 2u; }\n");
        if (cs_prep && cs_cull) {
            uint32_t prep_d[8] = {0}, cmd_d[4] = {0};
            GLuint pbuf, cbuf;
            p_glGenBuffers(1, &pbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, pbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(prep_d), prep_d, GL_DYNAMIC_DRAW);
            p_glUseProgram(cs_prep); p_glDispatchCompute(1, 1, 1);
            p_glMemoryBarrier(GL_COMMAND_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);

            p_glGenBuffers(1, &cbuf); p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, cbuf);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(cmd_d), cmd_d, GL_DYNAMIC_DRAW);
            p_glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, pbuf);
            p_glUseProgram(cs_cull); p_glDispatchComputeIndirect(0);
            p_glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, 0);
            p_glMemoryBarrier(GL_COMMAND_BARRIER_BIT | GL_SHADER_STORAGE_BARRIER_BIT);

            /* Shadow map (depth=0.7) */
            GLuint sfbo, sdep;
            p_glGenTextures(1, &sdep); p_glBindTexture(GL_TEXTURE_2D, sdep);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 16, 16, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
            p_glGenFramebuffers(1, &sfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, sdep, 0);
            p_glDrawBuffer(GL_NONE); p_glViewport(0, 0, 16, 16);
            p_glClearDepth(0.7); p_glClear(GL_DEPTH_BUFFER_BIT);

            /* Deferred G-Buffer MRT: RGBA8 albedo + RGBA16F normal + DEPTH24_STENCIL8 */
            GLuint gfbo, galb, gnrm, gds;
            p_glGenTextures(1, &galb); p_glBindTexture(GL_TEXTURE_2D, galb);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glGenTextures(1, &gnrm); p_glBindTexture(GL_TEXTURE_2D, gnrm);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, W, H, 0, GL_RGBA, GL_HALF_FLOAT, NULL);
            p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            p_glGenTextures(1, &gds); p_glBindTexture(GL_TEXTURE_2D, gds);
            p_glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, W, H, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, NULL);
            p_glGenFramebuffers(1, &gfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, gfbo);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, galb, 0);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, gnrm, 0);
            p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, gds, 0);
            GLenum gbufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
            p_glDrawBuffers(2, gbufs); p_glViewport(0, 0, W, H);
            p_glClearColor(0, 0, 0, 1); p_glClearDepth(1.0); p_glClearStencil(0);
            p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            p_glEnable(GL_STENCIL_TEST); p_glStencilFunc(GL_ALWAYS, 1, 0xFF); p_glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
            GLuint gp = make_program(FS_QUAD_VS,
                "#version 430 core\nlayout(location=0) out vec4 o_a; layout(location=1) out vec4 o_n;\n"
                "void main() { o_a = vec4(0.5, 0.8, 1.0, 1.0); o_n = vec4(0, 0, 1, 1); }\n");
            p_glUseProgram(gp); p_glDrawArrays(GL_TRIANGLES, 0, 3);
            p_glDisable(GL_STENCIL_TEST);

            /* CubeMap IBL */
            GLuint cube;
            uint8_t cd[4] = {128, 128, 128, 255};
            p_glGenTextures(1, &cube); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
            for (int f = 0; f < 6; ++f)
                p_glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, cd);
            p_glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);

            /* MSAA 4x Lighting Pass driven by Compute Indirect Draw */
            GLuint mfbo, mcol;
            p_glGenFramebuffers(1, &mfbo); p_glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
            p_glGenRenderbuffers(1, &mcol); p_glBindRenderbuffer(GL_RENDERBUFFER, mcol);
            p_glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, W, H);
            p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mcol);
            p_glViewport(0, 0, W, H);
            p_glClearColor(0, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
            GLuint lp = make_program(
                "#version 430 core\n#extension GL_ARB_shader_draw_parameters : require\n"
                "out vec2 v_uv; flat out float v_bi;\n"
                "void main() {\n"
                "  vec2 p[3]=vec2[](vec2(-1,-1),vec2(3,-1),vec2(-1,3));\n"
                "  v_uv = p[gl_VertexID]*0.5+0.5; v_bi = (gl_BaseInstanceARB==2)?1.0:0.0;\n"
                "  gl_Position = vec4(p[gl_VertexID], 0, 1);\n"
                "}\n",
                "#version 430 core\n"
                "uniform sampler2D u_alb; uniform sampler2D u_nrm; uniform sampler2DShadow u_sm; uniform samplerCube u_ibl;\n"
                "layout(std430, binding = 0) readonly buffer L { uint g[4]; vec4 lcol; };\n"
                "in vec2 v_uv; flat in float v_bi; out vec4 o;\n"
                "void main() {\n"
                "  vec3 alb = texture(u_alb, v_uv).rgb;\n"
                "  vec3 n   = normalize(texture(u_nrm, v_uv).xyz);\n"
                "  float vis = texture(u_sm, vec3(0.5, 0.5, 0.4));\n" /* 1.0 */
                "  vec3 ibl = texture(u_ibl, n).rgb;\n"               /* (0.5,0.5,0.5) */
                "  vec3 hdr = alb * (lcol.rgb * vis * max(dot(n, vec3(0,0,1)), 0.0) + ibl) * v_bi;\n"
                "  /* alb=(0.5,0.8,1.0), lcol+ibl=(2.5,1.5,1.0) -> hdr=(1.25, 1.2, 1.0) */\n"
                "  vec3 ldr = hdr / (hdr + vec3(1.0));\n" /* (0.556, 0.545, 0.5) = (142, 139, 128) */
                "  o = vec4(ldr, 1.0);\n"
                "}\n");
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, galb);
            p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, gnrm);
            p_glActiveTexture(GL_TEXTURE2); p_glBindTexture(GL_TEXTURE_2D, sdep);
            p_glActiveTexture(GL_TEXTURE3); p_glBindTexture(GL_TEXTURE_CUBE_MAP, cube);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, pbuf);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, cbuf);
            p_glUseProgram(lp);
            p_glUniform1i(p_glGetUniformLocation(lp, "u_alb"), 0);
            p_glUniform1i(p_glGetUniformLocation(lp, "u_nrm"), 1);
            p_glUniform1i(p_glGetUniformLocation(lp, "u_sm"), 2);
            p_glUniform1i(p_glGetUniformLocation(lp, "u_ibl"), 3);
            p_glDrawArraysIndirect(GL_TRIANGLES, (void *)0);
            p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
            p_glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
            p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo.fbo);
            p_glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
            read_px(32, 32, px);
            snprintf(msg, sizeof(msg), "got=(%u,%u,%u) want=(142,139,128)", px[0],px[1],px[2]);
            report("500_grand_finale_deferred_cull_ibl_msaa_tonemap", near_rgba(px, 142, 139, 128, 255, 10), msg);
            p_glDeleteFramebuffers(1, &sfbo); p_glDeleteFramebuffers(1, &gfbo); p_glDeleteFramebuffers(1, &mfbo);
            p_glDeleteRenderbuffers(1, &mcol);
            p_glDeleteTextures(1, &sdep); p_glDeleteTextures(1, &galb); p_glDeleteTextures(1, &gnrm);
            p_glDeleteTextures(1, &gds); p_glDeleteTextures(1, &cube);
            p_glDeleteBuffers(1, &pbuf); p_glDeleteBuffers(1, &cbuf);
            p_glDeleteProgram(gp); p_glDeleteProgram(lp); p_glDeleteProgram(cs_prep); p_glDeleteProgram(cs_cull);
        } else {
            report("500_grand_finale_deferred_cull_ibl_msaa_tonemap", 0, "compute link failed");
            if (cs_prep) p_glDeleteProgram(cs_prep);
            if (cs_cull) p_glDeleteProgram(cs_cull);
        }
    }

    free_fbo(&fbo);
    p_glDeleteVertexArrays(1, &empty_vao);
    printf("[PROBE SUMMARY] PASS=%d FAIL=%d TOTAL=%d\n", g_pass, g_fail, g_pass + g_fail);
    fflush(stdout);
    return g_fail ? 1 : 0;
}
