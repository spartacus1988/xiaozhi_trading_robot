#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <driver/gpio.h>
#include <esp_event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"

#define TAG "main"

// The NVS partition is only 16 KB (partitions/v2/16m.csv) and every settings
// write goes through it, so log the usage at each boot. If space runs out the
// WiFi sniffer log - the only expendable payload there - is dropped first.
static void LogNvsUsage(const char* stage) {
    nvs_stats_t stats;
    if (nvs_get_stats(NULL, &stats) != ESP_OK) {
        return;
    }
    ESP_LOGW(TAG, "NVS %s: %u/%u entries used, %u available, %u namespaces",
             stage, (unsigned)stats.used_entries, (unsigned)stats.total_entries,
             (unsigned)stats.available_entries, (unsigned)stats.namespace_count);

    static const char* kNamespaces[] = {
        "board", "mqtt", "websocket", "assets", "audio", "display",
        "network", "vendor", "wifi", "sniffer",
        "mkt_gold", "mkt_btc", "mkt_eth", "mkt_ltc", "mkt_doge",
        "mkt_trump", "mkt_nvda", "mkt_ant", "mkt_hist",
    };
    for (const char* ns : kNamespaces) {
        nvs_handle_t handle;
        if (nvs_open(ns, NVS_READONLY, &handle) == ESP_OK) {
            size_t used = 0;
            if (nvs_get_used_entry_count(handle, &used) == ESP_OK && used > 0) {
                ESP_LOGW(TAG, "NVS ns '%s': %u entries used", ns, (unsigned)used);
            }
            nvs_close(handle);
        }
    }
}

extern "C" void app_main(void)
{
    // Initialize NVS flash for WiFi configuration
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS flash to fix corruption");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    LogNvsUsage("at boot");
    // Low on space: drop the sniffer log (debug data that is recreated on
    // the next sniffer run) so settings writes stop failing. The threshold is
    // well above the crash point: with a 16 KB partition a long string needs
    // 2+ entries and a whole free page for wear leveling, so "44 entries
    // free" already failed to store the websocket token.
    nvs_stats_t stats;
    if (nvs_get_stats(NULL, &stats) == ESP_OK && stats.available_entries < 100) {
        size_t sniffer_used = 0;
        nvs_handle_t probe;
        if (nvs_open("sniffer", NVS_READONLY, &probe) == ESP_OK) {
            nvs_get_used_entry_count(probe, &sniffer_used);
            nvs_close(probe);
        }
        if (sniffer_used > 0) {
            ESP_LOGW(TAG, "NVS low on space (%u available), erasing the sniffer log (%u entries)",
                     (unsigned)stats.available_entries, (unsigned)sniffer_used);
            nvs_handle_t handle;
            if (nvs_open("sniffer", NVS_READWRITE, &handle) == ESP_OK) {
                nvs_erase_all(handle);
                nvs_commit(handle);
                nvs_close(handle);
            }
            LogNvsUsage("after reclaiming sniffer log");
        }
    }

    // Initialize and run the application
    auto& app = Application::GetInstance();
    app.Initialize();
    app.Run();  // This function runs the main event loop and never returns
}
