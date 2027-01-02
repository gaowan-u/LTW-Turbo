/**
 * Created by: artDev
 * Copyright (c) 2025 artDev, SerpentSpirale, CADIndie.
 * For use under LGPL-3.0
 */

/**
 * 文件功能：纹理内部格式选择与转换。
 *
 * 把桌面 GL 允许、GLES 不支持的 internalformat/type/format 组合映射为
 * GLES 可用格式（深度、BGRA、GL_ALPHA、GL_LUMINANCE 等），并修正
 * 数据指针语义（如 glTexImage2D 传 NULL 时确保 GLES 可接受）。
 */
#include <stdbool.h>
#include "egl.h"
#include "glformats.h"
#include "libraryinternal.h"
#include "GL/gl.h"
#include "debug.h"
#include <stdio.h>

// 单通道/双通道/三通道/四通道 unsized 格式按源数据类型选择 GLES3 内部格式。
// 这里不修改 type：data 非空时驱动按 type 读取原始像素数据，若改 type 而不做
// CPU 转换会把数据解释错，甚至越界读取。
static GLint pick_red_internalformat(GLenum type, bool* unsupported) {
    switch(type) {
        case GL_BYTE:
            return GL_R8_SNORM;
        case GL_UNSIGNED_BYTE:
            return GL_R8;
        case GL_HALF_FLOAT:
            return GL_R16F;
        case GL_FLOAT:
            return GL_R32F;
        default:
            *unsupported = true;
            return GL_R8;
    }
}

static GLint pick_rg_internalformat(GLenum type, bool* unsupported) {
    switch(type) {
        case GL_BYTE:
            return GL_RG8_SNORM;
        case GL_UNSIGNED_BYTE:
            return GL_RG8;
        case GL_HALF_FLOAT:
            return GL_RG16F;
        case GL_FLOAT:
            return GL_RG32F;
        default:
            *unsupported = true;
            return GL_RG8;
    }
}

static GLint pick_rgb_internalformat(GLenum type, bool* unsupported) {
    switch(type) {
        case GL_BYTE:
            return GL_RGB8_SNORM;
        case GL_UNSIGNED_BYTE:
            return GL_RGB8;
        case GL_HALF_FLOAT:
            return GL_RGB16F;
        case GL_FLOAT:
            return GL_RGB32F;
        default:
            *unsupported = true;
            return GL_RGB8;
    }
}

static GLint pick_rgba_internalformat(GLenum type, bool* unsupported) {
    switch(type) {
        case GL_BYTE:
            return GL_RGBA8_SNORM;
        case GL_UNSIGNED_BYTE:
            return GL_RGBA8;
        case GL_HALF_FLOAT:
            return GL_RGBA16F;
        case GL_FLOAT:
            return GL_RGBA32F;
        default:
            *unsupported = true;
            return GL_RGBA8;
    }
}

static GLint pick_depth_internalformat(GLenum type, bool* unsupported) {
    switch (type) {
        case GL_UNSIGNED_SHORT:
        case GL_UNSIGNED_INT:
            return GL_DEPTH_COMPONENT16;
        case GL_FLOAT:
            return GL_DEPTH_COMPONENT32F;
        default:
            *unsupported = true;
            return GL_DEPTH_COMPONENT16;
    }
}

static GLint pick_depth_stencil_internalformat(GLenum type, bool* unsupported) {
    switch (type) {
        case GL_UNSIGNED_INT_24_8:
            return GL_DEPTH24_STENCIL8;
        case GL_FLOAT_32_UNSIGNED_INT_24_8_REV:
            return GL_DEPTH32F_STENCIL8;
        default:
            *unsupported = true;
            return GL_DEPTH24_STENCIL8;
    }
}

