/**
 * Created by: artDev
 * Copyright (c) 2025 artDev, SerpentSpirale, CADIndie.
 * For use under LGPL-3.0
 */

/**
 * 文件功能：着色器翻译管线。
 *
 * 拦截 glShaderSource：拼接源码 → 双哈希查 LRU 缓存 → Mesa glsl_optimizer
 * 编译降级到 GLSL ES → gl_FragColor/gl_FragData 改写为显式输出；
 * 并完整提供 LWJGL2 时代的 ARB shader API（glShaderSourceARB 等）。
 */
#include "unordered_map/unordered_map.h"
#include "glsl_optimizer/src/code/c_wrapper.h"
#include <GLES3/gl3.h>
#include <string.h>
#include <time.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include "string_utils.h"
#include "egl.h"
#include "proc.h"
#include "debug.h"
#include "mempool.h"
#include "fixed_pipeline.h"

// GLES3 头文件不含固定管线矩阵枚举
#ifndef GL_MODELVIEW_MATRIX
#define GL_MODELVIEW_MATRIX 0x0BA6
#endif
#ifndef GL_PROJECTION_MATRIX
#define GL_PROJECTION_MATRIX 0x0BA7
#endif

#define SHADER_CACHE_SIZE 256
#if LTW_ENABLE_PROBES
#define SHADER_CACHE_STATS 1
#endif
#define SHADER_CACHE_MAX_MEMORY (32 * 1024 * 1024) // 32MB 最大内存限制

// 获取高精度时间戳（跨平台兼容）
static inline uint64_t get_timestamp() {
#if defined(__GNUC__) || defined(__clang__)
#if defined(__x86_64__) || defined(__i386__)
    unsigned int lo, hi;
    __asm__ __volatile__ ("rdtsc" : "=a" (lo), "=d" (hi));
    return ((uint64_t)hi << 32) | lo;
#elif defined(__aarch64__)
    uint64_t t;
    __asm__ __volatile__ ("mrs %0, cntvct_el0" : "=r" (t));
    return t;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
#endif
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
#endif
}

typedef struct {
    size_t source_hash;      // djb2, primary hash
    size_t source_hash2;     // FNV-1a 64, secondary hash: two hashes make collisions practically impossible
    GLenum shader_type;
    GLint shader_version;    // 优化器目标 GLSL 版本（跨 context 隔离）
    GLchar* optimized_source;
    size_t source_size;      // optimized source size, for memory accounting
    uint32_t access_count;   // LRU accounting
    uint64_t last_access;
} shader_cache_entry_t;

static shader_cache_entry_t shader_cache[SHADER_CACHE_SIZE] = {0};
static int shader_cache_count = 0;
// 开放寻址索引：shader 编译查找从线性扫描 256 项降为 O(1)；只在缓存写入时重建。
#define SHADER_CACHE_INDEX_SIZE (SHADER_CACHE_SIZE * 2)
static int shader_cache_index[SHADER_CACHE_INDEX_SIZE];
#ifdef SHADER_CACHE_STATS
static uint64_t cache_hits = 0;
static uint64_t cache_misses = 0;
#endif
static size_t cache_total_memory = 0;

static inline size_t hash_string(const char* str) {
    size_t hash = 5381;
    while (*str) {
        hash = ((hash << 5) + hash) + (unsigned char)*str++;
    }
    return hash;
}

static inline size_t hash_fnv1a(const char* str) {
    size_t hash = 1469598103934665603ULL;
    while (*str) {
        hash ^= (unsigned char)*str++;
        hash *= 1099511628211ULL;
    }
    return hash;
}

static inline unsigned shader_cache_bucket(size_t hash1, size_t hash2,
                                           GLenum shader_type, GLint shader_version) {
    uint64_t x = (uint64_t)hash1 ^ ((uint64_t)hash2 * 0x9e3779b97f4a7c15ULL);
    x ^= ((uint64_t)shader_type << 32) ^ (uint64_t)(uint32_t)shader_version;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (unsigned)x & (SHADER_CACHE_INDEX_SIZE - 1);
}

static void shader_cache_rebuild_index(void) {
    memset(shader_cache_index, 0, sizeof(shader_cache_index));
    for(int i = 0; i < shader_cache_count; i++) {
        shader_cache_entry_t* e = &shader_cache[i];
        if(!e->optimized_source) continue;
        unsigned idx = shader_cache_bucket(e->source_hash, e->source_hash2,
                                           e->shader_type, e->shader_version);
        while(shader_cache_index[idx] != 0) {
            idx = (idx + 1) & (SHADER_CACHE_INDEX_SIZE - 1);
        }
        shader_cache_index[idx] = i + 1;
    }
}

static GLchar* cache_lookup(size_t hash1, size_t hash2, GLenum shader_type, GLint shader_version) {
    if(shader_cache_count > 0) {
        unsigned idx = shader_cache_bucket(hash1, hash2, shader_type, shader_version);
        while(shader_cache_index[idx] != 0) {
            int slot = shader_cache_index[idx] - 1;
            if(slot < shader_cache_count) {
                shader_cache_entry_t* e = &shader_cache[slot];
                if(e->source_hash == hash1 && e->source_hash2 == hash2 &&
                   e->shader_type == shader_type && e->shader_version == shader_version &&
                   e->optimized_source != NULL) {
                    e->access_count++;
                    e->last_access = get_timestamp();
#ifdef SHADER_CACHE_STATS
                    cache_hits++;
#endif
                    return e->optimized_source;
                }
            }
            idx = (idx + 1) & (SHADER_CACHE_INDEX_SIZE - 1);
        }
    }
#ifdef SHADER_CACHE_STATS
    cache_misses++;
#endif
    return NULL;
}

static int cache_evict_slot(void) {
    int lru = 0;
    for (int i = 1; i < shader_cache_count; i++) {
        shader_cache_entry_t* a = &shader_cache[i];
        shader_cache_entry_t* b = &shader_cache[lru];
        if (a->access_count < b->access_count ||
            (a->access_count == b->access_count && a->last_access < b->last_access)) {
            lru = i;
        }
    }
    return lru;
}

static void cache_store(size_t hash1, size_t hash2, GLenum shader_type,
                        GLint shader_version, const GLchar* optimized_source) {
    if (optimized_source == NULL) return;
    size_t source_size = strlen(optimized_source) + 1;

    // Skip shaders too large to be worth caching
    if (source_size > SHADER_CACHE_MAX_MEMORY) {
        LTW_DEBUG_PRINTF("LTW: shader source too large for cache: %zu bytes", source_size);
        return;
    }

    // 先复制，strdup 失败时不能留下空槽或错误的计账。
    GLchar* copy = strdup(optimized_source);
    if (copy == NULL) return;

    // 真正执行总内存上限：按 LRU 驱逐直到能放下新条目。
    while (shader_cache_count > 0 &&
           (cache_total_memory > SHADER_CACHE_MAX_MEMORY ||
            source_size > SHADER_CACHE_MAX_MEMORY - cache_total_memory)) {
        int victim = cache_evict_slot();
        cache_total_memory -= shader_cache[victim].source_size;
        free(shader_cache[victim].optimized_source);
        shader_cache_count--;
        if (victim != shader_cache_count) {
            shader_cache[victim] = shader_cache[shader_cache_count];
        }
        memset(&shader_cache[shader_cache_count], 0, sizeof(shader_cache_entry_t));
    }

    int slot;
    if (shader_cache_count < SHADER_CACHE_SIZE) {
        slot = shader_cache_count++;
    } else {
        // Full: evict the least recently used entry
        slot = cache_evict_slot();
        cache_total_memory -= shader_cache[slot].source_size;
        free(shader_cache[slot].optimized_source);
    }

    shader_cache_entry_t* e = &shader_cache[slot];
    e->source_hash = hash1;
    e->source_hash2 = hash2;
    e->shader_type = shader_type;
    e->shader_version = shader_version;
    e->optimized_source = copy;
    e->source_size = source_size;
    e->access_count = 1;
    e->last_access = get_timestamp();
    cache_total_memory += source_size;
    shader_cache_rebuild_index();
}

#ifdef SHADER_CACHE_STATS
static void print_cache_stats(void) {
    if (cache_hits + cache_misses > 0) {
        float hit_rate = (float)cache_hits / (cache_hits + cache_misses) * 100.0f;
        LTW_DEBUG_PRINTF("Shader cache stats: hits=%" PRIu64 ", misses=%" PRIu64 ", hit_rate=%.2f%%, size=%d/%d, memory=%.2fMB/%.2fMB",
                        cache_hits, cache_misses, hit_rate, shader_cache_count, SHADER_CACHE_SIZE,
                        cache_total_memory / (1024.0f * 1024.0f), SHADER_CACHE_MAX_MEMORY / (1024.0f * 1024.0f));
    }
}
#endif

