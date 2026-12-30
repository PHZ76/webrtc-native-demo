// rtc_json_util.c — 极简 JSON 助手实现。

#include "rtc_json_util.h"

#include <stdlib.h>
#include <string.h>

bool rtc_json_get_string(const char *json, const char *key, char *out,
                          uint32_t out_cap) {
    out[0] = '\0';
    if (json == NULL || key == NULL || out_cap == 0)
        return false;
    // 查找 "key" 键名
    char pat[64];
    const size_t key_len = strlen(key);
    if (key_len + 3 > sizeof(pat))
        return false;
    pat[0] = '"';
    memcpy(pat + 1, key, key_len);
    pat[key_len + 1] = '"';
    pat[key_len + 2] = '\0';
    const char *p = strstr(json, pat);
    if (p == NULL)
        return false;
    p += key_len + 2;
    // 跳空白 → ':' → 跳空白 → '"'
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p != ':')
        return false;
    ++p;
    while (*p == ' ' || *p == '\t')
        ++p;
    if (*p != '"')
        return false;
    ++p;
    // 逐字符反转义。
    uint32_t n = 0;
    while (*p != '\0') {
        char c = *p;
        if (c == '"') {
            out[n] = '\0';
            return true;
        }
        if (c == '\\') {
            ++p;
            if (*p == '\0')
                break;
            switch (*p) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            default:  c = *p; break; // \\ \" \/ 等原样保留后字符
            }
        }
        if (n + 1 >= out_cap) // 截断仍保证 NUL 结尾
            break;
        out[n++] = c;
        ++p;
    }
    out[n] = '\0';
    return false; // 未遇到收尾引号：按失败处理
}

uint32_t rtc_json_escape(const char *in, char *out, uint32_t out_cap) {
    uint32_t n = 0;
    for (const char *p = in; *p != '\0'; ++p) {
        const char *esc = NULL;
        switch (*p) {
        case '\\': esc = "\\\\"; break;
        case '"':  esc = "\\\""; break;
        case '\r': esc = "\\r"; break;
        case '\n': esc = "\\n"; break;
        case '\t': esc = "\\t"; break;
        default: break;
        }
        const uint32_t add = esc != NULL ? 2u : 1u;
        if (n + add >= out_cap) // 至少保留 NUL 位置
            break;
        if (esc != NULL) {
            out[n] = esc[0];
            out[n + 1] = esc[1];
        } else {
            out[n] = *p;
        }
        n += add;
    }
    out[n] = '\0';
    return n;
}

uint32_t rtc_json_put_escaped(char *out, uint32_t out_cap, const char *key,
                               const char *escaped_value) {
    // {"key":"value"} 总长 = key + value + 6 个骨架字符
    const size_t kl = strlen(key);
    const size_t vl = strlen(escaped_value);
    if ((uint64_t)kl + vl + 6 + 1 > out_cap)
        return 0;
    uint32_t n = 0;
    out[n++] = '{';
    out[n++] = '"';
    memcpy(out + n, key, kl);
    n += (uint32_t)kl;
    out[n++] = '"';
    out[n++] = ':';
    out[n++] = '"';
    memcpy(out + n, escaped_value, vl);
    n += (uint32_t)vl;
    out[n++] = '"';
    out[n++] = '}';
    out[n] = '\0';
    return n;
}

uint32_t rtc_json_put_string(char *out, uint32_t out_cap, const char *key,
                              const char *value) {
    // 转义缓冲与输出共用 out_cap 上限
    uint32_t cap = out_cap > 16 ? out_cap : 16;
    char *esc = (char *)malloc(cap);
    if (esc == NULL)
        return 0;
    rtc_json_escape(value, esc, cap);
    const uint32_t n = rtc_json_put_escaped(out, out_cap, key, esc);
    free(esc);
    return n;
}
