#pragma once

#include <nvs_handle.hpp>

#include <expected>

#include "touch_guard.h"

inline constexpr char kCoreS3TouchNamespace[] = "cores3_touch";

// Only a missing namespace/key means v0. Settings::GetInt also returns its
// fallback on I/O errors, which could reset an already migrated user's choices.
inline std::expected<int32_t, esp_err_t> ReadCoreS3TouchConfigVersion() {
    esp_err_t err = ESP_FAIL;
    auto touch = nvs::open_nvs_handle(kCoreS3TouchNamespace, NVS_READONLY, &err);
    int32_t version = 0;
    if (touch) {
        err = touch->get_item(kCoreS3TouchConfigVersionKey, version);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return 0;
    }
    if (err != ESP_OK) {
        return std::unexpected(err);
    }
    return version;
}

// Keep the original version (< 2, including absent) as the retry marker. NVS
// may persist individual sets before commit(), so even *setting* the final
// version must wait until both namespaces have committed successfully.
inline bool CommitCoreS3TouchMigration(const CoreS3ResolvedTouchConfig& config) {
    if (!config.migrated) {
        return true;
    }

    auto touch = nvs::open_nvs_handle(kCoreS3TouchNamespace, NVS_READWRITE);
    if (!touch || touch->set_string("touch_mode", TouchChatModeToString(config.mode)) != ESP_OK ||
        touch->set_item("long_press_ms", config.long_press_ms) != ESP_OK ||
        touch->set_item("edge_margin_x", config.edge_margin_x) != ESP_OK ||
        touch->set_item("edge_margin_y", config.edge_margin_y) != ESP_OK ||
        touch->commit() != ESP_OK) {
        return false;
    }

    if (config.should_sync_default_ambient_wake) {
        auto audio = nvs::open_nvs_handle("audio", NVS_READWRITE);
        if (!audio || audio->set_string("ambient_mode", "ambient_wake") != ESP_OK ||
            audio->commit() != ESP_OK) {
            return false;
        }
    }

    return touch->set_item(kCoreS3TouchConfigVersionKey, config.config_version) == ESP_OK &&
           touch->commit() == ESP_OK;
}
