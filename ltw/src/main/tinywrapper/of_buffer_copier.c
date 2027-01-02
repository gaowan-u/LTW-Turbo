/**
 * Created by: artDev
 * Copyright (c) 2025 artDev, SerpentSpirale, CADIndie.
 * For use under LGPL-3.0
 */

/**
 * 文件功能：帧缓冲拷贝器与纹理上传兼容。
 *
 * 通过临时 FBO + glBlitFramebuffer 实现 glGetTexImage 与深度纹理读回；
 * 并在 glTexSubImage2D 中处理 GL_BGRA + UNSIGNED_INT_8_8_8_8_REV 的
 * CPU 字节交换（绕开驱动 swizzle 异常）。
 */
#include "proc.h"
#include "egl.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "swizzle.h"
#include "debug.h"
#include "ltw_config.h"
#include "fixed_pipeline.h"
#include "ltw_config.h"

void buffer_copier_init(context_t* context) {
    framebuffer_copier_t* copier = &context->framebuffer_copier;
    while(es3_functions.glGetError() != 0) {}
    es3_functions.glGenTextures(1, &copier->temp_texture);
    es3_functions.glGenFramebuffers(1, &copier->tempfb);
    es3_functions.glGenFramebuffers(1, &copier->destfb);
    es3_functions.glBindTexture(GL_TEXTURE_2D, copier->temp_texture);
    es3_functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    es3_functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    es3_functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    es3_functions.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    GLenum error = es3_functions.glGetError();
    if(error != 0) {
        LTW_ERROR_PRINTF("LTW: error while initializing buffer-copier: %x", error);
        return;
    }
    copier->ready = true;
}

static void buffer_copier_store(GLint x, GLint y, GLsizei w, GLsizei h) {
    framebuffer_copier_t* copier = &current_context->framebuffer_copier;
    if(!copier->ready) return;
    GLint current_texbind;
    es3_functions.glGetIntegerv(GL_TEXTURE_BINDING_2D, &current_texbind);
    es3_functions.glBindTexture(GL_TEXTURE_2D, copier->temp_texture);
    es3_functions.glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, w, h, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
    es3_functions.glBindTexture(GL_TEXTURE_2D, current_texbind);
    es3_functions.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, copier->tempfb);
    es3_functions.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, copier->temp_texture, 0);
    es3_functions.glBlitFramebuffer(x, y, x+w, y+h, 0, 0, w, h, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    es3_functions.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, current_context->draw_framebuffer);
}

static void buffer_copier_release(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h) {
    framebuffer_copier_t* copier = &current_context->framebuffer_copier;
    if(!copier->ready) return;
    GLint current_texbind;
    GLenum target_query = get_textarget_query_param(target);
    if(target_query == GL_NONE) return;
    es3_functions.glGetIntegerv(target_query, &current_texbind);
    es3_functions.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, copier->destfb);
    es3_functions.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    es3_functions.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    es3_functions.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
    es3_functions.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    es3_functions.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
    es3_functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, copier->tempfb);
    es3_functions.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, target, current_texbind, level);
    es3_functions.glBlitFramebuffer(0, 0, w, h, x, y, x+w, y+h, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    es3_functions.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, current_context->draw_framebuffer);
    es3_functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, current_context->read_framebuffer);
}

// 计算 4 字节/像素上传或读回的字节数，拒绝非正尺寸与乘法溢出。
static bool bgra_rev_byte_count(GLsizei w, GLsizei h, size_t* out_bytes) {
    if(!out_bytes || w <= 0 || h <= 0) return false;
    size_t uw = (size_t)w;
    size_t uh = (size_t)h;
    if(uw > SIZE_MAX / 4 || uh > (SIZE_MAX / 4) / uw) return false;
    *out_bytes = uw * uh * 4;
    return true;
}

