/**
 * Created by: artDev
 * Copyright (c) 2025 artDev, SerpentSpirale, CADIndie.
 * For use under LGPL-3.0
 */

/**
 * 文件功能：帧缓冲对象（FBO）模拟。
 *
 * 维护虚拟 drawbuffer 列表（virt_drawbuffers）到物理 drawbuffer
 * （phys_drawbuffers）的映射，处理 glDrawBuffers/glFramebufferTexture*
 * 等桌面语义与 GLES 的差异，并缓存当前绑定 FBO 的状态。
 */
#include "proc.h"
#include "egl.h"
#include "mempool.h"
#include "debug.h"
#include "fixed_pipeline.h"
#include <string.h>

static framebuffer_t* get_framebuffer(GLenum target) {
    framebuffer_t* cached_fb = NULL;
    GLuint fb;
    switch (target) {
        case GL_FRAMEBUFFER:
        case GL_DRAW_FRAMEBUFFER:
            fb = current_context->draw_framebuffer;
            // 检查缓存是否有效
            if(current_context->cached_draw_framebuffer && 
               fb != 0) {  // framebuffer 0表示默认framebuffer，不缓存
                // 验证缓存的 framebuffer ID 是否仍然匹配
                // 通过检查 map 中是否存在该 framebuffer 来验证
                framebuffer_t* verify = unordered_map_get(current_context->framebuffer_map, (void*)fb);
                if(verify == current_context->cached_draw_framebuffer) {
                    return current_context->cached_draw_framebuffer;
                }
                // 缓存失效，清除并继续
                current_context->cached_draw_framebuffer = NULL;
            }
            break;
        case GL_READ_FRAMEBUFFER:
            fb = current_context->read_framebuffer;
            // 检查缓存是否有效
            if(current_context->cached_read_framebuffer && 
               fb != 0) {
                // 验证缓存的 framebuffer ID 是否仍然匹配
                framebuffer_t* verify = unordered_map_get(current_context->framebuffer_map, (void*)fb);
                if(verify == current_context->cached_read_framebuffer) {
                    return current_context->cached_read_framebuffer;
                }
                // 缓存失效，清除并继续
                current_context->cached_read_framebuffer = NULL;
            }
            break;
    }
    // 缓存未命中，从Map中查询
    framebuffer_t* fb_obj = unordered_map_get(current_context->framebuffer_map, (void*)fb);
    // 更新缓存（只缓存非0的framebuffer）
    switch (target) {
        case GL_FRAMEBUFFER:
        case GL_DRAW_FRAMEBUFFER:
            if(fb != 0) {
                current_context->cached_draw_framebuffer = fb_obj;
            } else {
                current_context->cached_draw_framebuffer = NULL;
            }
            break;
        case GL_READ_FRAMEBUFFER:
            if(fb != 0) {
                current_context->cached_read_framebuffer = fb_obj;
            } else {
                current_context->cached_read_framebuffer = NULL;
            }
            break;
    }
    return fb_obj;
}

static int get_attachment_idx(GLenum attachment) {
    if(attachment == GL_DEPTH_ATTACHMENT ||
        attachment == GL_STENCIL_ATTACHMENT ||
        attachment == GL_DEPTH_STENCIL_ATTACHMENT ||
        attachment == GL_NONE) return -1;
    GLuint idx = attachment - GL_COLOR_ATTACHMENT0;
    GLuint limit = (GLuint)current_context->max_drawbuffers;
    if(limit > MAX_FBTARGETS) limit = MAX_FBTARGETS;
    if(idx >= limit) return -1;
    return (int)idx;
}

static int framebuffer_slot_count(void) {
    int count = current_context ? current_context->max_drawbuffers : 1;
    if(count < 1) count = 1;
    if(count > MAX_DRAWBUFFERS) count = MAX_DRAWBUFFERS;
    return count;
}

static GLenum map_attachment(framebuffer_t* framebuffer, GLenum attachment) {
    for(GLsizei i = 0; i < framebuffer->nbuffers; i++) {
        if(framebuffer->virt_drawbuffers[i] == attachment) {
            return i + GL_COLOR_ATTACHMENT0;
        }
    }
    return GL_NONE;
}

