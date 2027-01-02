/**
 * 轻量 JSON 读取器，只服务 LTW-Turbo 自己的共享配置文件：
 *   /sdcard/LTW-Turbo/config.json（可用 LTW_CONFIG_DIR 覆盖目录）
 * 文件由设置 App 写入，顶层格式为 { "dlMerge": true, ... }。
 *
 * 解析器不依赖 cJSON，支持顶层 int/bool/string（以及跳过嵌套对象/数组），
 * 字符串按 JSON 转义解析；文件读取与键/值均为动态分配，不再使用固定
 * 64KB 缓冲和固定 key/string 长度限制。损坏/截断文件按读取失败处理。
 */
#include "ltw_config.h"
#include "debug.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LTW_CFG_MAX_FILE     (1024 * 1024)
#define LTW_CFG_DEFAULT_PATH "/sdcard/LTW-Turbo/config.json"
#define LTW_CFG_MAX_DEPTH    64

typedef enum {
    LTW_CFG_INT,
    LTW_CFG_BOOL,
    LTW_CFG_STRING
} ltw_cfg_type_t;

typedef struct {
    char* key;
    ltw_cfg_type_t type;
    long long num;
    char* str;
} ltw_cfg_entry_t;

static ltw_cfg_entry_t* ltw_cfg_entries = NULL;
static size_t ltw_cfg_count = 0;
static size_t ltw_cfg_capacity = 0;
static bool ltw_cfg_loaded = false;

static void ltw_cfg_clear_entries(void) {
    for(size_t i = 0; i < ltw_cfg_count; i++) {
        free(ltw_cfg_entries[i].key);
        free(ltw_cfg_entries[i].str);
    }
    free(ltw_cfg_entries);
    ltw_cfg_entries = NULL;
    ltw_cfg_count = 0;
    ltw_cfg_capacity = 0;
}

static void ltw_cfg_reset(void) {
    ltw_cfg_clear_entries();
    ltw_cfg_loaded = false;
}

typedef struct {
    const char* p;
    const char* end;
    bool error;
} ltw_cfg_parser_t;