// MathCode: 把 GLES 的 RGBA/UNSIGNED_BYTE 读回结果转换成 MC 截图用的
// BGRA+UNSIGNED_INT_8_8_8_8_REV 内存布局（即 Java ARGB 整数）。
static bool bgra_rev_readback(GLint x, GLint y, GLsizei w, GLsizei h, void* data) {
    if(!current_context || !data) return false;
    size_t bytes = 0;
    if(!bgra_rev_byte_count(w, h, &bytes)) {
        LTW_ERROR_PRINTF("LTW: BGRA+REV readback invalid size (w=%d h=%d)", w, h);
        return false;
    }
    // 先清零，驱动读回失败时不会把未初始化堆内容复制给调用方。
    unsigned char* tmp = (unsigned char*)calloc(1, bytes);
    if(!tmp) {
        LTW_ERROR_PRINTF("LTW: BGRA+REV readback malloc failed");
        return false;
    }
    es3_functions.glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
    GLenum read_err = es3_functions.glGetError();
    if(read_err != GL_NO_ERROR) {
        LTW_ERROR_PRINTF("LTW: BGRA+REV glReadPixels err 0x%x (w=%d h=%d)", read_err, w, h);
    }
    unsigned char* out = (unsigned char*)data;
    size_t pixel_count = bytes / 4;
    for(size_t i = 0; i < pixel_count; ++i) {
        out[i * 4 + 0] = tmp[i * 4 + 2];
        out[i * 4 + 1] = tmp[i * 4 + 1];
        out[i * 4 + 2] = tmp[i * 4 + 0];
        out[i * 4 + 3] = tmp[i * 4 + 3];
    }
    free(tmp);
    return true;
}

void glGetTexImage( 	GLenum target,
                       GLint level,
                       GLenum format,
                       GLenum type,
                       void * pixels) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    if(!current_context->es31) goto unsupported_esver;
    // MathCode: MC 1.12 的截图/世界缩略图读回固定用
    // GL_BGRA + GL_UNSIGNED_INT_8_8_8_8_REV（32993/33639），GLES 没有该组合，
    // 需要 CPU 转换；其余原白名单组合保持直通。
    bool bgra_rev = (format == GL_BGRA_EXT && type == 0x8367);  // GL_UNSIGNED_INT_8_8_8_8_REV
    bool rgba_direct = ((format == GL_RGBA || format == GL_RGBA_INTEGER) &&
                        (type == GL_UNSIGNED_BYTE || type == GL_UNSIGNED_INT ||
                         type == GL_INT || type == GL_FLOAT));
    if(!bgra_rev && !rgba_direct) goto unsupported;
    framebuffer_copier_t* copier = &current_context->framebuffer_copier;
    GLenum texture_query = get_textarget_query_param(target);
    if(texture_query == GL_NONE) {
        LTW_ERROR_PRINTF("LTW: glGetTexImage unsupported target 0x%x", target);
        return;
    }
    GLint texture = 0;
    es3_functions.glGetIntegerv(texture_query, &texture);
    GLint old_read_fb = 0;
    es3_functions.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &old_read_fb);
    es3_functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, copier->tempfb);
    // MathCode: tempfb 同时被深度拷贝路径（buffer_copier_store/release）复用，
    // 可能残留尺寸不匹配的深度/模板附件；先清空旧附件再挂颜色纹理，否则
    // FBO 不完整，glReadPixels 失败 → 截图/世界缩略图全黑。
    es3_functions.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    es3_functions.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    es3_functions.glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
    es3_functions.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    es3_functions.glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
    es3_functions.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, texture, level);
    GLint w = 0, h = 0;
    if(texture != 0) {
        es3_functions.glGetTexLevelParameteriv(target, level, GL_TEXTURE_WIDTH, &w);
        es3_functions.glGetTexLevelParameteriv(target, level, GL_TEXTURE_HEIGHT, &h);
        GLenum query_err = es3_functions.glGetError();
        if(query_err != GL_NO_ERROR) {
            LTW_ERROR_PRINTF("LTW: glGetTexImage level query err 0x%x (tex=%u)", query_err, texture);
        }
    } else {
        // MathCode: 当前没绑纹理时 glGetTexLevelParameteriv 可能产生
        // GL_INVALID_OPERATION（MC 帧末 “Post render” 的 1282）。
        // 用视口尺寸兜底，避免在纹理查询上留 GL 错误。
        GLint vp[4] = {0, 0, 0, 0};
        es3_functions.glGetIntegerv(GL_VIEWPORT, vp);
        w = vp[2];
        h = vp[3];
    }
    if(es3_functions.glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        LTW_ERROR_PRINTF("LTW: glGetTexImage temp FBO incomplete (w=%d h=%d target=%x tex=%u)",
                         w, h, target, texture);
        // MathCode: 兜底路径——截图时当前读帧缓冲通常仍是主 FBO，
        // 直接对它 glReadPixels，不再依赖临时 FBO 是否完整。
        es3_functions.glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, 0);
        if(old_read_fb != 0 && pixels && bgra_rev) {
            es3_functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, old_read_fb);
            if(es3_functions.glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                bgra_rev_readback(0, 0, w, h, pixels);
                return;
            }
        }
        es3_functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, old_read_fb);
        return;
    }
    if(!pixels) {
        LTW_ERROR_PRINTF("LTW: glGetTexImage called with NULL pixels");
        es3_functions.glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, 0);
        es3_functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, old_read_fb);
        return;
    }
    if(w <= 0 || h <= 0) {
        LTW_ERROR_PRINTF("LTW: glGetTexImage invalid dimensions (w=%d h=%d target=0x%x tex=%u)",
                         w, h, target, texture);
        es3_functions.glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, 0);
        es3_functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, old_read_fb);
        return;
    }
    if(bgra_rev) {
        bgra_rev_readback(0, 0, w, h, pixels);
    } else {
        es3_functions.glReadPixels(0, 0, w, h, format, type, pixels);
    }
    es3_functions.glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, 0);
    es3_functions.glBindFramebuffer(GL_READ_FRAMEBUFFER, old_read_fb);
    return;
    unsupported_esver:
    LTW_ERROR_PRINTF("LTW: glGetTexImage only supported on OpenGL ES 3.1");
    return;
    unsupported:
    LTW_ERROR_PRINTF("LTW: unsupported parameters for glGetTexImage");
}

