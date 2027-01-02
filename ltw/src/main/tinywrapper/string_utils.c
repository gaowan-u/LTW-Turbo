#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>

#include "string_utils.h"

#pragma GCC visibility push(hidden)

/**
 * 文件功能：着色器文本替换原语（精简后只保留 shader_wrapper 使用的最小集合）。
 */

static char* ltw_resize_if_needed(char* pBuffer, int* size, int addsize) {
    if (!pBuffer || !size) {
        fprintf(stderr, "LTW: Invalid parameters in string resize (NULL pointer)\n");
        return NULL;
    }
    if (*size < 0) {
        fprintf(stderr, "LTW: Invalid size parameters in string resize\n");
        return NULL;
    }
    int current_size = *size;
    size_t str_len = strlen(pBuffer);
    if (str_len > (size_t)INT_MAX - 1) {
        fprintf(stderr, "LTW: Shader string too large in string resize\n");
        return NULL;
    }
    long long newsize_ll = (long long)str_len + (long long)addsize + 1;
    if (newsize_ll <= 0 || newsize_ll > INT_MAX) {
        fprintf(stderr, "LTW: Invalid size parameters in string resize\n");
        return NULL;
    }
    int newsize = (int)newsize_ll;

    if (newsize > current_size) {
        long long growth_size = (long long)current_size + (current_size >> 1);
        if (growth_size < newsize) growth_size = newsize;
        if (growth_size - current_size < 256) {
            growth_size = (long long)current_size + 256;
        }
        if (growth_size < newsize) growth_size = newsize;
        if (growth_size < current_size || growth_size > INT_MAX) {
            fprintf(stderr, "LTW: Integer overflow in string resize\n");
            return NULL;
        }
        char* new_ptr = (char*)realloc(pBuffer, (size_t)growth_size);
        if (!new_ptr) {
            fprintf(stderr, "LTW: Failed to reallocate string buffer\n");
            return NULL;
        }
        pBuffer = new_ptr;
        *size = (int)growth_size;
    }
    return pBuffer;
}

int gl4es_countstring_simple(const char* pBuffer, const char* S)
{
    if (!pBuffer || !S) return 0;
    size_t lS = strlen(S);
    if (lS == 0) return 0;
    const char* p = pBuffer;
    int n = 0;
    while ((p = strstr(p, S)) != NULL) {
        n++;
        p += lS;
    }
    return n;
}

char* gl4es_inplace_replace_simple(char* pBuffer, int* size, const char* S, const char* D)
{
    if (!pBuffer || !S || !D) {
        fprintf(stderr, "LTW: Invalid parameters in gl4es_inplace_replace_simple (NULL pointer)\n");
        return pBuffer;
    }
    int lS = (int)strlen(S);
    int lD = (int)strlen(D);
    if (lS == 0) return pBuffer;
    long long delta = (long long)(lD - lS) * gl4es_countstring_simple(pBuffer, S);
    if (delta > INT_MAX || delta < INT_MIN) {
        fprintf(stderr, "LTW: size overflow in gl4es_inplace_replace_simple\n");
        return NULL;
    }
    pBuffer = ltw_resize_if_needed(pBuffer, size, (int)delta);
    if (!pBuffer) {
        fprintf(stderr, "LTW: string resize failed in gl4es_inplace_replace_simple\n");
        return NULL;
    }
    char* p = pBuffer;
    while ((p = strstr(p, S)) != NULL) {
        memmove(p + lD, p + lS, strlen(p) - (size_t)lS + 1);
        memcpy(p, D, (size_t)lD);
        p += lD;
    }
    return pBuffer;
}

char* InplaceReplaceByIndex(char* pBuffer, int* size, int startIndex, int endIndex,
                            const char* replacement)
{
    if (!pBuffer || !replacement) {
        fprintf(stderr, "LTW: Invalid parameters in InplaceReplaceByIndex (NULL pointer)\n");
        return pBuffer;
    }
    int repl_len = (int)strlen(replacement);
    int length_difference;
    if (endIndex < startIndex)
        length_difference = repl_len + (endIndex - startIndex);
    else if (endIndex == startIndex)
        length_difference = repl_len - 1;
    else
        length_difference = repl_len - (endIndex - startIndex);
    pBuffer = ltw_resize_if_needed(pBuffer, size, length_difference);
    if (!pBuffer) {
        fprintf(stderr, "LTW: string resize failed in InplaceReplaceByIndex\n");
        return NULL;
    }
    size_t tail = strlen(pBuffer) - (size_t)endIndex + 1;
    memmove(pBuffer + startIndex + repl_len, pBuffer + endIndex + 1, tail);
    memcpy(pBuffer + startIndex, replacement, (size_t)repl_len);
    return pBuffer;
}

char* InplaceInsertByIndex(char* source, int* sourceLength, int insertPoint,
                           const char* insertedString)
{
    if (!source || !insertedString) {
        fprintf(stderr, "LTW: Invalid parameters in InplaceInsertByIndex (NULL pointer)\n");
        return source;
    }
    int insertLength = (int)strlen(insertedString);
    source = ltw_resize_if_needed(source, sourceLength, insertLength);
    if (!source) {
        fprintf(stderr, "LTW: string resize failed in InplaceInsertByIndex\n");
        return NULL;
    }
    memmove(source + insertPoint + insertLength, source + insertPoint,
            strlen(source) - (size_t)insertPoint + 1);
    memcpy(source + insertPoint, insertedString, (size_t)insertLength);
    return source;
}
#pragma GCC visibility pop
