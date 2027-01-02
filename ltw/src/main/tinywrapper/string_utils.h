#ifndef _GL4ES_STRING_UTILS_H_
#define _GL4ES_STRING_UTILS_H_

/**
 * 文件功能：着色器文本替换原语（只保留 shader_wrapper 使用的接口）。
 */
int gl4es_countstring_simple(const char* pBuffer, const char* S);
char* gl4es_inplace_replace_simple(char* pBuffer, int* size, const char* S, const char* D);
char* InplaceReplaceByIndex(char* pBuffer, int* size, int startIndex, int endIndex, const char* replacement);
char* InplaceInsertByIndex(char* source, int* sourceLength, int insertPoint, const char* insertedString);

#endif // _GL4ES_STRING_UTILS_H_
