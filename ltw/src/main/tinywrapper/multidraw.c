/**
 * Created by: artDev
 * Copyright (c) 2025 artDev, SerpentSpirale, CADIndie.
 * For use under LGPL-3.0
 */

/**
 * 文件功能：glMultiDrawArrays/glMultiDrawElements 兼容实现。
 *
 * 过滤空绘制调用，逐个分发到主绘制入口（含显示列表录制、QUADS 展开、
 * 固定管线接管），避免把多绘制直接丢给 GLES（GLES 无对应入口）。
 */
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <proc.h>
#include <egl.h>
#include "GL/gl.h"
#include "basevertex.h"
#include "debug.h"
#include "fixed_pipeline.h"

void glMultiDrawArrays( GLenum mode, GLint *first, GLsizei *count, GLsizei primcount )
{
    if(!current_context || primcount <= 0) return;
    if(!first || !count) return;

    for (GLsizei i = 0; i < primcount; i++) {
        if (count[i] > 0) {
            // 走主 glDrawArrays：保留 DL 录制、QUADS 展开与固定管线接管。
            glDrawArrays(mode, first[i], count[i]);
        }
    }
}

void glMultiDrawElements( GLenum mode, GLsizei *count, GLenum type, const void * const *indices, GLsizei primcount )
{
    if(!current_context || primcount <= 0) return;
    if(!count || !indices) return;
    // 先冲刷挂起的即时模式批次，避免在改写 COPY_WRITE/EAB 绑定后才插入旧批次。
    fp_flush_immediate_batch();

    GLint typebytes = type_bytes(type);
    if(typebytes <= 0) {
        LTW_ERROR_PRINTF("LTW: unsupported type for multidraw");
        return;
    }

    GLint elementbuffer = 0;
    current_context->fast_gl.glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &elementbuffer);

    // 第一遍：校验每个子绘制并计算总元素数（用 size_t 防溢出）。
    size_t total = 0;
    for (GLsizei i = 0; i < primcount; i++) {
        if (count[i] < 0) {
            LTW_ERROR_PRINTF("LTW: negative count in multidraw at %d", (int)i);
            return;
        }
        if (count[i] == 0) continue;
        if (elementbuffer == 0 && !indices[i]) {
            LTW_ERROR_PRINTF("LTW: NULL indices pointer in multidraw at %d", (int)i);
            return;
        }
        if ((size_t)count[i] > (size_t)INT_MAX - total) {
            LTW_ERROR_PRINTF("LTW: multidraw size overflow");
            return;
        }
        total += (size_t)count[i];
    }
    if (total == 0) return;

    const size_t max_buffer_size = 16u * 1024u * 1024u;
    if (total > max_buffer_size / (size_t)typebytes) {
        LTW_ERROR_PRINTF("LTW: multidraw buffer size too large");
        return;
    }
    size_t needed_size = total * (size_t)typebytes;

    // 保存调用方 COPY_WRITE 绑定，所有路径结束时无条件恢复。
    GLint old_copy_write = 0;
    current_context->fast_gl.glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &old_copy_write);
    current_context->fast_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, current_context->multidraw_element_buffer);

    // 环形缓冲区逻辑：检查是否需要扩容
    if(needed_size > (size_t)current_context->multidraw_buffer_size) {
        // 扩容到2倍或足够大小，但不超过 16MB
        size_t new_size = needed_size * 2;
        if(new_size > max_buffer_size) new_size = needed_size;
        current_context->fast_gl.glBufferData(GL_COPY_WRITE_BUFFER, (GLsizeiptr)new_size, NULL, GL_STREAM_DRAW);
        current_context->multidraw_buffer_size = (GLsizei)new_size;
        // 重置环形缓冲区
        current_context->multidraw_ring_head = 0;
        current_context->multidraw_ring_tail = 0;
        current_context->multidraw_ring_wrapped = false;
    } else {
        // 检查环形缓冲区是否有足够空间
        size_t available_space;
        if(!current_context->multidraw_ring_wrapped) {
            available_space = (size_t)current_context->multidraw_buffer_size -
                              current_context->multidraw_ring_head;
        } else {
            available_space = current_context->multidraw_ring_tail >
                                      current_context->multidraw_ring_head
                                  ? current_context->multidraw_ring_tail -
                                        current_context->multidraw_ring_head
                                  : 0;
        }

        if(needed_size > available_space) {
            // 空间不足，重置到缓冲区开头
            current_context->multidraw_ring_head = 0;
            current_context->multidraw_ring_wrapped = false;
        }
    }

    // 计算写入偏移量
    size_t write_offset = current_context->multidraw_ring_head;

    // 优化：根据数据源选择最佳填充策略
    if(elementbuffer != 0) {
        // 使用 glCopyBufferSubData 进行批量复制（GPU间传输，更快）
        size_t offset = 0;
        for (GLsizei i = 0; i < primcount; i++) {
            GLsizei icount = count[i];
            if(icount <= 0) continue;
            size_t ibytes = (size_t)icount * (size_t)typebytes;
            current_context->fast_gl.glCopyBufferSubData(GL_ELEMENT_ARRAY_BUFFER,
                                                         GL_COPY_WRITE_BUFFER,
                                                         (GLintptr)indices[i],
                                                         (GLintptr)(write_offset + offset),
                                                         (GLsizeiptr)ibytes);
            offset += ibytes;
        }
    } else {
        // CPU数据：使用 glBufferSubData（一次性分配后批量填充）
        size_t offset = 0;
        for (GLsizei i = 0; i < primcount; i++) {
            GLsizei icount = count[i];
            if(icount <= 0) continue;
            size_t ibytes = (size_t)icount * (size_t)typebytes;
            current_context->fast_gl.glBufferSubData(GL_COPY_WRITE_BUFFER,
                                                     (GLintptr)(write_offset + offset),
                                                     (GLsizeiptr)ibytes,
                                                     indices[i]);
            offset += ibytes;
        }
    }

    // 更新环形缓冲区头部
    current_context->multidraw_ring_head += needed_size;
    if(current_context->multidraw_ring_head >= (size_t)current_context->multidraw_buffer_size) {
        current_context->multidraw_ring_head = 0;
        current_context->multidraw_ring_wrapped = true;
    }
    if(!current_context->multidraw_ring_wrapped) {
        current_context->multidraw_ring_tail = current_context->multidraw_ring_head;
    }

    // 绑定并走主 glDrawElements（QUADS/固定管线/DL 均走统一路径）
    current_context->fast_gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, current_context->multidraw_element_buffer);
    glDrawElements(mode, (GLsizei)total, type, (const void*)write_offset);

    // 恢复原始绑定（原值为 0 时也必须恢复，避免内部 EAB 泄漏）
    current_context->fast_gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)elementbuffer);
    current_context->fast_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, (GLuint)old_copy_write);
}