void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLvoid * data) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    if(format == GL_DEPTH_COMPONENT) {
        framebuffer_copier_t* copier = &current_context->framebuffer_copier;
        if(width <= 0 || height <= 0 || !data) {
            copier->depthData = NULL;
            copier->depthWidth = 0;
            copier->depthHeight = 0;
            return;
        }
        copier->depthData = data;
        copier->depthWidth = width;
        copier->depthHeight = height;
        buffer_copier_store(x, y, width, height);
        return;
    }
    // MathCode: MC 截图/世界缩略图在“不使用 FBO”的兼容路径下也会发
    // GL_BGRA + GL_UNSIGNED_INT_8_8_8_8_REV，GLES 不支持，这里同样做 CPU 转换。
    if(format == GL_BGRA_EXT && type == 0x8367) {
        bgra_rev_readback(x, y, width, height, data);
        return;
    }
    es3_functions.glReadPixels(x, y, width, height, format, type, data);
}

void glTexSubImage2D(GLenum target,
                     GLint level,
                     GLint xoffset,
                     GLint yoffset,
                     GLsizei width,
                     GLsizei height,
                     GLenum format,
                     GLenum type,
                     const void * data) {
    if(!current_context) return;
    fp_flush_immediate_batch();
#if LTW_ENABLE_PROBES
    // MathCode: 云黑闪诊断——lightmap 纹理（16x16 RGBA）每 tick 重传，
    // dump 首行亮度值验证 tick 上传内容是否异常。仅对 4 字节/像素格式读取，
    // 避免单通道/三通道上传时越界访问 p[1023]。
    bool trace_lm_format = (format == GL_RGBA || format == GL_BGRA_EXT) &&
                           (type == GL_UNSIGNED_BYTE || type == 0x8367);
    if(trace_lm_format && width == 16 && height == 16 && data &&
       ltw_config_get_bool("lightmapTrace", false)) {
        const unsigned char* p = (const unsigned char*)data;
        // 首像素(0,0)与末像素(15,15)（BGRA，每像素 4B；pixel15 = off60，
        // pixel255 = off1020）——用于确认满亮角 (15,15) 是否白。
        LTW_ERROR_PRINTF("[LMT] lmup x=%d y=%d fmt=0x%x px00=[%02x %02x %02x %02x] px15=[%02x %02x %02x %02x] px255=[%02x %02x %02x %02x]",
                         xoffset, yoffset, format,
                         p[0], p[1], p[2], p[3],
                         p[60], p[61], p[62], p[63],
                         p[1020], p[1021], p[1022], p[1023]);
    }
#endif
    // 检查是否为深度纹理，需要在 swizzle_process_upload 之前检查
    bool is_depth = (format == GL_DEPTH_COMPONENT);
    // MC 1.12 的字形/unicode 纹理用 GL_BGRA + GL_UNSIGNED_INT_8_8_8_8_REV
    // 上传。驱动侧 swizzle 补偿在这台设备上不可靠（查询/写入表现异常），
    // 这里直接在 CPU 上把每个像素的 B/R 字节交换成 RGBA，并把纹理 swizzle
    // 复位为默认值，彻底绕开驱动 swizzle。
    bool cpu_bgra_rev = false;
    void* converted_data = NULL;
    if(data != NULL && format == GL_BGRA_EXT && type == 0x8367) {
        size_t bytes = 0;
        if(bgra_rev_byte_count(width, height, &bytes)) {
            converted_data = malloc(bytes);
            if(converted_data) {
                memcpy(converted_data, data, bytes);
                unsigned char* p = (unsigned char*)converted_data;
                for(size_t i = 0; i < bytes; i += 4) {
                    unsigned char t = p[i];
                    p[i] = p[i + 2];
                    p[i + 2] = t;
                }
                format = GL_RGBA;
                type = GL_UNSIGNED_BYTE;
                cpu_bgra_rev = true;
                swizzle_reset_texture(target);
            } else {
                LTW_ERROR_PRINTF("LTW: BGRA upload conversion malloc failed (w=%d h=%d)", width, height);
            }
        } else {
            LTW_ERROR_PRINTF("LTW: BGRA upload invalid dimensions (w=%d h=%d)", width, height);
        }
    }
    if(!cpu_bgra_rev) {
        swizzle_process_upload(target, &format, &type);
    }
    if(is_depth) {
        framebuffer_copier_t* copier = &current_context->framebuffer_copier;
        if(width == copier->depthWidth && height == copier->depthHeight && copier->depthData == data) {
            buffer_copier_release(target, level, xoffset, yoffset, width, height);
            // 一次延迟深度拷贝只消费一次；清掉指针避免后续同地址/尺寸的
            // 无关上传误触发旧深度 blit。
            copier->depthData = NULL;
            copier->depthWidth = 0;
            copier->depthHeight = 0;
            free(converted_data);
            return;
        }
    }
    es3_functions.glTexSubImage2D(target, level, xoffset, yoffset, width, height, format, type,
                                  converted_data ? converted_data : data);
    free(converted_data);
}

