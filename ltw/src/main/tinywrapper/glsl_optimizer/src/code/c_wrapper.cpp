//
// Created by serpentspirale on 17/06/23.
//

#include <cstring>
#include <pthread.h>
#include "c_wrapper.h"
#include "GlslConvert.h"

#ifndef LTW_ENABLE_PROBES
#define LTW_ENABLE_PROBES 0
#endif

// 优化器内部使用全局 Mesa/GlslConvert 状态，串行化编译避免多线程竞争。
static pthread_mutex_t ltw_optimize_mutex = PTHREAD_MUTEX_INITIALIZER;

GlslConvert::ShaderStage getStageForGlEnum(GLenum shader_type) {
    switch(shader_type) {
        case GL_VERTEX_SHADER: return GlslConvert::MESA_SHADER_VERTEX;
        case GL_FRAGMENT_SHADER: return GlslConvert::MESA_SHADER_FRAGMENT;
        case GL_COMPUTE_SHADER: return GlslConvert::MESA_SHADER_COMPUTE;
        case GL_GEOMETRY_SHADER: return GlslConvert::MESA_SHADER_GEOMETRY;
        case GL_TESS_CONTROL_SHADER: return GlslConvert::MESA_SHADER_TESS_CTRL;
        case GL_TESS_EVALUATION_SHADER: return GlslConvert::MESA_SHADER_TESS_EVAL;
        default: return GlslConvert::MESA_SHADER_NONE;
    }
}

#ifdef __cplusplus
extern "C" {
#endif

GlslConvert::OptimizationStruct optimizationStruct {}; // Default struct with everything enabled



__attribute((visibility("default"))) char *optimize_shader(char *source, GLenum type, int vGLSLVersion, int vTargetGLSLVersion) {
    char *optimized_shader = nullptr;
    pthread_mutex_lock(&ltw_optimize_mutex);
    GlslConvert& converter = GlslConvert::Instance();
    GlslConvert::ShaderStage stage = getStageForGlEnum(type);
    if(stage == GlslConvert::MESA_SHADER_NONE) {
#if LTW_ENABLE_PROBES
        printf("Unknown shader type %x\n", type);
#endif
    } else {
        optimized_shader = converter.Optimize(
                source,
                stage,
                GlslConvert::API_OPENGL_COMPAT,
                GlslConvert::LANGUAGE_TARGET_GLSL,
                vGLSLVersion,
                vTargetGLSLVersion,
                true,
                optimizationStruct
                );
        if(converter.Failed()) {
#if LTW_ENABLE_PROBES
            printf("Shader conversion failed!\n%s\n", converter.GetLog().c_str());
#endif
            optimized_shader = nullptr;
        }
    }
    pthread_mutex_unlock(&ltw_optimize_mutex);
    return optimized_shader;
}

#ifdef __cplusplus
}
#endif