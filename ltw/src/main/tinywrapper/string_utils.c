#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>

#include "string_utils.h"

#pragma GCC visibility push(hidden)

/**
 * 文件功能：字符串处理工具（gl4es 移植）。
 *
 * 提供着色器文本改写所需的查找/替换/插入/扩容/拼接等原语，供
 * shader_wrapper 使用。
 */
const char* AllSeparators = " \t\n\r.,;()[]{}-<>+*/%&\\\"'^$=!:?";

char* gl4es_resize_if_needed(char* pBuffer, int *size, int addsize);

char* gl4es_inplace_replace(char* pBuffer, int* size, const char* S, const char* D)
{
    if (!pBuffer || !S || !D) {
        fprintf(stderr, "LTW: Invalid parameters in gl4es_inplace_replace (NULL pointer)\n");
        return pBuffer;
    }
    int lS = strlen(S), lD = strlen(D);
    if (lS == 0) return pBuffer;
    long long delta = (long long)(lD - lS) * gl4es_count_string(pBuffer, S);
    if (delta > INT_MAX || delta < INT_MIN) {
        fprintf(stderr, "LTW: size overflow in gl4es_inplace_replace\n");
        return NULL;
    }
    pBuffer = gl4es_resize_if_needed(pBuffer, size, (int)delta);
    if (!pBuffer) {
        fprintf(stderr, "LTW: gl4es_resize_if_needed failed in gl4es_inplace_replace\n");
        return NULL;
    }
    char* p = pBuffer;
    while((p = strstr(p, S)))
    {
        // found an occurrence of S
        // check if good to replace, strchr also found '\0' :)
        if(strchr(AllSeparators, p[lS])!=NULL && (p==pBuffer || strchr(AllSeparators, p[-1])!=NULL)) {
            // move out rest of string
            memmove(p+lD, p+lS, strlen(p)-lS+1);
            // replace
            memcpy(p, D, strlen(D));
            // next
            p+=lD;
        } else p+=lS;
    }

    return pBuffer;
}


char * InplaceReplaceByIndex(char* pBuffer, int* size, const int startIndex, const int endIndex, const char* replacement)
{
    if (!pBuffer || !replacement) {
        fprintf(stderr, "LTW: Invalid parameters in InplaceReplaceByIndex (NULL pointer)\n");
        return pBuffer;
    }
    //SHUT_LOGD("BY INDEX: %s", replacement);
    //SHUT_LOGD("BY INDEX: %i", strlen(replacement));

    int length_difference;
    if(endIndex < startIndex)
        length_difference = strlen(replacement) + (endIndex - startIndex);
    else if(endIndex == startIndex)
        length_difference = strlen(replacement) - 1; // The initial char gets replaced
    else
        length_difference = strlen(replacement) - (endIndex - startIndex); // Can be negative if repl is smaller

    pBuffer = gl4es_resize_if_needed(pBuffer, size, length_difference);
    if (!pBuffer) {
        fprintf(stderr, "LTW: gl4es_resize_if_needed failed in InplaceReplaceByIndex\n");
        return NULL;
    }
    //SHUT_LOGD("BEFORE MOVING: \n%s", pBuffer);
    // Move the end of the string
    memmove(pBuffer + startIndex + strlen(replacement) , pBuffer + endIndex + 1, strlen(pBuffer) - endIndex + 1);
    //SHUT_LOGD("AFTER MOVING 1: \n%s", pBuffer);

    // Insert the replacement
    memcpy(pBuffer + startIndex, replacement, strlen(replacement));
    //strncpy(pBuffer + startIndex, replacement, strlen(replacement));
    //SHUT_LOGD("AFTER MOVING 2: \n%s", pBuffer);

    return pBuffer;
}

/**
 * Insert the string at the index, pushing "every chars to the right"
 * @param source The shader as a string
 * @param sourceLength The ALLOCATED length of the shader
 * @param insertPoint The index at which the string is inserted.
 * @param insertedString The string to insert
 * @return The shader as a string, maybe in a different memory location
 */
char * InplaceInsertByIndex(char * source, int *sourceLength, const int insertPoint, const char *insertedString){
    if (!source || !insertedString) {
        fprintf(stderr, "LTW: Invalid parameters in InplaceInsertByIndex (NULL pointer)\n");
        return source;
    }
    int insertLength = strlen(insertedString);
    source = gl4es_resize_if_needed(source, sourceLength, insertLength);
    if (!source) {
        fprintf(stderr, "LTW: gl4es_resize_if_needed failed in InplaceInsertByIndex\n");
        return NULL;
    }
    memmove(source + insertPoint + insertLength,  source + insertPoint, strlen(source) - insertPoint + 1);
    memcpy(source + insertPoint, insertedString, insertLength);

    return source;
}

