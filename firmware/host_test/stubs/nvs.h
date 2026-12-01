#pragma once
#include "arduino_stub.h"
#include "esp_partition.h"
// ESP-IDF's typed lookup distinguishes an absent key from an I/O failure.
using nvs_handle_t = unsigned;
#include "esp_err.h"
constexpr int ESP_ERR_NVS_NOT_FOUND = 1;
constexpr int ESP_ERR_NVS_INVALID_LENGTH = 2;
constexpr int NVS_READONLY = 0;
inline esp_err_t nvs_open(const char* name, int, nvs_handle_t* handle) {
    if (Preferences::failBegin) return ESP_FAIL;
    *handle = std::strcmp(name, "mdisc") == 0 ? 2 : 1;
    return ESP_OK;
}
inline esp_err_t nvs_get_u64(nvs_handle_t, const char* key, uint64_t* value) {
    if (Preferences::failRead64) return ESP_FAIL;
    auto found = Preferences::durable64.find(key);
    if (found == Preferences::durable64.end()) return ESP_ERR_NVS_NOT_FOUND;
    *value = found->second; return ESP_OK;
}
inline esp_err_t nvs_get_blob(nvs_handle_t handle, const char* key, void* value, size_t* len) {
    if (Preferences::failReadBytes) return ESP_FAIL;
    const auto found = Preferences::durableBytes.find(std::string(handle == 2 ? "mdisc/" : "diag/") + key);
    if (found == Preferences::durableBytes.end()) return ESP_ERR_NVS_NOT_FOUND;
    const auto& bytes = found->second;
    if (value && *len < bytes.size()) return ESP_ERR_NVS_INVALID_LENGTH;
    if (value && !bytes.empty()) std::memcpy(value, bytes.data(), bytes.size());
    *len = bytes.size();
    return ESP_OK;
}
inline void nvs_close(nvs_handle_t) {}
