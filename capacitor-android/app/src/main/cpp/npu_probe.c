/*
 * 通过 dlopen 动态调用 NNAPI（android-29+），枚举可用加速设备。
 * 这样不会在旧系统上因为缺少 libneuralnetworks 而加载失败。
 */
#include <jni.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t (*nn_get_device_count_fn)(uint32_t *);
typedef int32_t (*nn_get_device_fn)(uint32_t, void **);
typedef int32_t (*nn_device_get_name_fn)(const void *, const char **);
typedef int32_t (*nn_device_get_type_fn)(const void *, int32_t *);
typedef int32_t (*nn_device_get_version_fn)(const void *, const char **);
typedef int32_t (*nn_device_get_feature_level_fn)(const void *, int64_t *);
typedef int32_t (*nn_device_get_number_of_extensions_fn)(const void *, uint32_t *);
typedef int64_t (*nn_get_runtime_feature_level_fn)(void);

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} sbuf;

static void sb_init(sbuf *b) {
    b->cap = 256;
    b->len = 0;
    b->data = (char *) malloc(b->cap);
    if (b->data) b->data[0] = '\0';
}

static void sb_free(sbuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void sb_reserve(sbuf *b, size_t add) {
    if (!b->data) return;
    if (b->len + add + 1 <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < b->len + add + 1) cap *= 2;
    char *next = (char *) realloc(b->data, cap);
    if (!next) return;
    b->data = next;
    b->cap = cap;
}

static void sb_append(sbuf *b, const char *s) {
    if (!b->data || !s) return;
    size_t n = strlen(s);
    sb_reserve(b, n);
    if (!b->data) return;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void sb_append_sanitized(sbuf *b, const char *s) {
    if (!b->data || !s) return;
    char *copy = strdup(s);
    if (!copy) return;
    for (char *p = copy; *p; ++p) {
        if (*p == '\t' || *p == '\n' || *p == '\r') *p = ' ';
    }
    sb_append(b, copy);
    free(copy);
}

static void sb_appendf(sbuf *b, const char *fmt, ...) {
    char tmp[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    sb_append(b, tmp);
}

static const char *device_type_name(int32_t type) {
    switch (type) {
        case 1: return "CPU";
        case 2: return "GPU";
        case 3: return "ACCELERATOR";
        default: return "UNKNOWN";
    }
}

JNIEXPORT jstring JNICALL
Java_ltw_turbo_NpuNative_queryNnapi(JNIEnv *env, jclass clazz) {
    (void) clazz;
    sbuf out;
    sb_init(&out);
    if (!out.data) return (*env)->NewStringUTF(env, "ERROR\tout of memory");

    void *lib = dlopen("libneuralnetworks.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        lib = dlopen("/apex/com.android.neuralnetworks/lib64/libneuralnetworks.so", RTLD_NOW | RTLD_LOCAL);
    }
    if (!lib) {
        const char *err = dlerror();
        sb_append(&out, "ERROR\t");
        sb_append_sanitized(&out, err ? err : "libneuralnetworks unavailable");
        jstring result = (*env)->NewStringUTF(env, out.data);
        sb_free(&out);
        return result;
    }

    nn_get_device_count_fn getDeviceCount =
            (nn_get_device_count_fn) dlsym(lib, "ANeuralNetworks_getDeviceCount");
    nn_get_device_fn getDevice =
            (nn_get_device_fn) dlsym(lib, "ANeuralNetworks_getDevice");
    nn_device_get_name_fn deviceGetName =
            (nn_device_get_name_fn) dlsym(lib, "ANeuralNetworksDevice_getName");
    nn_device_get_type_fn deviceGetType =
            (nn_device_get_type_fn) dlsym(lib, "ANeuralNetworksDevice_getType");
    nn_device_get_version_fn deviceGetVersion =
            (nn_device_get_version_fn) dlsym(lib, "ANeuralNetworksDevice_getVersion");
    nn_device_get_feature_level_fn deviceGetFeatureLevel =
            (nn_device_get_feature_level_fn) dlsym(lib, "ANeuralNetworksDevice_getFeatureLevel");
    nn_device_get_number_of_extensions_fn deviceGetExtCount =
            (nn_device_get_number_of_extensions_fn) dlsym(lib, "ANeuralNetworksDevice_getNumberOfExtensions");
    nn_get_runtime_feature_level_fn getRuntimeFeatureLevel =
            (nn_get_runtime_feature_level_fn) dlsym(lib, "ANeuralNetworks_getRuntimeFeatureLevel");

    if (!getDeviceCount || !getDevice || !deviceGetName || !deviceGetType) {
        sb_append(&out, "ERROR\tNNAPI device discovery symbols unavailable");
        jstring result = (*env)->NewStringUTF(env, out.data);
        sb_free(&out);
        return result;
    }

    int64_t runtimeLevel = getRuntimeFeatureLevel ? getRuntimeFeatureLevel() : -1;
    sb_appendf(&out, "RUNTIME\t%lld\n", (long long) runtimeLevel);

    uint32_t count = 0;
    int32_t rc = getDeviceCount(&count);
    if (rc != 0) {
        sb_appendf(&out, "ERROR\tgetDeviceCount rc=%d\n", rc);
        jstring result = (*env)->NewStringUTF(env, out.data);
        sb_free(&out);
        return result;
    }

    for (uint32_t i = 0; i < count; ++i) {
        void *device = NULL;
        rc = getDevice(i, &device);
        if (rc != 0 || !device) continue;

        const char *name = "unknown";
        const char *version = "unknown";
        int32_t type = 0;
        int64_t featureLevel = -1;
        uint32_t extCount = 0;
        int32_t hasExtCount = 0;

        deviceGetName(device, &name);
        deviceGetType(device, &type);
        if (deviceGetVersion) deviceGetVersion(device, &version);
        if (deviceGetFeatureLevel) deviceGetFeatureLevel(device, &featureLevel);
        if (deviceGetExtCount && deviceGetExtCount(device, &extCount) == 0) hasExtCount = 1;

        sb_append(&out, "DEV\t");
        sb_append_sanitized(&out, name ? name : "unknown");
        sb_appendf(&out, "\t%s\t", device_type_name(type));
        sb_append_sanitized(&out, version ? version : "unknown");
        sb_appendf(&out, "\t%lld\t%d\n", (long long) featureLevel, hasExtCount ? (int) extCount : -1);
    }

    jstring result = (*env)->NewStringUTF(env, out.data);
    sb_free(&out);
    return result;
}