void pick_format(GLint *internalformat, GLenum* type, GLenum* format) {
    // Workarounds!
    switch (*internalformat) {
        // Two legacy GL formats. From testing, OptiFine wants these to be floats.
        case GL_RGBA12:
        case GL_RGBA16:
            *internalformat = GL_RGBA16F;
            break;
        // GL_ALPHA（桌面/GLES1.x 遗留）：GLES 3.0 移除了该格式，MC 1.12 的
        // 字体纹理用它上传（单通道 alpha 字形）。映射为 GL_R8（GLES 3.0
        // 支持），shader 采样时把 R 通道当 alpha 用（见 fixed_pipeline）。
        case GL_ALPHA:
        case GL_ALPHA4:
        case GL_ALPHA8:
        case GL_ALPHA12:
        case GL_ALPHA16:
        case GL_LUMINANCE:
        case GL_LUMINANCE4:
        case GL_LUMINANCE8:
        case GL_LUMINANCE12:
        case GL_LUMINANCE16:
        case GL_INTENSITY:
        case GL_INTENSITY4:
        case GL_INTENSITY8:
        case GL_INTENSITY12:
        case GL_INTENSITY16:
        case GL_RED:
            *internalformat = GL_R8;
            break;
        case GL_LUMINANCE_ALPHA:
        case GL_LUMINANCE4_ALPHA4:
        case GL_LUMINANCE6_ALPHA2:
        case GL_LUMINANCE8_ALPHA8:
        case GL_LUMINANCE12_ALPHA4:
        case GL_LUMINANCE12_ALPHA12:
        case GL_LUMINANCE16_ALPHA16:
        case GL_RG:
            *internalformat = GL_RG8;
            break;
        // Always use 32-bit float depth for GL_DEPTH_COMPONENT, because the 16-bit depth buffer
        // causes z-fighting in the distance
        case GL_DEPTH_COMPONENT:
            *internalformat = GL_DEPTH_COMPONENT32F;
            break;
        // This appears to be one of the legacy formats from the FPE days, and is not even
        // listed in the format tables in 3.3 core. Still, MC uses it for the depth buffers.
        case GL_DEPTH_COMPONENT32:
            *internalformat = GL_DEPTH_COMPONENT32F;
            break;
        // Unsized depth-stencil. Not sure what uses it but we'll fall back to 24-bit + 8-bit stencil
        case GL_DEPTH_STENCIL:
            *internalformat = GL_DEPTH24_STENCIL8;
            break;
        // Color-renderability workarounds. Yes, those probably decrease performance but they sure do improve compatibility with shaderpacks!
        // Ideally these should only be used on framebuffers, but whatever.
        // In GL, the SNORM formats are color-renderable and support signed normalized values from -1 to 1.
        // Sadly, the only alternative format with the same capabilities that *is* color-renderable in ES is 16-bit float.
        // So, switch to that.
        case GL_R8_SNORM:
            *internalformat = GL_R16F;
            break;
        case GL_RG8_SNORM:
            *internalformat = GL_RG16F;
            break;
        case GL_RGBA8_SNORM:
            *internalformat = GL_RGBA16F;
            break;
        // Fun fact: the only color renderable formats in GLES that have 3 components are
        // GL_R11F_G11F_B10F and GL_RGB8. And only GL_R11F_G11F_B10F supports signed values.
        case GL_RGB8I:
        case GL_RGB16I:
        case GL_RGB32I:
        case GL_RGB8_SNORM:
        case GL_RGB12:
        case GL_RGB16:
        case GL_RGB16F:
        case GL_RGB32F:
            *internalformat = GL_R11F_G11F_B10F;
            break;
        case GL_RGB8UI:
            *internalformat = GL_RGB8;
            break;
        // 其它桌面遗留的 sized RGB/RGBA 格式在 GLES3 中不存在。
        case GL_R3_G3_B2:
        case GL_RGB4:
        case GL_RGB5:
        case GL_RGB10:
            *internalformat = GL_RGB8;
            break;
        case GL_RGBA2:
            *internalformat = GL_RGBA8;
            break;
    }

    // GLES 3.2 format table
    switch (*internalformat) {
        // Unsized formats. In this case we always prefer the "byte" versions of them (meaning 32bit/24bit color)
        case GL_RGB: *format=GL_RGB; *type = GL_UNSIGNED_BYTE; break;
        case GL_RGBA: *format=GL_RGBA; *type = GL_UNSIGNED_BYTE; break;
        // Sized Formats
        case GL_R8: *format=GL_RED; *type=GL_UNSIGNED_BYTE; break;
        case GL_R8_SNORM: *format=GL_RED; *type=GL_BYTE; break;
        case GL_R16F: *format=GL_RED; *type=GL_HALF_FLOAT; break;
        case GL_R32F: *format=GL_RED; *type=GL_FLOAT; break;
        case GL_R8UI: *format=GL_RED_INTEGER; *type=GL_UNSIGNED_BYTE; break;
        case GL_R8I: *format=GL_RED_INTEGER; *type=GL_BYTE; break;
        case GL_R16UI: *format=GL_RED_INTEGER; *type=GL_UNSIGNED_SHORT; break;
        case GL_R16I: *format=GL_RED_INTEGER; *type=GL_SHORT; break;
        case GL_R32UI: *format=GL_RED_INTEGER; *type=GL_UNSIGNED_INT; break;
        case GL_R32I: *format=GL_RED_INTEGER; *type=GL_INT; break;
        case GL_RG8: *format=GL_RG; *type=GL_UNSIGNED_BYTE; break;
        case GL_RG8_SNORM: *format=GL_RG; *type=GL_BYTE; break;
        case GL_RG16F: *format=GL_RG; *type=GL_HALF_FLOAT; break;
        case GL_RG32F: *format=GL_RG; *type=GL_FLOAT; break;
        case GL_RG8UI: *format=GL_RG_INTEGER; *type=GL_UNSIGNED_BYTE; break;
        case GL_RG8I: *format=GL_RG_INTEGER; *type=GL_BYTE; break;
        case GL_RG16UI: *format=GL_RG_INTEGER; *type=GL_UNSIGNED_SHORT; break;
        case GL_RG16I: *format=GL_RG_INTEGER; *type=GL_SHORT; break;
        case GL_RG32UI: *format=GL_RG_INTEGER; *type=GL_UNSIGNED_INT; break;
        case GL_RG32I: *format=GL_RG_INTEGER; *type=GL_INT; break;
        case GL_RGB8: *format=GL_RGB; *type=GL_UNSIGNED_BYTE; break;
        case GL_SRGB8: *format=GL_RGB; *type=GL_UNSIGNED_BYTE; break;
        case GL_RGB565: *format=GL_RGB; *type=GL_UNSIGNED_BYTE; break;
        case GL_RGB8_SNORM: *format=GL_RGB; *type=GL_BYTE; break;
        case GL_R11F_G11F_B10F: *format=GL_RGB; *type=GL_FLOAT; break;
        case GL_RGB9_E5: *format=GL_RGB; *type=GL_UNSIGNED_INT_5_9_9_9_REV; break;
        case GL_RGB16F: *format=GL_RGB; *type=GL_HALF_FLOAT; break;
        case GL_RGB32F: *format=GL_RGB; *type=GL_FLOAT; break;
        case GL_RGB8UI: *format=GL_RGB_INTEGER; *type=GL_UNSIGNED_BYTE; break;
        case GL_RGB8I: *format=GL_RGB_INTEGER; *type=GL_BYTE; break;
        case GL_RGB16UI: *format=GL_RGB_INTEGER; *type=GL_UNSIGNED_SHORT; break;
        case GL_RGB16I: *format=GL_RGB_INTEGER; *type=GL_SHORT; break;
        case GL_RGB32UI: *format=GL_RGB_INTEGER; *type=GL_UNSIGNED_INT; break;
        case GL_RGB32I: *format=GL_RGB_INTEGER; *type=GL_INT; break;
        case GL_RGBA8: *format=GL_RGBA; *type=GL_UNSIGNED_BYTE; break;
        case GL_SRGB8_ALPHA8: *format=GL_RGBA; *type=GL_UNSIGNED_BYTE; break;
        case GL_RGBA8_SNORM: *format=GL_RGBA; *type=GL_BYTE; break;
        case GL_RGB5_A1: *format=GL_RGBA; *type=GL_UNSIGNED_BYTE; break;
        case GL_RGBA4: *format=GL_RGBA; *type=GL_UNSIGNED_BYTE; break;
        case GL_RGB10_A2: *format=GL_RGBA; *type=GL_UNSIGNED_INT_2_10_10_10_REV; break;
        case GL_RGBA16F: *format=GL_RGBA; *type=GL_HALF_FLOAT; break;
        case GL_RGBA32F: *format=GL_RGBA; *type=GL_FLOAT; break;
        case GL_RGBA8UI: *format=GL_RGBA_INTEGER; *type=GL_UNSIGNED_BYTE; break;
        case GL_RGBA8I: *format=GL_RGBA_INTEGER; *type=GL_BYTE; break;
        case GL_RGB10_A2UI: *format=GL_RGBA_INTEGER; *type=GL_UNSIGNED_INT_2_10_10_10_REV; break;
        case GL_RGBA16UI: *format=GL_RGBA_INTEGER; *type=GL_UNSIGNED_SHORT; break;
        case GL_RGBA16I: *format=GL_RGBA_INTEGER; *type=GL_SHORT; break;
        case GL_RGBA32I: *format=GL_RGBA_INTEGER; *type=GL_INT; break;
        case GL_RGBA32UI: *format=GL_RGBA_INTEGER; *type=GL_UNSIGNED_INT; break;
        // Sized depth formats
        case GL_DEPTH_COMPONENT16: *format = GL_DEPTH_COMPONENT; *type = GL_UNSIGNED_SHORT; break;
        case GL_DEPTH_COMPONENT24: *format = GL_DEPTH_COMPONENT; *type = GL_UNSIGNED_INT; break;
        case GL_DEPTH_COMPONENT32F: *format = GL_DEPTH_COMPONENT; *type = GL_FLOAT; break;
        case GL_DEPTH24_STENCIL8: *format = GL_DEPTH_STENCIL; *type = GL_UNSIGNED_INT_24_8; break;
        case GL_DEPTH32F_STENCIL8: *format = GL_DEPTH_STENCIL; *type = GL_FLOAT_32_UNSIGNED_INT_24_8_REV; break;
        case GL_STENCIL_INDEX8: *format = GL_STENCIL_INDEX; *type = GL_UNSIGNED_BYTE; break;
        default:
#if LTW_ENABLE_PROBES
            LTW_ERROR_PRINTF("LTW: pick_format fallthrough: %x", *internalformat);
#endif
    }

}