static void ltw_cfg_skip_ws(ltw_cfg_parser_t* ps) {
    while(ps->p < ps->end &&
          (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r')) {
        ps->p++;
    }
}

static bool ltw_cfg_append_byte(char** buf, size_t* len, size_t* cap,
                                unsigned char byte) {
    if(*len + 2 > *cap) {
        size_t ncap = *cap ? *cap * 2 : 32;
        if(ncap <= *len + 1) ncap = *len + 2;
        char* nb = (char*)realloc(*buf, ncap);
        if(!nb) return false;
        *buf = nb;
        *cap = ncap;
    }
    (*buf)[(*len)++] = (char)byte;
    return true;
}

static bool ltw_cfg_append_utf8(char** buf, size_t* len, size_t* cap,
                                unsigned int cp) {
    if(cp == 0) cp = 0xFFFD; // C 字符串无法携带 NUL，替换为替换字符
    if(cp <= 0x7F) {
        return ltw_cfg_append_byte(buf, len, cap, (unsigned char)cp);
    }
    if(cp <= 0x7FF) {
        return ltw_cfg_append_byte(buf, len, cap, (unsigned char)(0xC0 | (cp >> 6))) &&
               ltw_cfg_append_byte(buf, len, cap, (unsigned char)(0x80 | (cp & 0x3F)));
    }
    if(cp <= 0xFFFF) {
        return ltw_cfg_append_byte(buf, len, cap, (unsigned char)(0xE0 | (cp >> 12))) &&
               ltw_cfg_append_byte(buf, len, cap, (unsigned char)(0x80 | ((cp >> 6) & 0x3F))) &&
               ltw_cfg_append_byte(buf, len, cap, (unsigned char)(0x80 | (cp & 0x3F)));
    }
    if(cp <= 0x10FFFF) {
        return ltw_cfg_append_byte(buf, len, cap, (unsigned char)(0xF0 | (cp >> 18))) &&
               ltw_cfg_append_byte(buf, len, cap, (unsigned char)(0x80 | ((cp >> 12) & 0x3F))) &&
               ltw_cfg_append_byte(buf, len, cap, (unsigned char)(0x80 | ((cp >> 6) & 0x3F))) &&
               ltw_cfg_append_byte(buf, len, cap, (unsigned char)(0x80 | (cp & 0x3F)));
    }
    return false;
}

static int ltw_cfg_hex_digit(char c) {
    if(c >= '0' && c <= '9') return c - '0';
    if(c >= 'a' && c <= 'f') return c - 'a' + 10;
    if(c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool ltw_cfg_parse_hex4(ltw_cfg_parser_t* ps, unsigned int* out) {
    if(ps->end - ps->p < 4) return false;
    unsigned int v = 0;
    for(int i = 0; i < 4; i++) {
        int d = ltw_cfg_hex_digit(ps->p[i]);
        if(d < 0) return false;
        v = (v << 4) | (unsigned int)d;
    }
    ps->p += 4;
    *out = v;
    return true;
}

// 解析 JSON 字符串（返回堆分配结果；调用方负责 free）
static char* ltw_cfg_parse_string(ltw_cfg_parser_t* ps) {
    if(ps->p >= ps->end || *ps->p != '"') return NULL;
    ps->p++;
    char* buf = NULL;
    size_t len = 0, cap = 0;
    while(ps->p < ps->end) {
        unsigned char c = (unsigned char)*ps->p++;
        if(c == '"') {
            if(!ltw_cfg_append_byte(&buf, &len, &cap, 0)) {
                free(buf);
                return NULL;
            }
            buf[len - 1] = '\0';
            return buf;
        }
        if(c < 0x20) {
            free(buf);
            return NULL;
        }
        if(c != '\\') {
            if(!ltw_cfg_append_byte(&buf, &len, &cap, c)) {
                free(buf);
                return NULL;
            }
            continue;
        }
        if(ps->p >= ps->end) {
            free(buf);
            return NULL;
        }
        char esc = *ps->p++;
        unsigned int cp = 0;
        switch(esc) {
            case '"':  cp = '"';  break;
            case '\\': cp = '\\'; break;
            case '/':  cp = '/';  break;
            case 'b':  cp = '\b'; break;
            case 'f':  cp = '\f'; break;
            case 'n':  cp = '\n'; break;
            case 'r':  cp = '\r'; break;
            case 't':  cp = '\t'; break;
            case 'u': {
                if(!ltw_cfg_parse_hex4(ps, &cp)) {
                    free(buf);
                    return NULL;
                }
                if(cp >= 0xD800 && cp <= 0xDBFF) {
                    // UTF-16 代理对
                    if(ps->end - ps->p < 2 || ps->p[0] != '\\' || ps->p[1] != 'u') {
                        free(buf);
                        return NULL;
                    }
                    ps->p += 2;
                    unsigned int low = 0;
                    if(!ltw_cfg_parse_hex4(ps, &low) ||
                       low < 0xDC00 || low > 0xDFFF) {
                        free(buf);
                        return NULL;
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                } else if(cp >= 0xDC00 && cp <= 0xDFFF) {
                    free(buf);
                    return NULL;
                }
                break;
            }
            default:
                free(buf);
                return NULL;
        }
        if(!ltw_cfg_append_utf8(&buf, &len, &cap, cp)) {
            free(buf);
            return NULL;
        }
    }
    free(buf);
    return NULL;
}

static bool ltw_cfg_skip_value(ltw_cfg_parser_t* ps, int depth);

static bool ltw_cfg_skip_array(ltw_cfg_parser_t* ps, int depth) {
    ps->p++; // [
    ltw_cfg_skip_ws(ps);
    if(ps->p < ps->end && *ps->p == ']') { ps->p++; return true; }
    while(ps->p < ps->end) {
        if(!ltw_cfg_skip_value(ps, depth + 1)) return false;
        ltw_cfg_skip_ws(ps);
        if(ps->p >= ps->end) return false;
        if(*ps->p == ',') { ps->p++; continue; }
        if(*ps->p == ']') { ps->p++; return true; }
        return false;
    }
    return false;
}

static bool ltw_cfg_skip_object(ltw_cfg_parser_t* ps, int depth) {
    ps->p++; // {
    ltw_cfg_skip_ws(ps);
    if(ps->p < ps->end && *ps->p == '}') { ps->p++; return true; }
    while(ps->p < ps->end) {
        ltw_cfg_skip_ws(ps);
        char* key = ltw_cfg_parse_string(ps);
        if(!key) return false;
        free(key);
        ltw_cfg_skip_ws(ps);
        if(ps->p >= ps->end || *ps->p != ':') return false;
        ps->p++;
        if(!ltw_cfg_skip_value(ps, depth + 1)) return false;
        ltw_cfg_skip_ws(ps);
        if(ps->p >= ps->end) return false;
        if(*ps->p == ',') { ps->p++; continue; }
        if(*ps->p == '}') { ps->p++; return true; }
        return false;
    }
    return false;
}

static bool ltw_cfg_skip_value(ltw_cfg_parser_t* ps, int depth) {
    if(depth > LTW_CFG_MAX_DEPTH) return false;
    ltw_cfg_skip_ws(ps);
    if(ps->p >= ps->end) return false;
    char c = *ps->p;
    if(c == '"') {
        char* s = ltw_cfg_parse_string(ps);
        if(!s) return false;
        free(s);
        return true;
    }
    if(c == '{') return ltw_cfg_skip_object(ps, depth);
    if(c == '[') return ltw_cfg_skip_array(ps, depth);
    if(ps->end - ps->p >= 4 && memcmp(ps->p, "true", 4) == 0) {
        ps->p += 4;
        return true;
    }
    if(ps->end - ps->p >= 5 && memcmp(ps->p, "false", 5) == 0) {
        ps->p += 5;
        return true;
    }
    if(ps->end - ps->p >= 4 && memcmp(ps->p, "null", 4) == 0) {
        ps->p += 4;
        return true;
    }
    if(c == '-' || (c >= '0' && c <= '9')) {
        if(c == '-') ps->p++;
        if(ps->p >= ps->end || !isdigit((unsigned char)*ps->p)) return false;
        if(*ps->p == '0') {
            ps->p++;
        } else {
            while(ps->p < ps->end && isdigit((unsigned char)*ps->p)) ps->p++;
        }
        if(ps->p < ps->end && *ps->p == '.') {
            ps->p++;
            if(ps->p >= ps->end || !isdigit((unsigned char)*ps->p)) return false;
            while(ps->p < ps->end && isdigit((unsigned char)*ps->p)) ps->p++;
        }
        if(ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E')) {
            ps->p++;
            if(ps->p < ps->end && (*ps->p == '+' || *ps->p == '-')) ps->p++;
            if(ps->p >= ps->end || !isdigit((unsigned char)*ps->p)) return false;
            while(ps->p < ps->end && isdigit((unsigned char)*ps->p)) ps->p++;
        }
        return true;
    }
    return false;
}

// 解析 JSON 数字并写入 out；非整数（带小数/指数）按截断整数处理。
static bool ltw_cfg_parse_number(ltw_cfg_parser_t* ps, long long* out) {
    ltw_cfg_skip_ws(ps);
    const char* start = ps->p;
    if(!ltw_cfg_skip_value(ps, 0)) return false;
    const char* end = ps->p;
    bool is_float = false;
    for(const char* q = start; q < end; q++) {
        if(*q == '.' || *q == 'e' || *q == 'E') { is_float = true; break; }
    }
    char* endptr = NULL;
    errno = 0;
    if(is_float) {
        double d = strtod(start, &endptr);
        if(endptr != end) return false;
        if(d >= 9223372036854775808.0) *out = LLONG_MAX;
        else if(d <= -9223372036854775808.0) *out = LLONG_MIN;
        else *out = (long long)d;
    } else {
        long long v = strtoll(start, &endptr, 10);
        if(endptr != end) return false;
        if(errno == ERANGE) v = (*start == '-') ? LLONG_MIN : LLONG_MAX;
        *out = v;
    }
    return true;
}

static ltw_cfg_entry_t* ltw_cfg_find_slot(const char* key) {
    for(size_t i = 0; i < ltw_cfg_count; i++) {
        if(strcmp(ltw_cfg_entries[i].key, key) == 0) return &ltw_cfg_entries[i];
    }
    return NULL;
}

static bool ltw_cfg_store(const char* key, ltw_cfg_type_t type, long long num,
                          char* str) {
    ltw_cfg_entry_t* e = ltw_cfg_find_slot(key);
    if(e) {
        free(e->str);
        e->str = str;
        e->type = type;
        e->num = num;
        return true;
    }
    if(ltw_cfg_count == ltw_cfg_capacity) {
        size_t ncap = ltw_cfg_capacity ? ltw_cfg_capacity * 2 : 16;
        ltw_cfg_entry_t* ne = (ltw_cfg_entry_t*)realloc(
            ltw_cfg_entries, ncap * sizeof(ltw_cfg_entry_t));
        if(!ne) return false;
        ltw_cfg_entries = ne;
        ltw_cfg_capacity = ncap;
    }
    char* kcopy = strdup(key);
    if(!kcopy) return false;
    e = &ltw_cfg_entries[ltw_cfg_count++];
    e->key = kcopy;
    e->type = type;
    e->num = num;
    e->str = str;
    return true;
}

static bool ltw_cfg_parse(const char* text, size_t len) {
    ltw_cfg_parser_t ps = { text, text + len, false };
    ltw_cfg_skip_ws(&ps);
    if(ps.p >= ps.end || *ps.p != '{') return false;
    ps.p++;
    ltw_cfg_skip_ws(&ps);
    if(ps.p < ps.end && *ps.p == '}') {
        ps.p++;
    } else {
        while(ps.p < ps.end) {
            ltw_cfg_skip_ws(&ps);
            char* key = ltw_cfg_parse_string(&ps);
            if(!key) return false;
            ltw_cfg_skip_ws(&ps);
            if(ps.p >= ps.end || *ps.p != ':') {
                free(key);
                return false;
            }
            ps.p++;
            ltw_cfg_skip_ws(&ps);
            if(ps.p >= ps.end) {
                free(key);
                return false;
            }
            bool ok = true;
            char c = *ps.p;
            if(c == '"') {
                char* val = ltw_cfg_parse_string(&ps);
                if(!val) ok = false;
                else {
                    ok = ltw_cfg_store(key, LTW_CFG_STRING, 0, val);
                    if(!ok) free(val);
                }
            } else if(ps.end - ps.p >= 4 && memcmp(ps.p, "true", 4) == 0) {
                ps.p += 4;
                ok = ltw_cfg_store(key, LTW_CFG_BOOL, 1, NULL);
            } else if(ps.end - ps.p >= 5 && memcmp(ps.p, "false", 5) == 0) {
                ps.p += 5;
                ok = ltw_cfg_store(key, LTW_CFG_BOOL, 0, NULL);
            } else if(c == '-' || (c >= '0' && c <= '9')) {
                long long v = 0;
                ok = ltw_cfg_parse_number(&ps, &v) &&
                     ltw_cfg_store(key, LTW_CFG_INT, v, NULL);
            } else {
                // null/嵌套对象/数组：跳过，不影响后续顶层键
                ok = ltw_cfg_skip_value(&ps, 1);
            }
            free(key);
            if(!ok) return false;
            ltw_cfg_skip_ws(&ps);
            if(ps.p >= ps.end) return false;
            if(*ps.p == ',') { ps.p++; continue; }
            if(*ps.p == '}') { ps.p++; break; }
            return false;
        }
    }
    ltw_cfg_skip_ws(&ps);
    return ps.p == ps.end;
}

bool ltw_config_init(void) {
    if(ltw_cfg_loaded) return true;

    char path[1024];
    const char* dir = getenv("LTW_CONFIG_DIR");
    int n;
    if(dir && *dir) {
        n = snprintf(path, sizeof(path), "%s/config.json", dir);
    } else {
        n = snprintf(path, sizeof(path), "%s", LTW_CFG_DEFAULT_PATH);
    }
    if(n < 0 || (size_t)n >= sizeof(path)) {
#if LTW_ENABLE_PROBES
        LTW_ERROR_PRINTF("LTW config: path too long");
#endif
        return false;
    }

    FILE* f = fopen(path, "rb");
    if(!f) {
        ltw_cfg_clear_entries();
#if LTW_ENABLE_PROBES
        LTW_ERROR_PRINTF("LTW config: failed to open %s", path);
#endif
        return false;
    }

    size_t cap = 4096;
    size_t len = 0;
    char* buf = (char*)malloc(cap);
    if(!buf) {
        fclose(f);
        ltw_cfg_clear_entries();
        return false;
    }
    bool io_error = false;
    for(;;) {
        if(len + 1 >= cap) {
            if(cap >= (size_t)LTW_CFG_MAX_FILE + 1) {
                int extra = fgetc(f);
                if(extra == EOF) {
                    if(ferror(f)) io_error = true;
                    break;
                }
#if LTW_ENABLE_PROBES
                LTW_ERROR_PRINTF("LTW config: file exceeds %d bytes, ignored",
                                 LTW_CFG_MAX_FILE);
#endif
                io_error = true;
                break;
            }
            size_t ncap = cap * 2;
            if(ncap > (size_t)LTW_CFG_MAX_FILE + 1) ncap = (size_t)LTW_CFG_MAX_FILE + 1;
            char* nb = (char*)realloc(buf, ncap);
            if(!nb) {
                io_error = true;
                break;
            }
            buf = nb;
            cap = ncap;
        }
        size_t want = cap - len - 1;
        size_t got = fread(buf + len, 1, want, f);
        len += got;
        if(got < want) {
            if(ferror(f)) io_error = true;
            break;
        }
    }
    fclose(f);
    if(io_error) {
        free(buf);
        ltw_cfg_clear_entries();
        return false;
    }
    buf[len] = '\0';

    ltw_cfg_clear_entries();
    if(!ltw_cfg_parse(buf, len)) {
        free(buf);
#if LTW_ENABLE_PROBES
        LTW_ERROR_PRINTF("LTW config: invalid JSON in %s", path);
#endif
        ltw_cfg_clear_entries();
        return false;
    }
    free(buf);
    ltw_cfg_loaded = true;
    return true;
}

static const ltw_cfg_entry_t* ltw_cfg_find(const char* key) {
    if(!key) return NULL;
    if(!ltw_config_init()) return NULL;
    for(size_t i = 0; i < ltw_cfg_count; i++) {
        if(strcmp(ltw_cfg_entries[i].key, key) == 0) return &ltw_cfg_entries[i];
    }
    return NULL;
}

bool ltw_config_get_bool(const char* key, bool def) {
    const ltw_cfg_entry_t* e = ltw_cfg_find(key);
    if(!e) return def;
    if(e->type == LTW_CFG_BOOL || e->type == LTW_CFG_INT) return e->num != 0;
    return def;
}

int ltw_config_get_int(const char* key, int def) {
    const ltw_cfg_entry_t* e = ltw_cfg_find(key);
    if(!e || e->type != LTW_CFG_INT) return def;
    if(e->num > INT_MAX) return INT_MAX;
    if(e->num < INT_MIN) return INT_MIN;
    return (int)e->num;
}

const char* ltw_config_get_string(const char* key, const char* def) {
    const ltw_cfg_entry_t* e = ltw_cfg_find(key);
    if(!e || e->type != LTW_CFG_STRING) return def;
    return e->str;
}

void ltw_config_cleanup(void) {
    ltw_cfg_reset();
}