static void attach_color_to_physical(GLenum target, framebuffer_t* framebuffer,
                                     int virt_index, GLenum phys_attachment) {
    switch (framebuffer->color_targets[virt_index]) {
        case GL_NONE:
            es3_functions.glFramebufferRenderbuffer(target, phys_attachment, GL_RENDERBUFFER, 0);
            break;
        case GL_RENDERBUFFER:
            es3_functions.glFramebufferRenderbuffer(target, phys_attachment, GL_RENDERBUFFER,
                                                     framebuffer->color_objects[virt_index]);
            break;
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER:
            es3_functions.glFramebufferTextureLayer(target, phys_attachment,
                                                    framebuffer->color_objects[virt_index],
                                                    framebuffer->color_levels[virt_index],
                                                    framebuffer->color_layers[virt_index]);
            break;
        default:
            es3_functions.glFramebufferTexture2D(target, phys_attachment,
                                                 framebuffer->color_targets[virt_index],
                                                 framebuffer->color_objects[virt_index],
                                                 framebuffer->color_levels[virt_index]);
            break;
    }
}

static void framebuffer_detach_color(framebuffer_t* framebuffer, int index) {
    framebuffer->color_targets[index] = GL_NONE;
    framebuffer->color_objects[index] = 0;
    framebuffer->color_levels[index] = 0;
    framebuffer->color_layers[index] = 0;
}

void rebind_framebuffer(GLenum target, framebuffer_t *framebuffer, GLenum virt_attachment) {
    int virt_index = get_attachment_idx(virt_attachment);
    if(virt_index < 0) return;
    // 必须按当前颜色附件状态重新下发；旧实现只比较虚拟槽位到物理槽位的映射，
    // 会吞掉同一附件的换纹理、解绑、renderbuffer/layer 变更。
    for(GLsizei i = 0; i < framebuffer->nbuffers; i++) {
        if(framebuffer->virt_drawbuffers[i] != virt_attachment) continue;
        attach_color_to_physical(target, framebuffer, virt_index, GL_COLOR_ATTACHMENT0 + i);
    }
}

void glClearBufferiv( 	GLenum buffer,
                         GLint drawBuffer,
                         const GLint * value) {
    fp_flush_immediate_batch();
    framebuffer_t *framebuffer = get_framebuffer(GL_DRAW_FRAMEBUFFER);
    if(framebuffer && buffer == GL_COLOR) {
        GLenum attachment = map_attachment(framebuffer, GL_COLOR_ATTACHMENT0 + drawBuffer);
        drawBuffer = attachment - GL_COLOR_ATTACHMENT0;
    }
    es3_functions.glClearBufferiv(buffer, drawBuffer, value);
}

void glClearBufferuiv( 	GLenum buffer,
                          GLint drawBuffer,
                          const GLuint * value) {
    fp_flush_immediate_batch();
    framebuffer_t *framebuffer = get_framebuffer(GL_DRAW_FRAMEBUFFER);
    if(framebuffer && buffer == GL_COLOR) {
        GLenum attachment = map_attachment(framebuffer, GL_COLOR_ATTACHMENT0 + drawBuffer);
        drawBuffer = attachment - GL_COLOR_ATTACHMENT0;
    }
    es3_functions.glClearBufferuiv(buffer, drawBuffer, value);
}

void glClearBufferfv( 	GLenum buffer,
                         GLint drawBuffer,
                         const GLfloat * value) {
    fp_flush_immediate_batch();
    framebuffer_t *framebuffer = get_framebuffer(GL_DRAW_FRAMEBUFFER);
    if(framebuffer && buffer == GL_COLOR) {
        GLenum attachment = map_attachment(framebuffer, GL_COLOR_ATTACHMENT0 + drawBuffer);
        drawBuffer = attachment - GL_COLOR_ATTACHMENT0;
    }
    es3_functions.glClearBufferfv(buffer, drawBuffer, value);
}

void glDrawBuffers(GLsizei n, const GLenum* buffers) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    int slot_count = framebuffer_slot_count();
    if(n < 0 || n > MAX_DRAWBUFFERS || n > slot_count || (n > 0 && !buffers)) {
        LTW_ERROR_PRINTF("LTW: invalid glDrawBuffers n=%d max=%d", n, slot_count);
        return;
    }
    framebuffer_t *framebuffer = get_framebuffer(GL_DRAW_FRAMEBUFFER);
    if(!framebuffer) {
        es3_functions.glDrawBuffers(n, buffers);
        return;
    }
    framebuffer->nbuffers = n;
    memset(framebuffer->virt_drawbuffers, 0, sizeof(framebuffer->virt_drawbuffers));
    if(n > 0) memcpy(framebuffer->virt_drawbuffers, buffers, (size_t)n * sizeof(GLenum));
    GLenum phys_drawbuffers[MAX_DRAWBUFFERS] = {GL_NONE};
    // 物理槽位映射可能因 drawbuffer 重排/缩小而变化，先清掉旧颜色附件，
    // 再按新映射重新挂接，避免旧槽位残留导致 FBO 误判完整。
    for(int i = 0; i < slot_count; i++) {
        es3_functions.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER,
                                                GL_COLOR_ATTACHMENT0 + i,
                                                GL_RENDERBUFFER, 0);
    }
    for(GLsizei i = 0; i < n; i++) {
        GLenum buffer = buffers[i];
        if(buffer == GL_NONE) {
            phys_drawbuffers[i] = GL_NONE;
            continue;
        }
        rebind_framebuffer(GL_DRAW_FRAMEBUFFER, framebuffer, buffer);
        phys_drawbuffers[i] = GL_COLOR_ATTACHMENT0 + i;
    }
    es3_functions.glDrawBuffers(n, phys_drawbuffers);
}