void texture_blit_framebuffer(GLenum target,
                              GLint level,
                              GLint xoffset,
                              GLint yoffset,
                              GLint x,
                              GLint y,
                              GLsizei width,
                              GLsizei height,
                              bool depth) {
    framebuffer_copier_t* copier = &current_context->framebuffer_copier;
    if(!copier->ready) return;

    GLenum fb_attachment;
    GLbitfield fb_blit_bit;
    if(depth) {
        fb_attachment = GL_DEPTH_ATTACHMENT;
        fb_blit_bit = GL_DEPTH_BUFFER_BIT;
    }else {
        fb_attachment = GL_COLOR_ATTACHMENT0;
        fb_blit_bit = GL_COLOR_BUFFER_BIT;
    }

    GLint texture;
    es3_functions.glGetIntegerv(get_textarget_query_param(target), &texture);
    es3_functions.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, copier->destfb);
    // destfb 在颜色/深度路径间复用，先清掉旧附件再挂本次目标。
    es3_functions.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    es3_functions.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    es3_functions.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
    es3_functions.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    es3_functions.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
    es3_functions.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, fb_attachment, target, texture, level);
    es3_functions.glBlitFramebuffer(x, y, width+x, height+y, xoffset, yoffset, width+xoffset, height+yoffset, fb_blit_bit, GL_NEAREST);
    es3_functions.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, current_context->draw_framebuffer);
}

void glCopyTexSubImage2D(GLenum target,
                         GLint level,
                         GLint xoffset,
                         GLint yoffset,
                         GLint x,
                         GLint y,
                         GLsizei width,
                         GLsizei height) {
    if(!current_context) return;
    if(current_context->es31) {
        GLint depthtype = GL_NONE;
        es3_functions.glGetTexLevelParameteriv(target, level, GL_TEXTURE_DEPTH_TYPE, &depthtype);
        if(depthtype != GL_NONE) {
            texture_blit_framebuffer(target, level, xoffset, yoffset, x, y, width, height, true);
        }else {
            texture_blit_framebuffer(target, level, xoffset, yoffset, x, y, width, height, false);
        }
    } else {
        es3_functions.glGetError();
        es3_functions.glCopyTexSubImage2D(target, level, xoffset, yoffset, x, y, width, height);
        // The QCOM driver is a pathological liar and emits wrong GL errors. Abuse this to decide when we actually need to at least try copying depth.
        if(es3_functions.glGetError() == GL_INVALID_OPERATION) {
            texture_blit_framebuffer(target, level, xoffset, yoffset, x, y, width, height, true);
        }
    }

}
