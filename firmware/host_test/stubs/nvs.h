#pragma once
#include "arduino_stub.h"
#include "esp_partition.h"
// ESP-IDF's typed lookup distinguishes an absent key from an I/O failure.
using nvs_handle_t = unsigned;
#include "esp_err.h"
constexpr int ESP_ERR_NVS_NOT_FOUND = 1;
constexpr int NVS_READONLY = 0;
inline esp_err_t nvs_open(const char* ns, int mode, nvs_handle_t* handle) {
    if (Preferences::failBegin) return ESP_FAIL;
    if (g_nvsBackend) return g_nvsBackend->nvsOpen(ns, mode, *handle);
    *handle = 1; return ESP_OK;
}
inline esp_err_t nvs_get_u64(nvs_handle_t handle, const char* key, uint64_t* value) {
    if (Preferences::failRead64) return ESP_FAIL;
    if (g_nvsBackend) return g_nvsBackend->nvsGetU64(handle, key, *value);
    auto found = Preferences::durable64.find(key);
    if (found == Preferences::durable64.end()) return ESP_ERR_NVS_NOT_FOUND;
    *value = found->second; return ESP_OK;
}
inline void nvs_close(nvs_handle_t handle) {
    if (g_nvsBackend) g_nvsBackend->nvsClose(handle);
}
