#include "settings.h"

#include <esp_log.h>
#include <nvs_flash.h>

#define TAG "Settings"

Settings::Settings(const std::string& ns, bool read_write) : ns_(ns), read_write_(read_write) {
    nvs_open(ns.c_str(), read_write_ ? NVS_READWRITE : NVS_READONLY, &nvs_handle_);
}

Settings::~Settings() {
    if (nvs_handle_ != 0) {
        if (read_write_ && dirty_) {
            esp_err_t err = nvs_commit(nvs_handle_);
            if (err != ESP_OK) {
                // A full partition must not abort the firmware.
                ESP_LOGE(TAG, "nvs_commit for namespace %s failed: %s",
                         ns_.c_str(), esp_err_to_name(err));
            }
        }
        nvs_close(nvs_handle_);
    }
}

std::string Settings::GetString(const std::string& key, const std::string& default_value) {
    if (nvs_handle_ == 0) {
        return default_value;
    }

    size_t length = 0;
    if (nvs_get_str(nvs_handle_, key.c_str(), nullptr, &length) != ESP_OK) {
        return default_value;
    }

    std::string value;
    value.resize(length);
    if (nvs_get_str(nvs_handle_, key.c_str(), value.data(), &length) != ESP_OK) {
        return default_value;
    }
    while (!value.empty() && value.back() == '\0') {
        value.pop_back();
    }
    return value;
}

void Settings::SetString(const std::string& key, const std::string& value) {
    if (read_write_) {
        // Never ESP_ERROR_CHECK here: when the partition runs out of space the
        // write is dropped and logged instead of aborting the whole firmware
        // (the boot-time diagnostics in main.cc show the NVS usage).
        esp_err_t err = nvs_set_str(nvs_handle_, key.c_str(), value.c_str());
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SetString %s/%s failed: %s",
                     ns_.c_str(), key.c_str(), esp_err_to_name(err));
            return;
        }
        dirty_ = true;
    } else {
        ESP_LOGW(TAG, "Namespace %s is not open for writing", ns_.c_str());
    }
}

int32_t Settings::GetInt(const std::string& key, int32_t default_value) {
    if (nvs_handle_ == 0) {
        return default_value;
    }

    int32_t value;
    if (nvs_get_i32(nvs_handle_, key.c_str(), &value) != ESP_OK) {
        return default_value;
    }
    return value;
}

void Settings::SetInt(const std::string& key, int32_t value) {
    if (read_write_) {
        // Like SetString: a full partition drops the write instead of
        // aborting the whole firmware (the crash-on-volume-change bug).
        esp_err_t err = nvs_set_i32(nvs_handle_, key.c_str(), value);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SetInt %s/%s failed: %s",
                     ns_.c_str(), key.c_str(), esp_err_to_name(err));
            return;
        }
        dirty_ = true;
    } else {
        ESP_LOGW(TAG, "Namespace %s is not open for writing", ns_.c_str());
    }
}

bool Settings::GetBool(const std::string& key, bool default_value) {
    if (nvs_handle_ == 0) {
        return default_value;
    }

    uint8_t value;
    if (nvs_get_u8(nvs_handle_, key.c_str(), &value) != ESP_OK) {
        return default_value;
    }
    return value != 0;
}

void Settings::SetBool(const std::string& key, bool value) {
    if (read_write_) {
        esp_err_t err = nvs_set_u8(nvs_handle_, key.c_str(), value ? 1 : 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "SetBool %s/%s failed: %s",
                     ns_.c_str(), key.c_str(), esp_err_to_name(err));
            return;
        }
        dirty_ = true;
    } else {
        ESP_LOGW(TAG, "Namespace %s is not open for writing", ns_.c_str());
    }
}

void Settings::EraseKey(const std::string& key) {
    if (read_write_) {
        auto ret = nvs_erase_key(nvs_handle_, key.c_str());
        if (ret != ESP_ERR_NVS_NOT_FOUND && ret != ESP_OK) {
            ESP_LOGE(TAG, "EraseKey %s/%s failed: %s",
                     ns_.c_str(), key.c_str(), esp_err_to_name(ret));
        }
    } else {
        ESP_LOGW(TAG, "Namespace %s is not open for writing", ns_.c_str());
    }
}

void Settings::EraseAll() {
    if (read_write_) {
        esp_err_t err = nvs_erase_all(nvs_handle_);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "EraseAll %s failed: %s",
                     ns_.c_str(), esp_err_to_name(err));
        }
    } else {
        ESP_LOGW(TAG, "Namespace %s is not open for writing", ns_.c_str());
    }
}