/*
 * ESSL 3.0 removed the built-in gl_FragColor / gl_FragData fragment outputs.
 * The Mesa-based optimizer downgrades desktop GLSL to ESSL but leaves those
 * identifiers untouched, which breaks fragment shaders written in the
 * GLSL 1.10/1.20 style (e.g. Minecraft <=1.16 post-processing shaders).
 * Rewrite them into explicit output variables with a single-pass scan.
 * Returns a newly allocated string, or NULL if no rewrite was needed.
 */
typedef struct {
    size_t off;      // offset of the match in the source
    uint8_t kind;    // 0: gl_FragColor, 1: gl_FragData[N]
    uint8_t slot;    // draw buffer index for gl_FragData
    size_t old_len;
} frag_match_t;

static inline bool is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

// 跳过空白与注释（// 和 /* */），返回下一个 token 起点。
static const GLchar* ltws_skip_ws_comments(const GLchar* p) {
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (p[0] == '/' && p[1] == '/') {
            p += 2;
            while (*p && *p != '\n') p++;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            const GLchar* end = strstr(p + 2, "*/");
            if (!end) return p + strlen(p);
            p = end + 2;
            continue;
        }
        return p;
    }
}

static bool frag_match_at(const GLchar* src, const GLchar* p, frag_match_t* out) {
    if (strncmp(p, "gl_FragColor", 12) == 0 && !is_ident_char(p[12])) {
        out->off = (size_t)(p - src);
        out->kind = 0;
        out->slot = 0;
        out->old_len = 12;
        return true;
    }
    if (strncmp(p, "gl_FragData", 11) == 0 && p[11] == '[') {
        const GLchar* q = p + 12;
        int slot = 0;
        int digits = 0;
        while (q[0] >= '0' && q[0] <= '9' && digits < 3) {
            slot = slot * 10 + (q[0] - '0');
            digits++;
            q++;
        }
        if (digits > 0 && q[0] == ']' && slot <= 255) {
            out->off = (size_t)(p - src);
            out->kind = 1;
            out->slot = (uint8_t)slot;
            out->old_len = (size_t)(q + 1 - p);
            return true;
        }
    }
    return false;
}

// Byte offset right after the leading #version/#extension/#... directive lines,
// skipping leading whitespace/comments before directives.
static int find_insert_point(const GLchar* src) {
    const GLchar* p = src;
    const GLchar* insert = NULL;
    for (;;) {
        const GLchar* q = ltws_skip_ws_comments(p);
        if (*q == '#') {
            const GLchar* eol = strchr(q, '\n');
            if (eol == NULL) {
                insert = q + strlen(q);
                break;
            }
            p = eol + 1;
            insert = p;
            continue;
        }
        break;
    }
    return insert ? (int)(insert - src) : 0;
}

static GLchar* rewrite_frag_outputs(const GLchar* src) {
    frag_match_t* matches = NULL;
    size_t n_matches = 0, match_cap = 0, n_color = 0;
    bool slot_used[256] = {0};

    const GLchar* p = src;
    while (*p) {
        if (p[0] == '/' && p[1] == '/') {
            const GLchar* eol = strchr(p, '\n');
            p = eol ? eol + 1 : p + strlen(p);
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            const GLchar* end = strstr(p + 2, "*/");
            p = end ? end + 2 : p + strlen(p);
            continue;
        }
        if (p[0] == 'g' && strncmp(p, "gl_Frag", 7) == 0 &&
            (p == src || !is_ident_char(p[-1]))) {
            frag_match_t mm;
            if (frag_match_at(src, p, &mm)) {
                if (n_matches == match_cap) {
                    size_t ncap = match_cap ? match_cap * 2 : 64;
                    frag_match_t* nm = (frag_match_t*)realloc(matches, ncap * sizeof(*nm));
                    if (!nm) {
                        free(matches);
                        return NULL;
                    }
                    matches = nm;
                    match_cap = ncap;
                }
                matches[n_matches++] = mm;
                if (mm.kind == 0) n_color++;
                else slot_used[mm.slot] = true;
                p += mm.old_len;
                continue;
            }
        }
        p++;
    }
    if (n_matches == 0) {
        free(matches);
        return NULL;
    }

    int insert_i = find_insert_point(src);
    size_t insert = (insert_i < 0) ? strlen(src) : (size_t)insert_i;

    static const char frag_color_decl[] = "out highp vec4 ltw_FragColor;\n";
    size_t decl_len = n_color ? (sizeof(frag_color_decl) - 1) : 0;
    for (int s = 0; s < 256; s++) {
        if (!slot_used[s]) continue;
        char tmp[80];
        int l = snprintf(tmp, sizeof(tmp),
                         "layout(location = %d) out highp vec4 ltw_FragData%d;\n", s, s);
        if (l <= 0 || (size_t)l >= sizeof(tmp)) {
            free(matches);
            return NULL;
        }
        decl_len += (size_t)l;
    }

    size_t src_len = strlen(src);
    if (src_len > SIZE_MAX - decl_len - n_color - 1) {
        free(matches);
        return NULL;
    }
    size_t cap = src_len + decl_len + n_color + 1;
    GLchar* out = (GLchar*)malloc(cap);
    if (!out) {
        free(matches);
        return NULL;
    }

    size_t o = 0, cursor = 0;
    bool decl_done = false;
    for (size_t i = 0; i < n_matches; i++) {
        size_t off = matches[i].off;
        if (!decl_done && insert <= off) {
            if (insert > cursor) {
                memcpy(out + o, src + cursor, insert - cursor);
                o += insert - cursor;
            }
            if (n_color) {
                memcpy(out + o, frag_color_decl, sizeof(frag_color_decl) - 1);
                o += sizeof(frag_color_decl) - 1;
            }
            for (int s = 0; s < 256; s++) {
                if (!slot_used[s]) continue;
                int l = snprintf((char*)out + o, cap - o,
                                 "layout(location = %d) out highp vec4 ltw_FragData%d;\n", s, s);
                if (l <= 0) {
                    free(out);
                    free(matches);
                    return NULL;
                }
                o += (size_t)l;
            }
            cursor = insert;
            decl_done = true;
        }
        if (off > cursor) {
            memcpy(out + o, src + cursor, off - cursor);
            o += off - cursor;
        }
        if (matches[i].kind == 0) {
            memcpy(out + o, "ltw_FragColor", 13);
            o += 13;
        } else {
            int l = snprintf((char*)out + o, cap - o, "ltw_FragData%d", matches[i].slot);
            if (l <= 0) {
                free(out);
                free(matches);
                return NULL;
            }
            o += (size_t)l;
        }
        cursor = off + matches[i].old_len;
    }
    if (!decl_done) {
        if (insert > cursor) {
            memcpy(out + o, src + cursor, insert - cursor);
            o += insert - cursor;
            cursor = insert;
        }
        if (n_color) {
            memcpy(out + o, frag_color_decl, sizeof(frag_color_decl) - 1);
            o += sizeof(frag_color_decl) - 1;
        }
        for (int s = 0; s < 256; s++) {
            if (!slot_used[s]) continue;
            int l = snprintf((char*)out + o, cap - o,
                             "layout(location = %d) out highp vec4 ltw_FragData%d;\n", s, s);
            if (l <= 0) {
                free(out);
                free(matches);
                return NULL;
            }
            o += (size_t)l;
        }
    }
    if (cursor < src_len) {
        memcpy(out + o, src + cursor, src_len - cursor);
        o += src_len - cursor;
    }
    out[o] = 0;
    free(matches);
    return out;
}

// ---------------------------------------------------------------------------
// GLSL 1.20 固定管线内建兼容层
//
// 1.12 时代的 mod（如 Dynamic Surroundings 4.x）仍写 #version 120 着色器，
// 直接使用 gl_ModelViewProjectionMatrix / gl_Vertex / gl_Color /
// gl_MultiTexCoord* / gl_Fog / gl_FogFragCoord。Mesa 优化器在降级到
// GLSL ES 时会把它们当成“目标语言固有变量”跳过声明，驱动侧于是报
// “Undeclared variable”。这里在进入优化器前把内建标识符宏替换为 ltw_*
// 名称，并显式声明为普通 attribute/uniform/varying；绘制时由
// fixed_pipeline 用其矩阵栈与客户端数组填值（见 fp_try_compat_program_draw）。
// ---------------------------------------------------------------------------
static bool src_has_ident(const char* src, const char* name) {
    size_t n = strlen(name);
    const char* p = src;
    while (*p) {
        if (p[0] == '/' && p[1] == '/') {
            const char* eol = strchr(p, '\n');
            p = eol ? eol + 1 : p + strlen(p);
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            const char* end = strstr(p + 2, "*/");
            p = end ? end + 2 : p + strlen(p);
            continue;
        }
        if (is_ident_char(*p)) {
            const char* start = p;
            while (is_ident_char(*p)) p++;
            if ((size_t)(p - start) == n && memcmp(start, name, n) == 0) return true;
            continue;
        }
        p++;
    }
    return false;
}

