#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <driver/gpio.h>

#include <esp_matter.h>
#include "pc_control.h"
#include "pc_monitor.h"
#include "wifi_creds.h"
#include "lcd_display.h"
#include "shutdown_client.h"

#include <app/server/Server.h>
#include <setup_payload/OnboardingCodesUtil.h>

static const char *TAG = "app_main";

using namespace esp_matter;
using namespace esp_matter::attribute;
using namespace esp_matter::endpoint;
using namespace chip::app::Clusters;

static uint16_t s_endpoint_id = 1;

// attribute::update() による内部同期中は PRE_UPDATE コールバックでの
// コマンド実行を抑制するフラグ。
// on_state_mismatch → attribute::update → app_attribute_update_cb の
// 連鎖で PWR-SW が誤動作するのを防ぐ。
static volatile bool s_syncing_attribute = false;
static volatile bool s_vol_fetch_running = false;

static void pc_volume_fetch_task(void *arg)
{
    ESP_LOGI(TAG, "Starting PC volume sync task...");
    int volume = 100;
    bool muted = false;
    bool success = false;

    // Retry up to 12 times (spaced by 3s = 36s max) to allow Linux daemon & Wi-Fi to start up
    for (int attempt = 1; attempt <= 12; attempt++) {
        vTaskDelay(pdMS_TO_TICKS(3000));

        if (pc_get_power_state() != PC_STATE_ON) {
            ESP_LOGW(TAG, "PC is no longer ON, aborting volume sync");
            break;
        }

        esp_err_t err = shutdown_client_get_volume(&volume, &muted);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Successfully fetched PC volume: %d%% (muted=%d) on attempt %d",
                     volume, muted, attempt);
            success = true;
            break;
        }
        ESP_LOGD(TAG, "Volume fetch attempt %d failed (daemon not ready yet?), retrying in 3s...", attempt);
    }

    if (success) {
        char msg[32];
        snprintf(msg, sizeof(msg), "Vol: %d%%", volume);
        lcd_display_set_message(msg);

        // Map volume (0..100) to LevelControl CurrentLevel (0..254)
        uint8_t raw_val = (uint8_t)(((uint32_t)volume * 254 + 50) / 100);
        if (raw_val > 254) raw_val = 254;

        s_syncing_attribute = true;
        esp_matter_attr_val_t val = esp_matter_uint8(raw_val);
        esp_matter::attribute::update(s_endpoint_id, LevelControl::Id, LevelControl::Attributes::CurrentLevel::Id, &val);
        s_syncing_attribute = false;
    } else {
        ESP_LOGE(TAG, "Failed to fetch PC volume after retries");
    }

    s_vol_fetch_running = false;
    vTaskDelete(NULL);
}

static void app_trigger_pc_volume_fetch(void)
{
    if (s_vol_fetch_running) {
        ESP_LOGI(TAG, "Volume fetch task already running, skipping trigger");
        return;
    }
    s_vol_fetch_running = true;
    BaseType_t ret = xTaskCreate(pc_volume_fetch_task, "vol_fetch", 4096, NULL, 5, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create volume fetch task (ret=%d)", ret);
        s_vol_fetch_running = false;
    }
}

static void on_pc_state_change(pc_power_state_t new_state)
{
    if (new_state == PC_STATE_ON) {
        ESP_LOGI(TAG, "PC ON state detected -> triggering volume fetch");
        app_trigger_pc_volume_fetch();
    }
}

// 乖離確定時のコールバック：実態を Matter 属性に反映してユーザーへ通知する。
// システムはここで ON/OFF 操作を行わない（フェイルセーフ原則）。
static void on_state_mismatch(bool actual_on)
{
    ESP_LOGE(TAG, "PC state mismatch! actual=%s -> syncing attribute, user action required",
             actual_on ? "ON" : "OFF");
    lcd_display_set_message("State Mismatch!");
    s_syncing_attribute = true;
    esp_matter_attr_val_t val = esp_matter_bool(actual_on);
    esp_matter::attribute::update(s_endpoint_id, OnOff::Id, OnOff::Attributes::OnOff::Id, &val);
    s_syncing_attribute = false;

    if (actual_on) {
        app_trigger_pc_volume_fetch();
    }
}

