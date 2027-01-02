// demo 共用 cJSON 轻量 C++ RAII 辅助头（无异常，自动释放内存）。
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "cJSON.h"

namespace xrtc_json {

struct Deleter {
    void operator()(cJSON* p) const noexcept {
        if (p != nullptr) {
            cJSON_Delete(p);
        }
    }
};

using Ptr = std::unique_ptr<cJSON, Deleter>;

inline Ptr Parse(const std::string& text) {
    return Ptr(cJSON_ParseWithLength(text.c_str(), text.size()));
}

inline Ptr Parse(const char* text) {
    return Ptr(text != nullptr ? cJSON_Parse(text) : nullptr);
}

inline Ptr CreateObject() { return Ptr(cJSON_CreateObject()); }
inline Ptr CreateArray() { return Ptr(cJSON_CreateArray()); }

inline std::string Print(const cJSON* node) {
    if (node == nullptr) {
        return "{}";
    }
    char* raw = cJSON_PrintUnformatted(node);
    if (raw == nullptr) {
        return "{}";
    }
    std::string out(raw);
    cJSON_free(raw);
    return out;
}

inline bool GetString(const cJSON* obj, const char* key, std::string* out) {
    if (!cJSON_IsObject(obj) || out == nullptr) {
        return false;
    }
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) {
        return false;
    }
    *out = item->valuestring;
    return true;
}

inline std::string GetStringOr(const cJSON* obj, const char* key,
                               const std::string& fallback = "") {
    std::string v;
    return GetString(obj, key, &v) ? v : fallback;
}

inline bool GetBool(const cJSON* obj, const char* key, bool* out) {
    if (!cJSON_IsObject(obj) || out == nullptr) {
        return false;
    }
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsBool(item)) {
        return false;
    }
    *out = cJSON_IsTrue(item) != 0;
    return true;
}

inline bool GetBoolOr(const cJSON* obj, const char* key, bool fallback) {
    bool v = fallback;
    GetBool(obj, key, &v);
    return v;
}

inline bool GetInt(const cJSON* obj, const char* key, int* out) {
    if (!cJSON_IsObject(obj) || out == nullptr) {
        return false;
    }
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    *out = item->valueint;
    return true;
}

inline int GetIntOr(const cJSON* obj, const char* key, int fallback) {
    int v = fallback;
    GetInt(obj, key, &v);
    return v;
}

inline bool GetUint(const cJSON* obj, const char* key, std::uint32_t* out) {
    if (!cJSON_IsObject(obj) || out == nullptr) {
        return false;
    }
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0.0) {
        return false;
    }
    *out = static_cast<std::uint32_t>(item->valuedouble);
    return true;
}

inline std::uint32_t GetUintOr(const cJSON* obj, const char* key,
                               std::uint32_t fallback) {
    std::uint32_t v = fallback;
    GetUint(obj, key, &v);
    return v;
}

inline const cJSON* GetArray(const cJSON* obj, const char* key) {
    if (!cJSON_IsObject(obj)) {
        return nullptr;
    }
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsArray(item) ? item : nullptr;
}

}  // namespace xrtc_json