static bool src_is_legacy_120(const char* src) {
    const char* p = ltws_skip_ws_comments(src);
    if (strncmp(p, "#version", 8) != 0) return false;
    p += 8;
    if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') return false;
    while (*p == ' ' || *p == '\t') p++;
    int v = 0;
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
    return v > 0 && v <= 120;
}

static const char* COMPAT_DEFINES_VERTEX =
    "#define gl_Vertex ltw_Vertex\n"
    "#define gl_Color ltw_Color\n"
    "#define gl_FrontColor ltw_vColor\n"
    "#define gl_BackColor ltw_vColor\n"
    "#define gl_MultiTexCoord0 ltw_MultiTexCoord0\n"
    "#define gl_MultiTexCoord1 ltw_MultiTexCoord1\n"
    "#define gl_ModelViewMatrix ltw_ModelViewMatrix\n"
    "#define gl_ProjectionMatrix ltw_ProjectionMatrix\n"
    "#define gl_ModelViewProjectionMatrix ltw_ModelViewProjectionMatrix\n"
    "#define gl_ProjectionMatrixInverse ltw_ProjectionMatrixInverse\n"
    "#define gl_FogFragCoord ltw_FogFragCoord\n"
    "#define gl_Fog ltw_Fog\n";

static const char* COMPAT_DEFINES_FRAGMENT =
    "#define gl_Color ltw_vColor\n"
    "#define gl_MultiTexCoord0 ltw_vTexCoord0\n"
    "#define gl_MultiTexCoord1 ltw_vTexCoord1\n"
    "#define gl_ModelViewMatrix ltw_ModelViewMatrix\n"
    "#define gl_ProjectionMatrix ltw_ProjectionMatrix\n"
    "#define gl_ModelViewProjectionMatrix ltw_ModelViewProjectionMatrix\n"
    "#define gl_ProjectionMatrixInverse ltw_ProjectionMatrixInverse\n"
    "#define gl_FogFragCoord ltw_FogFragCoord\n"
    "#define gl_Fog ltw_Fog\n";

static const char* COMPAT_FOG_STRUCT =
    "struct ltw_FogParameters { vec4 color; float density; float start; float end; float scale; int mode; };\n"
    "uniform ltw_FogParameters ltw_Fog;\n";

static const char* COMPAT_DECL_VERTEX =
    "attribute vec4 ltw_Vertex;\n"
    "attribute vec4 ltw_Color;\n"
    "attribute vec4 ltw_MultiTexCoord0;\n"
    "attribute vec4 ltw_MultiTexCoord1;\n"
    "uniform mat4 ltw_ModelViewMatrix;\n"
    "uniform mat4 ltw_ProjectionMatrix;\n"
    "uniform mat4 ltw_ModelViewProjectionMatrix;\n"
    "uniform mat4 ltw_ProjectionMatrixInverse;\n"
    "varying vec4 ltw_vColor;\n"
    "varying vec4 ltw_vTexCoord0;\n"
    "varying vec4 ltw_vTexCoord1;\n"
    "varying float ltw_FogFragCoord;\n";

static const char* COMPAT_DECL_FRAGMENT_COMMON =
    "uniform mat4 ltw_ModelViewMatrix;\n"
    "uniform mat4 ltw_ProjectionMatrix;\n"
    "uniform mat4 ltw_ModelViewProjectionMatrix;\n"
    "uniform mat4 ltw_ProjectionMatrixInverse;\n";

static void ltws_append_str(char* dst, size_t cap, const char* src) {
    size_t used = strlen(dst);
    if (used >= cap - 1) return;
    size_t avail = cap - 1 - used;
    size_t n = strlen(src);
    if (n > avail) n = avail;
    memcpy(dst + used, src, n);
    dst[used + n] = 0;
}

// 找到 vertex main() 函数体起始 '{' 之后的位置；失败返回 -1。
static int find_main_body_pos(const GLchar* src) {
    const GLchar* p = src;
    while (*p) {
        if (p[0] == '/' && p[1] == '/') {
            const GLchar* eol = strchr(p, '\n');
            p = eol ? eol + 1 : p + strlen(p);
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            const GLchar* end = strstr(p + 2, "*/");
            p = end ? end + 2 : p + strlen(p);
            continue;
        }
        if (is_ident_char(*p)) {
            const GLchar* start = p;
            while (is_ident_char(*p)) p++;
            if ((size_t)(p - start) == 4 && strncmp(start, "main", 4) == 0) {
                const GLchar* q = ltws_skip_ws_comments(p);
                if (*q == '(') {
                    int depth = 0;
                    while (*q) {
                        if (q[0] == '/' && (q[1] == '/' || q[1] == '*')) {
                            q = ltws_skip_ws_comments(q);
                            continue;
                        }
                        if (*q == '(') depth++;
                        else if (*q == ')') {
                            depth--;
                            if (depth == 0) { q++; break; }
                        }
                        q++;
                    }
                    if (depth == 0) {
                        q = ltws_skip_ws_comments(q);
                        if (*q == '{') return (int)(q + 1 - src);
                    }
                }
            }
            continue;
        }
        p++;
    }
    return -1;
}

// 返回重写后的新源码（调用方接管释放）；不需要重写时返回 NULL。
static GLchar* rewrite_compat_builtins(const GLchar* src, GLenum shader_type) {
    if (!src || !src_is_legacy_120(src)) return NULL;
    bool used = src_has_ident(src, "gl_Vertex") ||
                src_has_ident(src, "gl_Color") ||
                src_has_ident(src, "gl_FrontColor") ||
                src_has_ident(src, "gl_BackColor") ||
                src_has_ident(src, "gl_MultiTexCoord0") ||
                src_has_ident(src, "gl_MultiTexCoord1") ||
                src_has_ident(src, "gl_ModelViewMatrix") ||
                src_has_ident(src, "gl_ProjectionMatrix") ||
                src_has_ident(src, "gl_ModelViewProjectionMatrix") ||
                src_has_ident(src, "gl_ProjectionMatrixInverse") ||
                src_has_ident(src, "gl_FogFragCoord") ||
                src_has_ident(src, "gl_Fog");
    if (!used) return NULL;

    const char* defines = NULL;
    char stage_decl_buf[1024];
    stage_decl_buf[0] = 0;
    char prologue_buf[512];
    prologue_buf[0] = 0;

    if (shader_type == GL_VERTEX_SHADER) {
        defines = COMPAT_DEFINES_VERTEX;
        ltws_append_str(stage_decl_buf, sizeof(stage_decl_buf), COMPAT_DECL_VERTEX);
        // 统一在 main() 开头写入所有固定管线 varying，保证 fragment 只引用
        // gl_Color / gl_MultiTexCoord* 而 vertex 没显式用到时仍有对应输出。
        ltws_append_str(prologue_buf, sizeof(prologue_buf),
                        "ltw_vColor = ltw_Color;\n"
                        "ltw_vTexCoord0 = ltw_MultiTexCoord0;\n"
                        "ltw_vTexCoord1 = ltw_MultiTexCoord1;\n");
        if (!src_has_ident(src, "gl_FogFragCoord"))
            ltws_append_str(prologue_buf, sizeof(prologue_buf),
                            "ltw_FogFragCoord = length((ltw_ModelViewMatrix * ltw_Vertex).xyz);\n");
    } else if (shader_type == GL_FRAGMENT_SHADER) {
        defines = COMPAT_DEFINES_FRAGMENT;
        ltws_append_str(stage_decl_buf, sizeof(stage_decl_buf), COMPAT_DECL_FRAGMENT_COMMON);
        if (src_has_ident(src, "gl_Color"))
            ltws_append_str(stage_decl_buf, sizeof(stage_decl_buf), "varying vec4 ltw_vColor;\n");
        if (src_has_ident(src, "gl_MultiTexCoord0"))
            ltws_append_str(stage_decl_buf, sizeof(stage_decl_buf), "varying vec4 ltw_vTexCoord0;\n");
        if (src_has_ident(src, "gl_MultiTexCoord1"))
            ltws_append_str(stage_decl_buf, sizeof(stage_decl_buf), "varying vec4 ltw_vTexCoord1;\n");
        if (src_has_ident(src, "gl_FogFragCoord"))
            ltws_append_str(stage_decl_buf, sizeof(stage_decl_buf), "varying float ltw_FogFragCoord;\n");
    } else {
        return NULL;
    }

    int insert = find_insert_point(src);
    if (insert < 0) insert = 0;

    int main_pos = prologue_buf[0] ? find_main_body_pos(src) : -1;
    if (main_pos >= 0 && (size_t)main_pos < (size_t)insert) main_pos = -1;

    size_t prefix_len = (size_t)insert;
    size_t src_len = strlen(src);
    size_t add_len = strlen(defines) + strlen(stage_decl_buf) + strlen(COMPAT_FOG_STRUCT);
    if (main_pos >= 0) add_len += strlen(prologue_buf);
    GLchar* out = malloc(src_len + add_len + 1);
    if (!out) return NULL;

    size_t o = 0;
    memcpy(out + o, src, prefix_len);
    o += prefix_len;
    memcpy(out + o, defines, strlen(defines));
    o += strlen(defines);
    memcpy(out + o, stage_decl_buf, strlen(stage_decl_buf));
    o += strlen(stage_decl_buf);
    memcpy(out + o, COMPAT_FOG_STRUCT, strlen(COMPAT_FOG_STRUCT));
    o += strlen(COMPAT_FOG_STRUCT);
    size_t cursor = prefix_len;
    if (main_pos >= 0) {
        size_t mp = (size_t)main_pos;
        memcpy(out + o, src + cursor, mp - cursor);
        o += mp - cursor;
        cursor = mp;
        memcpy(out + o, prologue_buf, strlen(prologue_buf));
        o += strlen(prologue_buf);
    }
    memcpy(out + o, src + cursor, src_len - cursor);
    o += src_len - cursor;
    out[o] = 0;
    return out;
}