#define GPIO_BOOT_BUTTON      GPIO_NUM_9
#define SHORT_PRESS_MIN_MS    50
#define FACTORY_RESET_HOLD_MS 3000

// Matter起動時のZCL初期化(NVS保存値→デフォルト値への変更)でコールバックが呼ばれ、
// PCの電源ボタンが誤押下されるのを防ぐ。WiFi接続・monitor起動完了後にtrueになる。
static volatile bool s_system_ready = false;

static void button_task(void *)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << GPIO_BOOT_BUTTON),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);

    while (true) {
        if (gpio_get_level(GPIO_BOOT_BUTTON) == 0) {
            int held_ms = 0;
            while (gpio_get_level(GPIO_BOOT_BUTTON) == 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
                held_ms += 50;
                if (held_ms >= FACTORY_RESET_HOLD_MS) {
                    break;
                }
            }

            if (held_ms >= FACTORY_RESET_HOLD_MS) {
                ESP_LOGI(TAG, "Factory reset triggered (held >= %d ms)", FACTORY_RESET_HOLD_MS);
                lcd_display_set_message("Factory Reset!");
                esp_matter::factory_reset();
            } else if (held_ms >= SHORT_PRESS_MIN_MS) {
                bool on = lcd_display_toggle_backlight();
                ESP_LOGI(TAG, "BOOT button short press: toggled display backlight -> %s", on ? "ON" : "OFF");
                while (gpio_get_level(GPIO_BOOT_BUTTON) == 0) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

#include <esp_pm.h>

static void app_power_management_init(void)
{
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm_config = {
        .max_freq_mhz = 160,
        .min_freq_mhz = 40,
        .light_sleep_enable = true
    };
    esp_err_t err = esp_pm_configure(&pm_config);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Power Management initialized: Dynamic Frequency Scaling (40-160MHz) & Auto Light Sleep enabled");
    } else {
        ESP_LOGE(TAG, "Failed to configure Power Management: %d", err);
    }
#else
    ESP_LOGW(TAG, "CONFIG_PM_ENABLE is disabled, Power Management skipped");
#endif
}

extern "C" void app_update_wifi_power_save(bool pc_on)
{
    wifi_ps_type_t ps_mode = pc_on ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM;
    esp_err_t err = esp_wifi_set_ps(ps_mode);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Wi-Fi Power Save updated to %s", pc_on ? "WIFI_PS_NONE (PC ON)" : "WIFI_PS_MIN_MODEM (PC OFF)");
    } else {
        ESP_LOGE(TAG, "Failed to update Wi-Fi Power Save: %d", err);
    }
}

static void app_event_cb(const ChipDeviceEvent *event, intptr_t arg)
{
    switch (event->Type) {
    case chip::DeviceLayer::DeviceEventType::kInterfaceIpAddressChanged:
        ESP_LOGI(TAG, "IP Address changed");
        {
            esp_netif_ip_info_t ip_info;
            esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
                char ip_str[16];
                esp_ip4addr_ntoa(&ip_info.ip, ip_str, sizeof(ip_str));
                ESP_LOGI(TAG, "STA IP: %s", ip_str);
                lcd_display_update_wifi(WIFI_STATUS_CONNECTED, ip_str);
                s_system_ready = true;
            }
        }
        break;
    case chip::DeviceLayer::DeviceEventType::kCommissioningComplete:
        ESP_LOGI(TAG, "Commissioning complete");
        lcd_display_set_message("Commissioned!");
        break;
    case chip::DeviceLayer::DeviceEventType::kFabricRemoved:
        ESP_LOGI(TAG, "Fabric removed");
        lcd_display_set_message("Fabric Removed");
        break;
    default:
        break;
    }
}