void glDrawBuffer(GLenum buffer) {
    glDrawBuffers(1, &buffer);
}

GLenum glCheckFramebufferStatus( 	GLenum target) {
    if(!current_context) return GL_FRAMEBUFFER_UNDEFINED;
    GLenum framebuffer_status = es3_functions.glCheckFramebufferStatus(target);
    if(framebuffer_status == GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT) {
        framebuffer_t *framebuffer = get_framebuffer(target);
        if(!framebuffer) return framebuffer_status;
        for(GLint i = 0; i < MAX_FBTARGETS; i++) {
            // At least one color target found, means we just optimized out all color targets on the physical device
            // This will come back to normal after a call to `glDrawBuffers` if only the secondary buffers are in use.
            if(framebuffer->color_targets[i] != GL_NONE &&
               framebuffer->color_objects[i] != 0) return GL_FRAMEBUFFER_COMPLETE;
        }
        return GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
    }
    return framebuffer_status;
}

void glFramebufferTexture2D( 	GLenum target,
                                GLenum attachment,
                                GLenum textarget,
                                GLuint texture,
                                GLint level) {
    if(!current_context) return;
    framebuffer_t *framebuffer = get_framebuffer(target);
    int attachment_idx = get_attachment_idx(attachment);
    if(!framebuffer || attachment_idx < 0) {
        es3_functions.glFramebufferTexture2D(target, attachment, textarget, texture, level);
        return;
    }
    if(texture == 0) {
        framebuffer_detach_color(framebuffer, attachment_idx);
    } else {
        framebuffer->color_targets[attachment_idx] = textarget;
        framebuffer->color_objects[attachment_idx] = texture;
        framebuffer->color_levels[attachment_idx] = level;
        framebuffer->color_layers[attachment_idx] = 0;
    }
    rebind_framebuffer(target, framebuffer, attachment);
}

void glFramebufferTextureLayer( 	GLenum target,
                                GLenum attachment,
                                GLuint texture,
                                GLint level, GLint layer) {
    if(!current_context) return;
    framebuffer_t *framebuffer = get_framebuffer(target);
    int attachment_idx = get_attachment_idx(attachment);
    if(!framebuffer || attachment_idx < 0) {
        es3_functions.glFramebufferTextureLayer(target, attachment, texture, level, layer);
        return;
    }
    if(texture == 0) {
        framebuffer_detach_color(framebuffer, attachment_idx);
    } else {
        // I know that this is not a real target, we just need something to put there for the if conditions
        framebuffer->color_targets[attachment_idx] = GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER;
        framebuffer->color_objects[attachment_idx] = texture;
        framebuffer->color_levels[attachment_idx] = level;
        framebuffer->color_layers[attachment_idx] = layer;
    }
    rebind_framebuffer(target, framebuffer, attachment);
}

void glFramebufferRenderbuffer( 	GLenum target,
                                   GLenum attachment,
                                   GLenum renderbuffertarget,
                                   GLuint renderbuffer) {
    if(!current_context) return;
    framebuffer_t *framebuffer = get_framebuffer(target);
    int attachment_idx = get_attachment_idx(attachment);
    if(!framebuffer || attachment_idx < 0) {
        es3_functions.glFramebufferRenderbuffer(target, attachment, renderbuffertarget, renderbuffer);
        return;
    }
    if(renderbuffer == 0) {
        framebuffer_detach_color(framebuffer, attachment_idx);
    } else {
        framebuffer->color_targets[attachment_idx] = renderbuffertarget;
        framebuffer->color_objects[attachment_idx] = renderbuffer;
        framebuffer->color_levels[attachment_idx] = 0;
        framebuffer->color_layers[attachment_idx] = 0;
    }
    rebind_framebuffer(target, framebuffer, attachment);
}