// 供 fixed_pipeline.c 查询：该 program 是否由兼容着色器链接。
bool ltws_program_is_compat(GLuint program) {
    if (!current_context) return false;
    program_info_t* info = unordered_map_get(current_context->program_map, (void*)program);
    return info != NULL && info->compat;
}

// 矩阵（列主序）乘法：out = a * b
static void ltws_mat4_mul(float* out, const float* a, const float* b) {
    for (int c = 0; c < 4; c++) {
        for (int r = 0; r < 4; r++) {
            out[c * 4 + r] = a[0 * 4 + r] * b[c * 4 + 0] +
                             a[1 * 4 + r] * b[c * 4 + 1] +
                             a[2 * 4 + r] * b[c * 4 + 2] +
                             a[3 * 4 + r] * b[c * 4 + 3];
        }
    }
}

// 4x4 逆矩阵（伴随矩阵法），失败返回 false。
static bool ltws_mat4_inverse(float* out, const float* m) {
    float inv[16];
    inv[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
    inv[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
    inv[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];
    inv[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
    inv[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
    inv[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];
    float det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (det > -1e-9f && det < 1e-9f) return false;
    float inv_det = 1.0f / det;
    for (int i = 0; i < 16; i++) out[i] = inv[i] * inv_det;
    return true;
}

typedef struct {
    GLuint program;
    const void* ctx;
    GLint mvp, mv, proj, projinv;
    GLint fog_color, fog_density, fog_start, fog_end, fog_scale, fog_mode;
} ltws_compat_uniform_cache_t;

#define LTWS_COMPAT_CACHE_SIZE 32
#define LTWS_COMPAT_INDEX_SIZE 64
static ltws_compat_uniform_cache_t ltws_compat_cache[LTWS_COMPAT_CACHE_SIZE];
static int ltws_compat_cache_count = 0;
static int ltws_compat_cache_index[LTWS_COMPAT_INDEX_SIZE];

static unsigned ltws_compat_bucket(GLuint program) {
    uint32_t x = program;
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x & (LTWS_COMPAT_INDEX_SIZE - 1);
}

static void ltws_compat_cache_rebuild_index(void) {
    memset(ltws_compat_cache_index, 0, sizeof(ltws_compat_cache_index));
    for(int i = 0; i < ltws_compat_cache_count; i++) {
        unsigned idx = ltws_compat_bucket(ltws_compat_cache[i].program);
        while(ltws_compat_cache_index[idx] != 0) {
            idx = (idx + 1) & (LTWS_COMPAT_INDEX_SIZE - 1);
        }
        ltws_compat_cache_index[idx] = i + 1;
    }
}

static void ltws_compat_cache_remove(GLuint program) {
    for (int i = 0; i < ltws_compat_cache_count; i++) {
        if (ltws_compat_cache[i].program == program &&
            ltws_compat_cache[i].ctx == (const void*)current_context) {
            ltws_compat_cache_count--;
            if (i != ltws_compat_cache_count) {
                ltws_compat_cache[i] = ltws_compat_cache[ltws_compat_cache_count];
            }
            ltws_compat_cache_rebuild_index();
            return;
        }
    }
}

void ltws_compat_cache_clear_context(const void* ctx) {
    int dst = 0;
    for(int i = 0; i < ltws_compat_cache_count; i++) {
        if(ltws_compat_cache[i].ctx != ctx) {
            if(dst != i) ltws_compat_cache[dst] = ltws_compat_cache[i];
            dst++;
        }
    }
    if(dst != ltws_compat_cache_count) {
        ltws_compat_cache_count = dst;
        ltws_compat_cache_rebuild_index();
    }
}

static ltws_compat_uniform_cache_t* ltws_compat_cache_get(GLuint program) {
    if(ltws_compat_cache_count > 0) {
        unsigned idx = ltws_compat_bucket(program);
        while(ltws_compat_cache_index[idx] != 0) {
            int slot = ltws_compat_cache_index[idx] - 1;
            if(slot < ltws_compat_cache_count &&
               ltws_compat_cache[slot].program == program &&
               ltws_compat_cache[slot].ctx == (const void*)current_context) {
                return &ltws_compat_cache[slot];
            }
            idx = (idx + 1) & (LTWS_COMPAT_INDEX_SIZE - 1);
        }
    }
    if (ltws_compat_cache_count >= LTWS_COMPAT_CACHE_SIZE) {
        // 程序数量极少；淘汰最旧条目而不是复用错误 program 的缓存位置。
        memmove(&ltws_compat_cache[0], &ltws_compat_cache[1],
                (size_t)(ltws_compat_cache_count - 1) * sizeof(ltws_compat_cache[0]));
        ltws_compat_cache_count--;
    }
    ltws_compat_uniform_cache_t* e = &ltws_compat_cache[ltws_compat_cache_count++];
    memset(e, 0, sizeof(*e));
    e->program = program;
    e->ctx = (const void*)current_context;
    e->mvp      = es3_functions.glGetUniformLocation(program, "ltw_ModelViewProjectionMatrix");
    e->mv       = es3_functions.glGetUniformLocation(program, "ltw_ModelViewMatrix");
    e->proj     = es3_functions.glGetUniformLocation(program, "ltw_ProjectionMatrix");
    e->projinv  = es3_functions.glGetUniformLocation(program, "ltw_ProjectionMatrixInverse");
    e->fog_color   = es3_functions.glGetUniformLocation(program, "ltw_Fog.color");
    e->fog_density = es3_functions.glGetUniformLocation(program, "ltw_Fog.density");
    e->fog_start   = es3_functions.glGetUniformLocation(program, "ltw_Fog.start");
    e->fog_end     = es3_functions.glGetUniformLocation(program, "ltw_Fog.end");
    e->fog_scale   = es3_functions.glGetUniformLocation(program, "ltw_Fog.scale");
    e->fog_mode    = es3_functions.glGetUniformLocation(program, "ltw_Fog.mode");
    ltws_compat_cache_rebuild_index();
    return e;
}

// 在 compat program 绘制前上传固定管线状态。矩阵来自 LTW 的矩阵栈，
// 雾参数来自 glFog* 跟踪。
void ltws_compat_upload_uniforms(GLuint program) {
    if (!program || !ltws_program_is_compat(program)) return;
    ltws_compat_uniform_cache_t* u = ltws_compat_cache_get(program);

    float mv[16], proj[16], mvp[16], projinv[16];
    if (!fp_get_matrix(GL_MODELVIEW_MATRIX, mv)) return;
    if (!fp_get_matrix(GL_PROJECTION_MATRIX, proj)) return;
    ltws_mat4_mul(mvp, proj, mv);
    bool inv_ok = ltws_mat4_inverse(projinv, proj);

    if (u->mvp >= 0) es3_functions.glUniformMatrix4fv(u->mvp, 1, GL_FALSE, mvp);
    if (u->mv >= 0) es3_functions.glUniformMatrix4fv(u->mv, 1, GL_FALSE, mv);
    if (u->proj >= 0) es3_functions.glUniformMatrix4fv(u->proj, 1, GL_FALSE, proj);
    if (u->projinv >= 0 && inv_ok) es3_functions.glUniformMatrix4fv(u->projinv, 1, GL_FALSE, projinv);

    GLfloat fog_color[4] = {0, 0, 0, 0};
    GLfloat fog_density = 1.0f, fog_start = 0.0f, fog_end = 1.0f, fog_scale = 1.0f;
    GLint fog_mode = 0x2601; // GL_LINEAR
    fp_get_fog_state(fog_color, &fog_density, &fog_start, &fog_end, &fog_scale, &fog_mode);
    if (u->fog_color >= 0) es3_functions.glUniform4fv(u->fog_color, 1, fog_color);
    if (u->fog_density >= 0) es3_functions.glUniform1f(u->fog_density, fog_density);
    if (u->fog_start >= 0) es3_functions.glUniform1f(u->fog_start, fog_start);
    if (u->fog_end >= 0) es3_functions.glUniform1f(u->fog_end, fog_end);
    if (u->fog_scale >= 0) es3_functions.glUniform1f(u->fog_scale, fog_scale);
    if (u->fog_mode >= 0) es3_functions.glUniform1i(u->fog_mode, fog_mode);
}

static bool ltws_shader_is_attached(GLuint shader) {
    if (!current_context || current_context->program_map == NULL) return false;
    unordered_map_iterator it;
    if (!unordered_map_iterator_alloc_local(current_context->program_map, &it)) return false;
    void* key = NULL;
    void* value = NULL;
    while (unordered_map_iterator_next(&it, &key, &value)) {
        program_info_t* p = (program_info_t*)value;
        if (p == NULL) continue;
        for (size_t i = 0; i < p->attached_count; i++) {
            if (p->attached_shaders[i] == shader) return true;
        }
    }
    return false;
}

static GLuint ltws_find_last_attached_of_type(const program_info_t* p, GLenum type) {
    if (p == NULL || current_context == NULL) return 0;
    for (size_t i = p->attached_count; i > 0; i--) {
        GLuint sh = p->attached_shaders[i - 1];
        shader_info_t* si = unordered_map_get(current_context->shader_map, (void*)(uintptr_t)sh);
        if (si != NULL && si->shader_type == type) return sh;
    }
    return 0;
}

static void ltws_reap_shader_if_pending(GLuint shader, shader_info_t* si) {
    if (si == NULL || !si->delete_pending) return;
    if (ltws_shader_is_attached(shader)) return;
    unordered_map_remove(current_context->shader_map, (void*)(uintptr_t)shader);
    if (si->source != NULL) free(si->source);
    mempool_free(current_context->shader_info_pool, si);
}

GLuint glCreateProgram(void) {
    if(!current_context) return 0;
    GLuint phys_program = es3_functions.glCreateProgram();
    if(phys_program == 0) return phys_program;
    program_info_t *prog_info = mempool_alloc(current_context->program_info_pool);
    if(prog_info == NULL) {
        LTW_ERROR_PRINTF("LTWShdrWp: failed to allocate program_info from pool");
        abort();
    }
    memset(prog_info, 0, sizeof(program_info_t));
    unordered_map_put(current_context->program_map, (void*)phys_program, prog_info);
    return phys_program;
}

void glDeleteProgram(GLuint program) {
    if(!current_context) return;
    es3_functions.glDeleteProgram(program);
    ltws_compat_cache_remove(program);
    program_info_t *old_programinfo = unordered_map_remove(current_context->program_map, (void*)program);
    if(old_programinfo == NULL) return;
    for(GLuint i = 0; i < MAX_DRAWBUFFERS; i++) {
        const GLchar* binding = old_programinfo->colorbindings[i];
        if(binding != NULL) free((void*)binding);
    }
    if(old_programinfo->attached_shaders != NULL) {
        for(size_t i = 0; i < old_programinfo->attached_count; i++) {
            GLuint sh = old_programinfo->attached_shaders[i];
            shader_info_t* si = unordered_map_get(current_context->shader_map, (void*)(uintptr_t)sh);
            ltws_reap_shader_if_pending(sh, si);
        }
        free(old_programinfo->attached_shaders);
    }
    mempool_free(current_context->program_info_pool, old_programinfo);
}

void glAttachShader( 	GLuint program,
                        GLuint shader) {
    if(!current_context) return;
    es3_functions.glAttachShader(program, shader);
    program_info_t* program_info = unordered_map_get(current_context->program_map, (void*)program);
    shader_info_t* shader_info = unordered_map_get(current_context->shader_map, (void*)(uintptr_t)shader);
    if(program_info == NULL || shader_info == NULL) return;
    bool already = false;
    for(size_t i = 0; i < program_info->attached_count; i++) {
        if(program_info->attached_shaders[i] == shader) {
            already = true;
            break;
        }
    }
    if(!already) {
        if(program_info->attached_count == program_info->attached_capacity) {
            size_t newcap = program_info->attached_capacity ? program_info->attached_capacity * 2 : 4;
            GLuint* arr = (GLuint*)realloc(program_info->attached_shaders, newcap * sizeof(GLuint));
            if(arr != NULL) {
                program_info->attached_shaders = arr;
                program_info->attached_capacity = newcap;
            }
        }
        if(program_info->attached_count < program_info->attached_capacity) {
            program_info->attached_shaders[program_info->attached_count++] = shader;
        } else {
            LTW_ERROR_PRINTF("LTWShdrWp: failed to grow attached shader list for program %u", program);
        }
    }
    if(shader_info->shader_type == GL_FRAGMENT_SHADER) program_info->frag_shader = shader;
    else if(shader_info->shader_type == GL_VERTEX_SHADER) program_info->vert_shader = shader;
}

void glDetachShader(GLuint program, GLuint shader) {
    if(!current_context) return;
    es3_functions.glDetachShader(program, shader);
    program_info_t* program_info = unordered_map_get(current_context->program_map, (void*)program);
    shader_info_t* shader_info = unordered_map_get(current_context->shader_map, (void*)(uintptr_t)shader);
    if(program_info != NULL) {
        for(size_t i = 0; i < program_info->attached_count; i++) {
            if(program_info->attached_shaders[i] == shader) {
                if(i + 1 < program_info->attached_count) {
                    memmove(&program_info->attached_shaders[i],
                            &program_info->attached_shaders[i + 1],
                            (program_info->attached_count - i - 1) * sizeof(GLuint));
                }
                program_info->attached_count--;
                break;
            }
        }
        if(program_info->frag_shader == shader) {
            program_info->frag_shader = ltws_find_last_attached_of_type(program_info, GL_FRAGMENT_SHADER);
        }
        if(program_info->vert_shader == shader) {
            program_info->vert_shader = ltws_find_last_attached_of_type(program_info, GL_VERTEX_SHADER);
        }
    }
    ltws_reap_shader_if_pending(shader, shader_info);
}

void glBindFragDataLocation( 	GLuint program,
                                GLuint colorNumber,
                                const char * name) {
    if(!current_context) return;
    program_info_t *program_info = unordered_map_get(current_context->program_map, (void*)program);
    if(program_info == NULL || colorNumber >= MAX_DRAWBUFFERS) return;
    // GL 语义：同一个 name 重新绑定到新的 colorNumber 时，旧的槽位解除绑定。
    if(name != NULL) {
        for(GLuint i = 0; i < MAX_DRAWBUFFERS; i++) {
            if(i == colorNumber) continue;
            if(program_info->colorbindings[i] != NULL &&
               strcmp(program_info->colorbindings[i], name) == 0) {
                free(program_info->colorbindings[i]);
                program_info->colorbindings[i] = NULL;
            }
        }
    }
    GLchar* old_binding = program_info->colorbindings[colorNumber];
    if(name == NULL) {
        if(old_binding != NULL) free(old_binding);
        program_info->colorbindings[colorNumber] = NULL;
        return;
    }
    GLchar* new_binding = NULL;
    if(asprintf(&new_binding, "%s", name) == -1) {
        new_binding = NULL;
    }
    if(old_binding != NULL) free(old_binding);
    program_info->colorbindings[colorNumber] = new_binding;
}

void glGetShaderiv(GLuint shader, GLenum pname, GLint* params) {
    if(!current_context) return;
    es3_functions.glGetShaderiv(shader, pname, params);
}

static bool insert_fragout_pos(char** source, int* size, const char* name, GLuint pos) {
    if (!source || !*source || !size || !name) {
        LTW_ERROR_PRINTF("LTWShdrWp: Invalid parameters in insert_fragout_pos (NULL pointer)");
        return false;
    }
    char src_string[256] = { 0 };
    char dst_string[64] = { 0 };
    int slen = snprintf(src_string, sizeof(src_string), "/* LTW INSERT LOCATION %s LTW */", name);
    int dlen = snprintf(dst_string, sizeof(dst_string), "layout(location = %u) ", pos);
    if(slen <= 0 || (size_t)slen >= sizeof(src_string) ||
       dlen <= 0 || (size_t)dlen >= sizeof(dst_string)) {
        LTW_ERROR_PRINTF("LTWShdrWp: fragment output binding name too long");
        return false;
    }
    if(gl4es_countstring_simple(*source, src_string) <= 0) {
        return false;
    }
    char* result = gl4es_inplace_replace_simple(*source, size, src_string, dst_string);
    if (!result) {
        LTW_ERROR_PRINTF("LTWShdrWp: gl4es_inplace_replace_simple failed in insert_fragout_pos");
        return false;
    }
    *source = result;
    return true;
}

// 跳过空白/注释（限定在 [p,end) 范围内）。
static const char* ltws_skip_ws_comments_range(const char* p, const char* end) {
    while(p < end) {
        while(p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
        if(p + 1 < end && p[0] == '/' && p[1] == '/') {
            p += 2;
            while(p < end && *p != '\n') p++;
            continue;
        }
        if(p + 1 < end && p[0] == '/' && p[1] == '*') {
            p += 2;
            while(p + 1 < end && !(p[0] == '*' && p[1] == '/')) p++;
            p = (p + 1 < end) ? p + 2 : end;
            continue;
        }
        break;
    }
    return p;
}

static const char* ltws_token_end_range(const char* p, const char* end) {
    if(p >= end) return p;
    if(is_ident_char(*p)) {
        const char* q = p;
        while(q < end && is_ident_char(*q)) q++;
        return q;
    }
    return p + 1;
}

static bool ltws_tok_eq_range(const char* start, const char* end, const char* lit) {
    size_t n = strlen(lit);
    return (size_t)(end - start) == n && memcmp(start, lit, n) == 0;
}

// 给显式 out 变量注入/替换 layout(location = N)。glBindFragDataLocation
// 的桌面语义在 GLES 只能靠 ESSL 3.0 的 layout 限定符实现；找不到目标
// 声明时返回 false，由调用方回退原始 shader（不会破坏现有渲染）。
static bool insert_fragout_layout(char** source, int* size, const char* name, GLuint pos) {
    if(!source || !*source || !size || !name || !*name) return false;
    char* src = *source;
    const char* end = src + strlen(src);
    const char* p = src;
    const char* stmt_start = src;
    int brace_depth = 0;
    int paren_depth = 0;
    bool at_line_start = true;

    while(p < end) {
        if(p[0] == '/' && p + 1 < end && p[1] == '/') {
            p += 2;
            while(p < end && *p != '\n') p++;
            continue;
        }
        if(p[0] == '/' && p + 1 < end && p[1] == '*') {
            p += 2;
            while(p + 1 < end && !(p[0] == '*' && p[1] == '/')) p++;
            p = (p + 1 < end) ? p + 2 : end;
            continue;
        }
        if(at_line_start) {
            if(*p == ' ' || *p == '\t' || *p == '\r') { p++; continue; }
            if(*p == '#') {
                while(p < end && *p != '\n') p++;
                if(p < end) p++;
                stmt_start = p;
                continue;
            }
            at_line_start = false;
        }
        if(*p == '\n') { p++; at_line_start = true; continue; }
        if(*p == '{') {
            if(paren_depth == 0) brace_depth++;
            p++;
            continue;
        }
        if(*p == '}') {
            if(paren_depth == 0 && brace_depth > 0) {
                brace_depth--;
                if(brace_depth == 0) stmt_start = p + 1;
            }
            p++;
            continue;
        }
        if(*p == ';') {
            p++;
            if(brace_depth == 0) { stmt_start = p; paren_depth = 0; }
            continue;
        }
        if(*p == '(') { paren_depth++; p++; continue; }
        if(*p == ')') { if(paren_depth > 0) paren_depth--; p++; continue; }

        if(brace_depth == 0 && paren_depth == 0 &&
           (*p == '_' || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z'))) {
            const char* tok_start = p;
            const char* tok_end = ltws_token_end_range(p, end);
            p = tok_end;
            if(!ltws_tok_eq_range(tok_start, tok_end, "out")) continue;

            // 找到当前声明语句的 ';'，并确认声明的变量名包含 name。
            const char* q = p;
            const char* stmt_end = NULL;
            int qparen = 0;
            bool has_name = false;
            while(q < end) {
                if(q[0] == '/' && q + 1 < end && q[1] == '/') {
                    q += 2;
                    while(q < end && *q != '\n') q++;
                    continue;
                }
                if(q[0] == '/' && q + 1 < end && q[1] == '*') {
                    q += 2;
                    while(q + 1 < end && !(q[0] == '*' && q[1] == '/')) q++;
                    q = (q + 1 < end) ? q + 2 : end;
                    continue;
                }
                if(*q == '(') { qparen++; q++; continue; }
                if(*q == ')') { if(qparen > 0) qparen--; q++; continue; }
                if(qparen == 0 && (*q == ';' || *q == '{' || *q == '}')) {
                    stmt_end = q;
                    break;
                }
                if(qparen == 0 && is_ident_char(*q) && !(*q >= '0' && *q <= '9')) {
                    const char* id_start = q;
                    const char* id_end = ltws_token_end_range(q, end);
                    if(ltws_tok_eq_range(id_start, id_end, name)) has_name = true;
                    q = id_end;
                    continue;
                }
                q++;
            }
            if(!stmt_end || *stmt_end != ';' || !has_name) continue;

            // 检查声明前是否已有 layout(...) 限定符。
            const char* layout_tok = NULL;
            const char* scan = stmt_start;
            while(scan < tok_start) {
                scan = ltws_skip_ws_comments_range(scan, tok_start);
                if(scan >= tok_start) break;
                const char* te = ltws_token_end_range(scan, tok_start);
                if(ltws_tok_eq_range(scan, te, "layout")) { layout_tok = scan; break; }
                scan = te;
            }
            if(layout_tok) {
                const char* lp = ltws_skip_ws_comments_range(layout_tok + 6, tok_start);
                if(lp >= tok_start || *lp != '(') return false;
                const char* lp_end = lp + 1;
                int depth = 1;
                while(lp_end < tok_start && depth > 0) {
                    if(lp_end[0] == '/' && lp_end + 1 < tok_start && lp_end[1] == '/') {
                        lp_end += 2;
                        while(lp_end < tok_start && *lp_end != '\n') lp_end++;
                        continue;
                    }
                    if(lp_end[0] == '/' && lp_end + 1 < tok_start && lp_end[1] == '*') {
                        lp_end += 2;
                        while(lp_end + 1 < tok_start && !(lp_end[0] == '*' && lp_end[1] == '/')) lp_end++;
                        lp_end = (lp_end + 1 < tok_start) ? lp_end + 2 : tok_start;
                        continue;
                    }
                    if(*lp_end == '(') depth++;
                    else if(*lp_end == ')') depth--;
                    lp_end++;
                }
                if(depth != 0) return false;
                const char* inner_end = lp_end - 1;
                const char* loc_tok = NULL;
                const char* s2 = lp + 1;
                while(s2 < inner_end) {
                    s2 = ltws_skip_ws_comments_range(s2, inner_end);
                    if(s2 >= inner_end) break;
                    const char* te = ltws_token_end_range(s2, inner_end);
                    if(ltws_tok_eq_range(s2, te, "location")) { loc_tok = s2; break; }
                    s2 = te;
                }
                if(loc_tok) {
                    const char* s3 = ltws_skip_ws_comments_range(loc_tok + 8, inner_end);
                    if(s3 >= inner_end || *s3 != '=') return false;
                    s3 = ltws_skip_ws_comments_range(s3 + 1, inner_end);
                    const char* num_start = s3;
                    while(s3 < inner_end && *s3 >= '0' && *s3 <= '9') s3++;
                    if(s3 <= num_start) return false;
                    char numbuf[32];
                    int nlen = snprintf(numbuf, sizeof(numbuf), "%u", pos);
                    if(nlen <= 0 || (size_t)nlen >= sizeof(numbuf)) return false;
                    int start_i = (int)(num_start - src);
                    int end_i = (int)(s3 - src) - 1;
                    char* result = InplaceReplaceByIndex(src, size, start_i, end_i, numbuf);
                    if(!result) return false;
                    *source = result;
                    return true;
                }
                char qual[64];
                int qlen = snprintf(qual, sizeof(qual), "location = %u, ", pos);
                if(qlen <= 0 || (size_t)qlen >= sizeof(qual)) return false;
                char* result = InplaceInsertByIndex(src, size, (int)(lp + 1 - src), qual);
                if(!result) return false;
                *source = result;
                return true;
            }

            char qual[64];
            int qlen = snprintf(qual, sizeof(qual), "layout(location = %u) ", pos);
            if(qlen <= 0 || (size_t)qlen >= sizeof(qual)) return false;
            const char* ins = ltws_skip_ws_comments_range(stmt_start, tok_start);
            if(ins > tok_start) ins = stmt_start;
            char* result = InplaceInsertByIndex(src, size, (int)(ins - src), qual);
            if(!result) return false;
            *source = result;
            return true;
        }
        p++;
    }
    return false;
}

static void ltws_bind_compat_attribs(GLuint program) {
    es3_functions.glBindAttribLocation(program, 0, "ltw_Vertex");
    es3_functions.glBindAttribLocation(program, 1, "ltw_Color");
    es3_functions.glBindAttribLocation(program, 2, "ltw_MultiTexCoord0");
    es3_functions.glBindAttribLocation(program, 3, "ltw_MultiTexCoord1");
}

void glLinkProgram(GLuint program) {
    if(!current_context) return;
    program_info_t* program_info = unordered_map_get(current_context->program_map, (void*)program);
    if(program_info != NULL) {
        bool compat = false;
        for(size_t i = 0; i < program_info->attached_count; i++) {
            GLuint sh = program_info->attached_shaders[i];
            shader_info_t* si = unordered_map_get(current_context->shader_map, (void*)(uintptr_t)sh);
            if(si != NULL && si->compat) {
                compat = true;
                break;
            }
        }
        if(!compat && program_info->vert_shader) {
            shader_info_t* vs = unordered_map_get(current_context->shader_map, (void*)(uintptr_t)program_info->vert_shader);
            if(vs != NULL && vs->compat) compat = true;
        }
        if(!compat && program_info->frag_shader) {
            shader_info_t* fs = unordered_map_get(current_context->shader_map, (void*)(uintptr_t)program_info->frag_shader);
            if(fs != NULL && fs->compat) compat = true;
        }
        program_info->compat = compat;
        if(compat) ltws_bind_compat_attribs(program);
    }
    if(program_info == NULL || program_info->frag_shader == 0) {
        // Don't have any fragment shader to patch the locations in, fall through.
        goto fallthrough;
    }
    bool has_binding = false;
    for(GLuint i = 0; i < MAX_DRAWBUFFERS; i++) {
        if(program_info->colorbindings[i] != NULL) {
            has_binding = true;
            break;
        }
    }
    if(!has_binding) {
        goto fallthrough;
    }
    shader_info_t *shader = unordered_map_get(current_context->shader_map, (void*)(uintptr_t)program_info->frag_shader);
    if(shader == NULL || shader->source == NULL) {
        LTW_ERROR_PRINTF("LTWShdrWp: failed to patch frag data location due to missing shader source");
        goto fallthrough;
    }
    size_t source_len = strlen(shader->source);
    if(source_len >= (size_t)INT32_MAX) {
        LTW_ERROR_PRINTF("LTWShdrWp: fragment shader source too large to patch");
        goto fallthrough;
    }
    int nsrc_size = (int)(source_len + 1);
    char* new_source = (char*)malloc((size_t)nsrc_size);
    if(new_source == NULL) {
        LTW_ERROR_PRINTF("LTWShdrWp: failed to allocate patched fragment shader source");
        goto fallthrough;
    }
    memcpy(new_source, shader->source, (size_t)nsrc_size);
    bool changesMade = false;
    for(GLuint i = 0; i < MAX_DRAWBUFFERS; i++) {
        const char* colorbind = program_info->colorbindings[i];
        if(colorbind == NULL) continue;
        if(insert_fragout_pos(&new_source, &nsrc_size, colorbind, i) ||
           insert_fragout_layout(&new_source, &nsrc_size, colorbind, i)) {
            changesMade = true;
        }
    }
    if(!changesMade) {
        free(new_source);
        goto fallthrough;
    }
    const GLchar* const_source = (const GLchar*)new_source;
    GLuint patched_shader = es3_functions.glCreateShader(GL_FRAGMENT_SHADER);
    if(patched_shader == 0) {
        free(new_source);
        LTW_ERROR_PRINTF("LTWShdrWp: failed to initialize patched shader");
        goto fallthrough;
    }
    es3_functions.glShaderSource(patched_shader, 1, &const_source, NULL);
    es3_functions.glCompileShader(patched_shader);
    GLint compileStatus = GL_FALSE;
    es3_functions.glGetShaderiv(patched_shader, GL_COMPILE_STATUS, &compileStatus);
    if(compileStatus != GL_TRUE) {
        GLint logSize = 0;
        es3_functions.glGetShaderiv(patched_shader, GL_INFO_LOG_LENGTH, &logSize);
        if(logSize > 0) {
            GLchar* log = (GLchar*)malloc((size_t)logSize + 1);
            if(log) {
                es3_functions.glGetShaderInfoLog(patched_shader, logSize, NULL, log);
                log[logSize] = 0;
                LTW_ERROR_PRINTF("LTWShdrWp: failed to compile patched fragment shader, using original. Log:\n\n%s\n\nShader content:\n\n%s\n\n", log, new_source);
                free(log);
            }
        }
        es3_functions.glDeleteShader(patched_shader);
        free(new_source);
        goto fallthrough;
    }
    // 临时用打过补丁的 fragment shader 链接；无论成功与否都恢复原 shader 挂载，
    // 避免重复 glLinkProgram 时原始 shader 被反复 detach / 补丁 shader 累积。
    es3_functions.glDetachShader(program, program_info->frag_shader);
    es3_functions.glAttachShader(program, patched_shader);
    es3_functions.glLinkProgram(program);
    GLint linkStatus = GL_FALSE;
    es3_functions.glGetProgramiv(program, GL_LINK_STATUS, &linkStatus);
    es3_functions.glDetachShader(program, patched_shader);
    es3_functions.glAttachShader(program, program_info->frag_shader);
    es3_functions.glDeleteShader(patched_shader);
    free(new_source);
    if(linkStatus == GL_TRUE) {
        return;
    }
    LTW_ERROR_PRINTF("LTWShdrWp: link with patched fragment shader failed, retrying with original");
    fallthrough:
    es3_functions.glLinkProgram(program);
}

GLuint glCreateShader(GLenum shaderType) {
    if(!current_context) return 0;
    GLuint phys_shader;
    phys_shader = es3_functions.glCreateShader(shaderType);
    if(phys_shader == 0) return 0;
    shader_info_t* info_struct = mempool_alloc(current_context->shader_info_pool);
    if(info_struct == NULL) {
        LTW_ERROR_PRINTF("LTWShdrWp: failed to allocate shader_info from pool");
        abort();
    }
    memset(info_struct, 0, sizeof(shader_info_t));
    info_struct->shader_type = shaderType;
    unordered_map_put(current_context->shader_map, (void*)phys_shader, info_struct);
    return phys_shader;
}

void glDeleteShader(GLuint shader) {
    if(!current_context) return;
    shader_info_t * old_shaderinfo = unordered_map_get(current_context->shader_map, (void*)(uintptr_t)shader);
    if(old_shaderinfo == NULL) {
        es3_functions.glDeleteShader(shader);
        return;
    }
    if(old_shaderinfo->delete_pending) {
        return;
    }
    es3_functions.glDeleteShader(shader);
    if(ltws_shader_is_attached(shader)) {
        // GL 语义：已 attach 的 shader 延迟到最后一个 program detach/delete 时销毁；
        // 保留 shader_info/source，保证 glLinkProgram 仍可读取源码打补丁。
        old_shaderinfo->delete_pending = true;
        return;
    }
    unordered_map_remove(current_context->shader_map, (void*)(uintptr_t)shader);
    if(old_shaderinfo->source != NULL) free((void*)old_shaderinfo->source);
    mempool_free(current_context->shader_info_pool, old_shaderinfo);
}

void glShaderSource(GLuint shader, GLsizei count, const GLchar *const*string, const GLint *length) {
    if(!current_context) return;
    shader_info_t* shader_info = unordered_map_get(current_context->shader_map, (void*)shader);
    if(shader_info == NULL) {
        LTW_ERROR_PRINTF("LTWShdrWp: shader_info missing for shader %u", shader);
        es3_functions.glShaderSource(shader, count, string, length);
        return;
    }
    if(count < 0 || (count > 0 && string == NULL)) {
        LTW_ERROR_PRINTF("LTWShdrWp: invalid glShaderSource arguments for shader %u (count=%d)", shader, count);
        return;
    }

    size_t target_length = 0;
    for(GLsizei i = 0; i < count; i++) {
        if(string[i] == NULL) {
            LTW_ERROR_PRINTF("LTWShdrWp: NULL source string for shader %u", shader);
            return;
        }
        size_t len = (length == NULL || length[i] < 0)
                         ? strlen(string[i])
                         : (size_t)length[i];
        if(len > SIZE_MAX - 1 - target_length) {
            LTW_ERROR_PRINTF("LTWShdrWp: shader source length overflow for shader %u", shader);
            return;
        }
        target_length += len;
    }
    GLchar* target_string = malloc(target_length + 1);
    if(target_string == NULL) {
        LTW_ERROR_PRINTF("LTWShdrWp: failed to allocate shader source buffer for shader %u", shader);
        if(shader_info->source != NULL) {
            free((void*)shader_info->source);
            shader_info->source = NULL;
        }
        es3_functions.glShaderSource(shader, count, string, length);
        return;
    }
    size_t offset = 0;
    for(GLsizei i = 0; i < count; i++) {
        size_t len = (length == NULL || length[i] < 0)
                         ? strlen(string[i])
                         : (size_t)length[i];
        memcpy(&target_string[offset], string[i], len);
        offset += len;
    }
    target_string[target_length] = 0;

    // GLSL 1.20 固定管线内建兼容：必须在进入优化器之前改写（见函数注释）。
    shader_info->compat = false;
    GLchar* compat_source = rewrite_compat_builtins(target_string, shader_info->shader_type);
    if(compat_source != NULL) {
        free(target_string);
        target_string = compat_source;
        shader_info->compat = true;
    }

    size_t source_hash = hash_string(target_string);
    size_t source_hash2 = hash_fnv1a(target_string);
    GLint shader_version = current_context ? current_context->shader_version : 0;
    GLchar* cached_source = cache_lookup(source_hash, source_hash2,
                                         shader_info->shader_type, shader_version);

    if (cached_source != NULL) {
        char* new_source = strdup(cached_source);
        if(!new_source) {
            LTW_ERROR_PRINTF("LTWShdrWp: failed to duplicate cached shader source, using built source");
            new_source = target_string;
            target_string = NULL; // ownership transferred to new_source
        }
        if(shader_info->source != NULL) free((void*)shader_info->source);
        shader_info->source = new_source;
        es3_functions.glShaderSource(shader, 1, &shader_info->source, 0);
        free(target_string);

        #ifdef SHADER_CACHE_STATS
        // 每100次编译后打印统计信息
        static int compile_count = 0;
        if (++compile_count % 100 == 0) {
            print_cache_stats();
        }
        #endif

        return;
    }

    GLchar* new_source = optimize_shader(target_string, shader_info->shader_type, 460, current_context->shader_version);
    if (new_source == NULL) {
        // Conversion failed: fall back to the unmodified source instead of
        // handing the driver a NULL pointer.
        LTW_ERROR_PRINTF("LTWShdrWp: shader conversion failed for shader %u, using unmodified source", shader);
        new_source = target_string;
        target_string = NULL; // ownership transferred to new_source
    } else {
        // ESSL 3.0 removed the gl_FragColor/gl_FragData built-ins, rewrite
        // them into explicit outputs (e.g. Minecraft <=1.16 post shaders).
        GLchar* rewritten = rewrite_frag_outputs(new_source);
        if (rewritten != NULL) {
            free(new_source);
            new_source = rewritten;
        }
        cache_store(source_hash, source_hash2, shader_info->shader_type,
                    shader_version, new_source);
    }
    if(shader_info->source != NULL) free((void*)shader_info->source);
    shader_info->source = new_source;
    es3_functions.glShaderSource(shader, 1, &shader_info->source, 0);
    free(target_string);
}

// ---------------------------------------------------------------------------
// GL_ARB_shader_objects / GL_ARB_vertex_shader / GL_ARB_fragment_shader entry
// points. LWJGL2-era games (Minecraft <=1.16) probe for these extensions and,
// when found, route all shader work through the ObjectARB/ARB-named APIs. The
// GLES driver does not export them, so mirror gl4es' approach: register them
// here and translate to the already-wrapped GL20 entry points. GLhandleARB is
// just a GLuint, and the ARB pnames (GL_OBJECT_*_ARB) share values with the
// core GL ones, so no extra value translation is needed.
// ---------------------------------------------------------------------------
static bool ltws_is_shader(GLuint obj) {
    return current_context && unordered_map_get(current_context->shader_map, (void*)obj) != NULL;
}
static bool ltws_is_program(GLuint obj) {
    return current_context && unordered_map_get(current_context->program_map, (void*)obj) != NULL;
}

GLhandleARB glCreateShaderObjectARB(GLenum shaderType) { return glCreateShader(shaderType); }
GLhandleARB glCreateProgramObjectARB(void) { return glCreateProgram(); }
void glShaderSourceARB(GLhandleARB shaderObj, GLsizei count, const GLcharARB **string, const GLint *length) {
    glShaderSource((GLuint)shaderObj, count, (const GLchar *const*)string, length);
}
void glCompileShaderARB(GLhandleARB shaderObj) { glCompileShader((GLuint)shaderObj); }
void glAttachObjectARB(GLhandleARB containerObj, GLhandleARB obj) { glAttachShader((GLuint)containerObj, (GLuint)obj); }
void glDetachObjectARB(GLhandleARB containerObj, GLhandleARB obj) { glDetachShader((GLuint)containerObj, (GLuint)obj); }
void glLinkProgramARB(GLhandleARB programObj) { glLinkProgram((GLuint)programObj); }
void glUseProgramObjectARB(GLhandleARB programObj) { glUseProgram((GLuint)programObj); }
void glValidateProgramARB(GLhandleARB programObj) { es3_functions.glValidateProgram((GLuint)programObj); }
GLint glGetUniformLocationARB(GLhandleARB programObj, const GLcharARB *name) { return glGetUniformLocation((GLuint)programObj, (const GLchar*)name); }
GLint glGetAttribLocationARB(GLhandleARB programObj, const GLcharARB *name) { return es3_functions.glGetAttribLocation((GLuint)programObj, (const GLchar*)name); }
void glBindAttribLocationARB(GLhandleARB programObj, GLuint index, const GLcharARB *name) { es3_functions.glBindAttribLocation((GLuint)programObj, index, (const GLchar*)name); }

void glDeleteObjectARB(GLhandleARB obj) {
    if(ltws_is_program((GLuint)obj)) glDeleteProgram((GLuint)obj);
    else if(ltws_is_shader((GLuint)obj)) glDeleteShader((GLuint)obj);
}

void glGetObjectParameterivARB(GLhandleARB obj, GLenum pname, GLint *params) {
    if(ltws_is_program((GLuint)obj)) {
        es3_functions.glGetProgramiv((GLuint)obj, pname, params);
    } else if(ltws_is_shader((GLuint)obj)) {
        glGetShaderiv((GLuint)obj, pname, params);
    }
}

void glGetObjectParameterfvARB(GLhandleARB obj, GLenum pname, GLfloat *params) {
    GLint p = 0;
    glGetObjectParameterivARB(obj, pname, &p);
    params[0] = (GLfloat)p;
}

void glGetInfoLogARB(GLhandleARB obj, GLsizei maxLength, GLsizei *length, GLcharARB *infoLog) {
    if(ltws_is_program(obj)) es3_functions.glGetProgramInfoLog((GLuint)obj, maxLength, length, (GLchar*)infoLog);
    else if(ltws_is_shader(obj)) es3_functions.glGetShaderInfoLog((GLuint)obj, maxLength, length, (GLchar*)infoLog);
}

void glGetAttachedObjectsARB(GLhandleARB containerObj, GLsizei maxCount, GLsizei *count, GLhandleARB *obj) {
    es3_functions.glGetAttachedShaders((GLuint)containerObj, maxCount, count, (GLuint*)obj);
}