static esp_err_t app_identification_cb(identification::callback_type_t type, uint16_t endpoint_id,
                                        uint8_t effect_id, uint8_t effect_variant, void *priv_data)
{
    return ESP_OK;
}

static void volume_set_task(void *arg)
{
    uint32_t vol = (uint32_t)(uintptr_t)arg;
    esp_err_t err = shutdown_client_set_volume((uint8_t)vol);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to send volume set token to PC: %d%%", (int)vol);
    }
    vTaskDelete(NULL);
}

static void app_set_volume(uint8_t volume_pct)
{
    ESP_LOGI(TAG, "Executing volume setting to PC: %d%%", volume_pct);
    xTaskCreate(volume_set_task, "vol_set", 3072, (void *)(uintptr_t)volume_pct, 5, NULL);
}

static esp_err_t app_attribute_update_cb(attribute::callback_type_t type, uint16_t endpoint_id,
                                          uint32_t cluster_id, uint32_t attribute_id,
                                          esp_matter_attr_val_t *val, void *priv_data)
{
    if (type != PRE_UPDATE) {
        return ESP_OK;
    }

    if (cluster_id == OnOff::Id && attribute_id == OnOff::Attributes::OnOff::Id) {
        if (!s_system_ready || s_syncing_attribute) {
            ESP_LOGW(TAG, "Ignoring OnOff update (ready=%d syncing=%d val=%d)",
                     s_system_ready, s_syncing_attribute, val->val.b);
            return ESP_OK;
        }
        esp_err_t err = pc_execute_command(val->val.b);
        if (err == ESP_OK) {
            pc_monitor_notify_command(val->val.b);
            lcd_display_set_message(val->val.b ? "Cmd: Turn ON" : "Cmd: Received");
        }
        return err;
    } else if (cluster_id == LevelControl::Id && attribute_id == LevelControl::Attributes::CurrentLevel::Id) {
        if (!s_system_ready || s_syncing_attribute) {
            ESP_LOGW(TAG, "Ignoring LevelControl update (system not ready or internal sync)");
            return ESP_OK;
        }
        uint8_t raw_val = val->val.u8;
        uint8_t volume_pct = (uint8_t)(((uint32_t)raw_val * 100) / 254);
        if (volume_pct > 100) {
            volume_pct = 100;
        }
        ESP_LOGI(TAG, "Volume change received from Matter: raw=%d (%d%%)", raw_val, volume_pct);

        char msg[32];
        snprintf(msg, sizeof(msg), "Vol: %d%%", volume_pct);
        lcd_display_set_message(msg);

        app_set_volume(volume_pct);
        return ESP_OK;
    }

    return ESP_OK;
}

static void store_wifi_credentials(void)
{
    nvs_handle_t nvs;
    if (nvs_open_from_partition("nvs", "chip-config", NVS_READWRITE, &nvs) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open chip-config namespace");
        return;
    }

    char existing_ssid[64] = {};
    char existing_pass[64] = {};
    size_t ssid_len = sizeof(existing_ssid);
    size_t pass_len = sizeof(existing_pass);
    bool need_write = !(nvs_get_blob(nvs, "wifi-ssid", existing_ssid, &ssid_len) == ESP_OK
                        && ssid_len == strlen(WIFI_SSID)
                        && memcmp(existing_ssid, WIFI_SSID, ssid_len) == 0
                        && nvs_get_blob(nvs, "wifi-pass", existing_pass, &pass_len) == ESP_OK
                        && pass_len == strlen(WIFI_PASSWORD)
                        && memcmp(existing_pass, WIFI_PASSWORD, pass_len) == 0);

    if (need_write) {
        nvs_set_blob(nvs, "wifi-ssid", WIFI_SSID, strlen(WIFI_SSID));
        nvs_set_blob(nvs, "wifi-pass", WIFI_PASSWORD, strlen(WIFI_PASSWORD));
        nvs_commit(nvs);
        ESP_LOGI(TAG, "WiFi credentials written to chip-config: %s", WIFI_SSID);
    } else {
        ESP_LOGI(TAG, "WiFi credentials unchanged: %s", WIFI_SSID);
    }
    nvs_close(nvs);
}