static GLuint format_cache_hash(GLint internalformat, GLenum type, GLenum format) {
    GLuint hash = (GLuint)internalformat * 2654435761u;
    hash ^= (GLuint)type * 2246822519u;
    hash ^= (GLuint)format * 3266489917u;
    return hash % FORMAT_CACHE_SIZE;
}

INTERNAL void pick_internalformat(GLint *internalformat, GLenum* type, GLenum* format, GLvoid const** data) {
    if(*data == NULL) {
        if(current_context) {
            GLuint hash = format_cache_hash(*internalformat, *type, *format);
            format_cache_entry_t* cache = &current_context->format_cache[hash];
            if(cache->valid &&
               cache->in_internalformat == *internalformat &&
               cache->in_type == *type &&
               cache->in_format == *format) {
                *internalformat = cache->internalformat;
                *type = cache->type;
                *format = cache->format;
                return;
            }
            GLint in_internalformat = *internalformat;
            GLenum in_type = *type;
            GLenum in_format = *format;
            pick_format(internalformat, type, format);
            cache->in_internalformat = in_internalformat;
            cache->in_type = in_type;
            cache->in_format = in_format;
            cache->internalformat = *internalformat;
            cache->type = *type;
            cache->format = *format;
            cache->valid = true;
        } else {
            pick_format(internalformat, type, format);
        }
        return;
    }

    // Compared to OpenGL ES, desktop OpenGL implicitly supports way more depth/RGB formats without explicit sizing.
    // This function converts appropriate unsized formats to sized ones according to the type.
    // data 非空时绝不能在未做 CPU 转换的情况下改写 type，否则驱动会按错误类型读取原始数据。
    bool unsupported = false;
    switch (*internalformat) {
        case GL_DEPTH_COMPONENT32:
            // Select the equivalent type (32f for float, 24 for int, 16 for short)
            if(*type == GL_FLOAT) {
                *internalformat = GL_DEPTH_COMPONENT32F;
            } else if(*type == GL_UNSIGNED_INT) {
                *internalformat = GL_DEPTH_COMPONENT24;
            } else if(*type == GL_UNSIGNED_SHORT) {
                *internalformat = GL_DEPTH_COMPONENT16;
            } else {
                *internalformat = GL_DEPTH_COMPONENT24;
                unsupported = true;
            }
            break;
        case GL_DEPTH_COMPONENT:
            *internalformat = pick_depth_internalformat(*type, &unsupported);
            break;
        case GL_DEPTH_STENCIL:
            *internalformat = pick_depth_stencil_internalformat(*type, &unsupported);
            break;
        case GL_RED:
        // 桌面/GLES1.x 遗留单通道格式（GL_ALPHA/GL_LUMINANCE/GL_INTENSITY 及其
        // sized 变体）。swizzle_process_upload 已把上传 format 转成 GL_RED。
        case GL_ALPHA:
        case GL_ALPHA4:
        case GL_ALPHA8:
        case GL_ALPHA12:
        case GL_ALPHA16:
        case GL_LUMINANCE:
        case GL_LUMINANCE4:
        case GL_LUMINANCE8:
        case GL_LUMINANCE12:
        case GL_LUMINANCE16:
        case GL_INTENSITY:
        case GL_INTENSITY4:
        case GL_INTENSITY8:
        case GL_INTENSITY12:
        case GL_INTENSITY16:
            *internalformat = pick_red_internalformat(*type, &unsupported);
            break;
        case GL_RG:
        // 双通道遗留格式，上传 format 已转成 GL_RG。
        case GL_LUMINANCE_ALPHA:
        case GL_LUMINANCE4_ALPHA4:
        case GL_LUMINANCE6_ALPHA2:
        case GL_LUMINANCE8_ALPHA8:
        case GL_LUMINANCE12_ALPHA4:
        case GL_LUMINANCE12_ALPHA12:
        case GL_LUMINANCE16_ALPHA16:
            *internalformat = pick_rg_internalformat(*type, &unsupported);
            break;
        // 桌面遗留 sized RGB/RGBA 格式，GLES3 没有对应 normalized 16-bit 格式；
        // 常见 UNSIGNED_BYTE/FLOAT 数据按类型映射到 GLES3 支持的 sized 格式。
        case GL_R3_G3_B2:
        case GL_RGB4:
        case GL_RGB5:
        case GL_RGB10:
        case GL_RGB12:
        case GL_RGB16:
            *internalformat = pick_rgb_internalformat(*type, &unsupported);
            break;
        case GL_RGBA2:
        case GL_RGBA12:
        case GL_RGBA16:
            *internalformat = pick_rgba_internalformat(*type, &unsupported);
            break;
        // Desktop OpenGL specifies integer color formats with a regular format and
        // a sized internal format.
        // GLES is quirky, though, and requires you to explicitly specify that the format is an integer one.
        case GL_R8I:
        case GL_R8UI:
        case GL_R16I:
        case GL_R16UI:
        case GL_R32I:
        case GL_R32UI:
            *format = GL_RED_INTEGER;
            break;
        case GL_RG8I:
        case GL_RG8UI:
        case GL_RG16I:
        case GL_RG16UI:
        case GL_RG32I:
        case GL_RG32UI:
            *format = GL_RG_INTEGER;
            break;
        case GL_RGB8I:
        case GL_RGB8UI:
        case GL_RGB16I:
        case GL_RGB16UI:
        case GL_RGB32I:
        case GL_RGB32UI:
            *format = GL_RGB_INTEGER;
            break;
        case GL_RGBA8I:
        case GL_RGBA8UI:
        case GL_RGBA16I:
        case GL_RGBA16UI:
        case GL_RGBA32I:
        case GL_RGBA32UI:
            *format = GL_RGBA_INTEGER;
            break;
        default:
            break;
    }
    if(unsupported) {
#if LTW_ENABLE_PROBES
        static bool warned = false;
        if(!warned) {
            warned = true;
            LTW_ERROR_PRINTF("LTW: unsupported texture format conversion (internal=0x%x format=0x%x type=0x%x), passing through without type conversion",
                             (unsigned)*internalformat, (unsigned)*format, (unsigned)*type);
        }
#endif
    }
}
