/**
 * Created by: artDev
 * Copyright (c) 2025 artDev, SerpentSpirale, CADIndie.
 * For use under LGPL-3.0
 * 拦截入口:override → host → stub 的三级查找,整个链路起点
 */

/**
 * 文件功能：GL 函数解析与劫持核心。
 *
 * 实现 eglGetProcAddress / glXGetProcAddress：把游戏的 gl* 请求分发到
 * LTW 覆写实现（es3_overrides.h 注册表）、stub_* 空实现或宿主机 EGL；
 * 启动时加载宿主机 EGL 并填充 es3_functions 函数表。
 */
#include <EGL/egl.h>
#include <GLES3/gl31.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <android/log.h>
#include <string.h>
#include "proc.h"
#include "egl.h"
#include "libraryinternal.h"
#include "debug.h"
#define GL_GLEXT_PROTOTYPES
#include "GL/gl.h"
#include "GL/glext.h"

INTERNAL eglMustCastToProperFunctionPointerType (*host_eglGetProcAddress)(const char *procname);
INTERNAL es3_functions_t es3_functions;

static void error_sysegl() {
    __android_log_print(ANDROID_LOG_ERROR, "LTWInit", "Failed to load system EGL: %s", dlerror());
    abort();
}

static void error_init(const char* functionName) {
    __android_log_print(ANDROID_LOG_ERROR, "LTWInit", "Failed to load function \"%s\"", functionName);
    abort();
}

static void init_es3_proc() {
#define GLESFUNC(name, type) es3_functions.name = (type)host_eglGetProcAddress(#name); if(es3_functions.name == NULL) error_init(#name);
#include "es3_functions.h"
#undef GLESFUNC
#define GLESFUNC(name, type) es3_functions.name = (type)host_eglGetProcAddress(#name);
#include "es3_extended.h"
#undef GLESFUNC
}

//用于初始化 EGL（嵌入式图形库），它尝试加载指定的 EGL 库，如果加载失败，则回退到默认的 libEGL.so
__attribute__((constructor, used)) void proc_init(){
    const char* systemEglPath = "libEGL.so";
    const char* eglPath = getenv("LIBGL_EGL") != NULL ? getenv("LIBGL_EGL") : systemEglPath;
    int flags = RTLD_LAZY | RTLD_LOCAL;
    void* eglHandle = dlopen(eglPath, flags);
    if(eglHandle == NULL){
        printf("LTWInit: failed loading custom libEGL, using default\n");
        eglHandle = dlopen(systemEglPath, flags);
        if(eglHandle == NULL)
            error_sysegl();
    }
    host_eglGetProcAddress = dlsym(eglHandle, "eglGetProcAddress");
    if(host_eglGetProcAddress == NULL) error_sysegl();
    init_egl();
    init_es3_proc();
}

// 供 LWJGL 的符号解析器找到，把请求交给当前模块的 eglGetProcAddress
__attribute__((used)) eglMustCastToProperFunctionPointerType glXGetProcAddress(const char *procname) {
    return eglGetProcAddress(procname);
}

#if LTW_ENABLE_PROBES
// 探针构建下记录被 stub 兜底的未实现入口（每个名字只记一次），
// 避免未实现功能在正常构建中静默吞掉且无迹可查。
static void ltw_stub_trace(const char* procname) {
    static char* seen[256];
    static int seen_count = 0;
    for(int i = 0; i < seen_count; i++) {
        if(strcmp(seen[i], procname) == 0) return;
    }
    if(seen_count < 256) seen[seen_count++] = strdup(procname);
    LTW_ERROR_PRINTF("[STUB] unresolved GL entry: %s", procname);
}
#endif

// 用于生成一个以 "stub_" 前缀开头的函数名，并通过 dlsym 查找对应的函数指针
static eglMustCastToProperFunctionPointerType resolve_stub(const char* procname) {
    if(!procname) return NULL;
    size_t procnamelen = strlen(procname);
    if(procnamelen > (size_t)-1 - 6) return NULL;
    // 前缀 "stub_" 共 5 字节，加上函数名和结尾 NUL 共 procnamelen + 6 字节。
    size_t stublen = procnamelen + 5;
    // GL function names are typically < 50 chars; use heap allocation to avoid VLA stack overflow
    char* stub_procname = malloc(stublen + 1);
    if(!stub_procname) return NULL;
    memcpy(stub_procname, "stub_", 5);
    memcpy(stub_procname + 5, procname, procnamelen);
    stub_procname[stublen] = '\0';
    eglMustCastToProperFunctionPointerType func = dlsym(NULL, stub_procname);
    free(stub_procname);
#if LTW_ENABLE_PROBES
    if(func) ltw_stub_trace(procname);
#endif
    return func;
}

eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname) {
    // EGL functions that we implement.
    // All of the other platform EGL functions will be redirected into Android's default EGL implementation.
    if(!strncmp(procname, "egl", 3)) {
        if(!strcmp("eglCreateContext", procname)) return (eglMustCastToProperFunctionPointerType) eglCreateContext;
        if(!strcmp("eglDestroyContext", procname)) return (eglMustCastToProperFunctionPointerType) eglDestroyContext;
        if(!strcmp("eglMakeCurrent", procname)) return (eglMustCastToProperFunctionPointerType) eglMakeCurrent;
        if(!strcmp("eglSwapBuffers", procname)) return (eglMustCastToProperFunctionPointerType) eglSwapBuffers;
    }
    // If the function doesn't start with "gl", don't even bother, pass through immediately.
    if(strncmp(procname, "gl", 2) != 0) goto fallback;
#define GLESOVERRIDE(name)                                        \
    if(!strcmp(procname, #name)) {                                \
        return (eglMustCastToProperFunctionPointerType) name;     \
    }
#include "es3_overrides.h"
#undef GLESOVERRIDE
    eglMustCastToProperFunctionPointerType function;
fallback:
    function = host_eglGetProcAddress(procname);
    if(function == NULL) function = resolve_stub(procname);
    if(function == NULL) {
        // 老代码/驱动探针会请求 ARB/EXT 后缀的入口名（如 glActiveTextureARB、
        // glGenTexturesEXT 等），GLES 驱动不导出这些别名；同一函数有现代名字，
        // 去掉后缀再解析一次。
        size_t len = strlen(procname);
        if(len > 3 && procname[len-3] == 'A' && procname[len-2] == 'R' && procname[len-1] == 'B') {
            char base[160];
            if(len - 3 < sizeof(base)) {
                memcpy(base, procname, len - 3);
                base[len - 3] = '\0';
                function = eglGetProcAddress(base);
            }
        } else if(len > 3 && procname[len-3] == 'E' && procname[len-2] == 'X' && procname[len-1] == 'T') {
            char base[160];
            if(len - 3 < sizeof(base)) {
                memcpy(base, procname, len - 3);
                base[len - 3] = '\0';
                function = eglGetProcAddress(base);
            }
        }
    }
    return function;
}