void glGetFramebufferAttachmentParameteriv(GLenum target,
                                           GLenum attachment,
                                           GLenum pname,
                                           GLint *params) {
    if(!current_context || !params) return;
    framebuffer_t *framebuffer = get_framebuffer(target);
    int attachment_idx = get_attachment_idx(attachment);
    if(!framebuffer || attachment_idx < 0) {
        es3_functions.glGetFramebufferAttachmentParameteriv(target, attachment, pname, params);
        return;
    }
    GLenum fb_target = framebuffer->color_targets[attachment_idx];
    switch (pname) {
        case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE:
            switch (fb_target) {
                case GL_NONE: *params = GL_NONE; break;
                case GL_RENDERBUFFER: *params = GL_RENDERBUFFER; break;
                default:
                    *params = GL_TEXTURE;
                    break;
            }
            break;
        case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME:
            if(fb_target == GL_NONE) { *params = 0; break; }
            *params = (GLint)framebuffer->color_objects[attachment_idx];
            break;
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL:
            if(fb_target == GL_NONE || fb_target == GL_RENDERBUFFER) { *params = 0; break; }
            *params = framebuffer->color_levels[attachment_idx];
            break;
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER:
            if(fb_target != GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER) { *params = 0; break; }
            *params = framebuffer->color_layers[attachment_idx];
            break;
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE:
            // Check if the cube map face is within the range of possible cube map face targets. Check GLES3/gl3.h to see why.
            if(fb_target < GL_TEXTURE_CUBE_MAP_POSITIVE_X || fb_target > GL_TEXTURE_CUBE_MAP_NEGATIVE_Z) { *params = 0; break; }
            // The doc does not spacify how this should be sent, so ill just send the enum
            *params = fb_target;
            break;
        case GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE:
        case GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE:
        case GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE:
        case GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE:
        case GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE:
        case GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING:
#if LTW_ENABLE_PROBES
            printf("LTW: parameter %x is not implemented yet\n", pname);
#endif
            *params = 0;
            break;
        default:
#if LTW_ENABLE_PROBES
            printf("LTW: parameter %x is not supported\n", pname);
#endif
            *params = 0;
            break;
    }
}

void glGenFramebuffers(GLsizei n, GLuint* framebuffers) {
    if(!current_context) return;
    es3_functions.glGenFramebuffers(n, framebuffers);
    framebuffer_t* fb;
    for(GLsizei i = 0; i < n; i++) {
        fb = mempool_alloc(current_context->framebuffer_pool);
        if(!fb) {
            LTW_ERROR_PRINTF("LTW: Failed to allocate framebuffer structure for framebuffer %u", framebuffers[i]);
            continue;
        }
        memset(fb, 0, sizeof(framebuffer_t));
        fb->nbuffers = 1;
        fb->virt_drawbuffers[0] = GL_COLOR_ATTACHMENT0;
        unordered_map_put(current_context->framebuffer_map, (void*)framebuffers[i], fb);
    }
}

void glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers) {
    if(!current_context) return;
    es3_functions.glDeleteFramebuffers(n, framebuffers);
    framebuffer_t* fb;
    for(GLsizei i = 0; i < n; i++) {
        fb = unordered_map_remove(current_context->framebuffer_map, (void*)framebuffers[i]);
        if(fb == NULL) continue;
        // 检查是否需要清除缓存
        if(current_context->cached_draw_framebuffer == fb) {
            current_context->cached_draw_framebuffer = NULL;
        }
        if(current_context->cached_read_framebuffer == fb) {
            current_context->cached_read_framebuffer = NULL;
        }
        mempool_free(current_context->framebuffer_pool, fb);
    }
}

void glBindFramebuffer(GLenum target, GLuint framebuffer) {
    if(!current_context) return;
    fp_flush_immediate_batch();
    es3_functions.glBindFramebuffer(target, framebuffer);
    switch (target) {
        case GL_FRAMEBUFFER:
            current_context->read_framebuffer = current_context->draw_framebuffer = framebuffer;
            // 清除缓存，下次访问时重新获取
            current_context->cached_draw_framebuffer = NULL;
            current_context->cached_read_framebuffer = NULL;
            break;
        case GL_READ_FRAMEBUFFER:
            current_context->read_framebuffer = framebuffer;
            // 清除缓存，下次访问时重新获取
            current_context->cached_read_framebuffer = NULL;
            break;
        case GL_DRAW_FRAMEBUFFER:
            current_context->draw_framebuffer = framebuffer;
            // 清除缓存，下次访问时重新获取
            current_context->cached_draw_framebuffer = NULL;
            break;
    }
}