char* gl4es_inplace_insert(char* pBuffer, const char* S, char* master, int* size)
{
    if (!pBuffer || !S || !master) {
        fprintf(stderr, "LTW: Invalid parameters in gl4es_inplace_insert (NULL pointer)\n");
        return master;
    }
    char* m = gl4es_resize_if_needed(master, size, strlen(S));
    if (!m) {
        fprintf(stderr, "LTW: gl4es_resize_if_needed failed in gl4es_inplace_insert\n");
        return NULL;
    }
    if(m!=master) {
        pBuffer += (m-master);
        master = m;
    }
    char* p = pBuffer;
    int lS = strlen(S), ll = strlen(pBuffer);
    memmove(p+lS, p, ll+1);
    memcpy(p, S, lS);

    return master;
}

char* gl4es_getline(char* pBuffer, int num)
{
    char *p = pBuffer;
    while(num-- && (p=strstr(p, "\n"))) p+=strlen("\n");
    return (p)?p:pBuffer;
}

int gl4es_countline(const char* pBuffer)
{
    int n=0;
    const char* p = pBuffer;
    while((p=strstr(p, "\n"))) {
        p+=strlen("\n");
        n++;
    }
    return n;
}

int gl4es_getline_for(const char* pBuffer, const char* S)
{
    int n=0;
    const char* p = pBuffer;
    const char* end = gl4es_find_string(pBuffer, S);
    if(!end)
        return 0;
    while((p=strstr(p, "\n"))) {
        p+=strlen("\n");
        n++;
        if(p>=end)
            return n;
    }
    return n;
}

int gl4es_count_string(const char* pBuffer, const char* S)
{
    const char* p = pBuffer;
    int lS = strlen(S);
    if (lS == 0) return 0;
    int n = 0;
    while((p = strstr(p, S)))
    {
        // found an occurrence of S
        // check if good to count, strchr also found '\0' :)
        if(strchr(AllSeparators, p[lS])!=NULL && (p==pBuffer || strchr(AllSeparators, p[-1])!=NULL))
            n++;
        p+=lS;
    }
    return n;
}

const char* gl4es_find_string(const char* pBuffer, const char* S)
{
    const char* p = pBuffer;
    int lS = strlen(S);
    if (lS == 0) return NULL;
    while((p = strstr(p, S)))
    {
        // found an occurrence of S
        // check if good to count, strchr also found '\0' :)
        if(strchr(AllSeparators, p[lS])!=NULL && (p==pBuffer || strchr(AllSeparators, p[-1])!=NULL))
            return p;
        p+=lS;
    }
    return NULL;
}

char* gl4es_find_string_nc(char* pBuffer, const char* S)
{
    char* p = pBuffer;
    int lS = strlen(S);
    if (lS == 0) return NULL;
    while((p = strstr(p, S)))
    {
        // found an occurrence of S
        // check if good to count, strchr also found '\0' :)
        if(strchr(AllSeparators, p[lS])!=NULL && (p==pBuffer || strchr(AllSeparators, p[-1])!=NULL))
            return p;
        p+=lS;
    }
    return NULL;
}

char* gl4es_resize_if_needed(char* pBuffer, int *size, int addsize) {
    if (!pBuffer || !size) {
        fprintf(stderr, "LTW: Invalid parameters in gl4es_resize_if_needed (NULL pointer)\n");
        return NULL;
    }
    if (*size < 0) {
        fprintf(stderr, "LTW: Invalid size parameters in gl4es_resize_if_needed\n");
        return NULL;
    }
    int current_size = *size;
    size_t str_len = strlen(pBuffer);

    // 支持负 addsize（缩短替换）：计算新的字符串长度（含结尾 NUL），
    // 只要求结果长度合法；缩短时无需 realloc，缓冲容量保持原值。
    if (str_len > (size_t)INT_MAX - 1) {
        fprintf(stderr, "LTW: Shader string too large in gl4es_resize_if_needed\n");
        return NULL;
    }
    long long newsize_ll = (long long)str_len + (long long)addsize + 1;
    if (newsize_ll <= 0 || newsize_ll > INT_MAX) {
        fprintf(stderr, "LTW: Invalid size parameters in gl4es_resize_if_needed\n");
        return NULL;
    }
    int newsize = (int)newsize_ll;

    if (newsize > current_size) {
        // Optimize: Pre-allocate extra space to reduce frequent realloc calls
        // Use exponential growth strategy (1.5x or 2x) for better amortized performance
        long long growth_size = (long long)current_size + (current_size >> 1); // 1.5x growth
        if (growth_size < newsize) {
            growth_size = newsize;
        }
        // Ensure minimum growth of 256 bytes to avoid tiny allocations
        if (growth_size - current_size < 256) {
            growth_size = (long long)current_size + 256;
        }
        // 最终溢出/上限检查
        if (growth_size < newsize) {
            growth_size = newsize;
        }
        if (growth_size < current_size || growth_size > INT_MAX) {
            fprintf(stderr, "LTW: Integer overflow in gl4es_resize_if_needed (final check)\n");
            return NULL;
        }
        char* new_ptr = (char*)realloc(pBuffer, (size_t)growth_size);
        if (!new_ptr) {
            // realloc failed, log error and return NULL to indicate failure
            fprintf(stderr, "LTW: Failed to reallocate buffer in gl4es_resize_if_needed (requested %d bytes)\n", (int)growth_size);
            return NULL;
        }
        pBuffer = new_ptr;
        *size = (int)growth_size;
    }
    return pBuffer;
}

