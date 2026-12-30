// rtc_json_util.h — 极简 JSON 助手（仅支持顶层扁平对象与字符串值）。
// 解析失败返回 false 或空串，不依赖第三方 JSON 库。

#ifndef RTC_JSON_UTIL_H_
#define RTC_JSON_UTIL_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 取顶层字符串字段值（支持 \\ \" \n \r \t 转义）；失败返回 false 且 out 置空。
bool rtc_json_get_string(const char *json, const char *key, char *out,
                          uint32_t out_cap);

// JSON 字符串转义，返回写入长度（不含 NUL）；空间不足时截断。
uint32_t rtc_json_escape(const char *in, char *out, uint32_t out_cap);

// 拼接 {"key":"value"}（value 需已转义），空间不足返回 0。
uint32_t rtc_json_put_escaped(char *out, uint32_t out_cap, const char *key,
                               const char *escaped_value);

// 拼接 {"key":"value"}（内部自动转义 value），空间不足返回 0。
uint32_t rtc_json_put_string(char *out, uint32_t out_cap, const char *key,
                              const char *value);

#ifdef __cplusplus
}
#endif

#endif // RTC_JSON_UTIL_H_