static void ensure_unique_id(void)
{
    nvs_handle_t nvs;
    if (nvs_open_from_partition("nvs", "chip-config", NVS_READWRITE, &nvs) != ESP_OK) {
        ESP_LOGE(TAG, "ensure_unique_id: failed to open NVS");
        return;
    }
    char buf[48] = {};
    size_t len = sizeof(buf);
    bool missing = (nvs_get_str(nvs, "unique-id", buf, &len) != ESP_OK || strlen(buf) < 2);
    if (missing) {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(buf, sizeof(buf),
                 "%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                 (uint8_t)(~mac[0]), (uint8_t)(~mac[1]),
                 (uint8_t)(~mac[2]), (uint8_t)(~mac[3]),
                 (uint8_t)(~mac[4]), (uint8_t)(~mac[5]),
                 mac[0] ^ 0x55u, mac[1] ^ 0xAAu,
                 mac[2] ^ 0x33u, mac[3] ^ 0xCCu);
        nvs_set_str(nvs, "unique-id", buf);
        nvs_commit(nvs);
        ESP_LOGI(TAG, "Generated UniqueID: %s", buf);
    } else {
        ESP_LOGI(TAG, "UniqueID exists: %s", buf);
    }
    nvs_close(nvs);
}

static void connect_wifi_station(void)
{
    wifi_config_t wifi_config = {};
    strlcpy((char *)wifi_config.sta.ssid, WIFI_SSID, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, WIFI_PASSWORD, sizeof(wifi_config.sta.password));

    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_wifi_connect();
    ESP_LOGI(TAG, "Initiated Wi-Fi connection to %s", WIFI_SSID);
}

extern "C" void app_main()
{
    nvs_flash_init();
    app_power_management_init(); // Enable Dynamic Frequency Scaling & Auto Light Sleep
    ensure_unique_id();   // Google Home が必須とする UniqueID を NVS に確保
    shutdown_client_init();   // 軽量シャットダウンクライアントの初期化
    lcd_display_init();
    lcd_display_set_message("Starting Matter...");
    pc_control_init();
    store_wifi_credentials();

    node::config_t node_config;
    node_t *node = node::create(&node_config, app_attribute_update_cb, app_identification_cb);
    if (!node) {
        ESP_LOGE(TAG, "Failed to create Matter node");
        return;
    }

    dimmable_plug_in_unit::config_t plug_config;
    plug_config.on_off.on_off = (pc_get_power_state() == PC_STATE_ON);
    plug_config.level_control.current_level = 254; // デフォルトレベル/音量: 100% (254/254)
    endpoint_t *endpoint = dimmable_plug_in_unit::create(node, &plug_config, ENDPOINT_FLAG_NONE, NULL);
    if (!endpoint) {
        ESP_LOGE(TAG, "Failed to create dimmable_plug_in_unit endpoint");
        return;
    }

    s_endpoint_id = endpoint::get_id(endpoint);
    ESP_LOGI(TAG, "Endpoint ID: %d", s_endpoint_id);

    esp_err_t err = esp_matter::start(app_event_cb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Matter: %d", err);
        return;
    }

    connect_wifi_station();

    PrintOnboardingCodes(chip::RendezvousInformationFlags(chip::RendezvousInformationFlag::kOnNetwork));

    pc_monitor_init(on_state_mismatch, on_pc_state_change);

    if (pc_get_power_state() == PC_STATE_ON) {
        app_trigger_pc_volume_fetch();
    }

    xTaskCreate(button_task, "button_task", 4096, nullptr, 1, nullptr);
}