char* gl4es_append(char* pBuffer, int* size, const char* S) {
    if (!pBuffer || !S) {
        fprintf(stderr, "LTW: Invalid parameters in gl4es_append (NULL pointer)\n");
        return pBuffer;
    }
    char* p = pBuffer;
    p = gl4es_resize_if_needed(pBuffer, size, strlen(S));
    if (!p) {
        fprintf(stderr, "LTW: gl4es_resize_if_needed failed in gl4es_append\n");
        return NULL;
    }
    strcat(p, S);
    return p;
}

static int gl4es_is_blank(char c)  {
    switch(c) {
        case ' ':
        case '\t':
        case '\n':
        case '\r':
        case ':':
        case ',':
        case ';':
        case '/':
            return 1;
        default:
            return 0;
    }
}

int isDigit(char value){
    return (value >= '0' && value <= '9');
}

int isValidFunctionName(char value){
    return ((value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value == '_'));
}

char* gl4es_str_next(char *pBuffer, const char* S) {
    if(!pBuffer) return NULL;
    char *p = strstr(pBuffer, S);
    return p ? p : NULL;
}

char* gl4es_next_str(char* pBuffer) {
    if(!pBuffer) return NULL;
    while(gl4es_is_blank(*pBuffer))
        ++pBuffer;
    return pBuffer;
}

char* gl4es_prev_str(char* Str, char* pBuffer) {
    if(!pBuffer) return NULL;
    if(pBuffer == Str)
        return Str;
    // go to previous non blank
    do {
        --pBuffer;
    } while(gl4es_is_blank(*pBuffer) && (pBuffer!=Str));
    // go to blank
    while((pBuffer!=Str) && !gl4es_is_blank(*(pBuffer-1)))
        --pBuffer;
    return pBuffer;
}

char* gl4es_next_blank(char* pBuffer) {
    if(!pBuffer) return NULL;
    while(!gl4es_is_blank(*pBuffer))
        ++pBuffer;
    return pBuffer;
}

char* gl4es_next_line(char* pBuffer) {
    if(!pBuffer) return NULL;
    while(*pBuffer && *pBuffer!='\n')
        ++pBuffer;
    return pBuffer;
}

const char* gl4es_get_next_str(char* pBuffer) {
    static char buff[100] = {0};
    buff[0] = '\0';
    if(!pBuffer) return NULL;
    char* p1 = gl4es_next_str(pBuffer);
    if(!p1) return buff;
    char* p2 = gl4es_next_blank(p1);
    if(!p2) return buff;
    int i=0;
    while(p1!=p2 && i<99)
        buff[i++] = *(p1++);
    buff[i] = '\0';
    return buff;
}

int gl4es_countstring_simple(char* pBuffer, const char* S)
{
    char* p = pBuffer;
    int lS = strlen(S);
    if (lS == 0) return 0;
    int n = 0;
    while((p = strstr(p, S)))
    {
        // found an occurrence of S
        n++;
        p+=lS;
    }
    return n;
}

char* gl4es_inplace_replace_simple(char* pBuffer, int* size, const char* S, const char* D)
{
    if (!pBuffer || !S || !D) {
        fprintf(stderr, "LTW: Invalid parameters in gl4es_inplace_replace_simple (NULL pointer)\n");
        return pBuffer;
    }
    int lS = strlen(S), lD = strlen(D);
    if (lS == 0) return pBuffer;
    long long delta = (long long)(lD - lS) * gl4es_countstring_simple(pBuffer, S);
    if (delta > INT_MAX || delta < INT_MIN) {
        fprintf(stderr, "LTW: size overflow in gl4es_inplace_replace_simple\n");
        return NULL;
    }
    pBuffer = gl4es_resize_if_needed(pBuffer, size, (int)delta);
    if (!pBuffer) {
        fprintf(stderr, "LTW: gl4es_resize_if_needed failed in gl4es_inplace_replace_simple\n");
        return NULL;
    }
    char* p = pBuffer;
    while((p = strstr(p, S)))
    {
        // found an occurrence of S
        // move out rest of string
        memmove(p+lD, p+lS, strlen(p)-lS+1);
        // replace
        memcpy(p, D, strlen(D));
        // next
        p+=lD;
    }

    return pBuffer;
}
#pragma GCC visibility pop
