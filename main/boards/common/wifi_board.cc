#include "wifi_board.h"

#include "display.h"
#include "application.h"
#include "system_info.h"
#include "settings.h"
#include "assets/lang_config.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <memory>
#include <esp_network.h>
#include <esp_log.h>

#include <font_awesome.h>
#include <esp_netif.h>
#include <wifi_station.h>
#include <wifi_configuration_ap.h>
#include <ssid_manager.h>
#include "afsk_demod.h"

static const char *TAG = "WifiBoard";

namespace {

void ApplyStaNetworkConfig(bool dns_only = false) {
    esp_netif_t* sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta_netif == nullptr) {
        return;
    }

    Settings netcfg("netcfg", false);
    // Mặc định dùng DHCP tự động cho cả bản 16MB và 4MB để cắm bất kỳ mạng Wi-Fi / 4G Hotspot nào cũng ra Internet ngay
    // (Ai cần cố định IP nội bộ vẫn có thể bật IP Tĩnh trực tiếp trên trang Web :8080)
    int default_static = 0;
    int use_static = netcfg.GetInt("use_static", default_static);
    if (use_static == 0) {
        if (!dns_only) {
            esp_netif_dhcpc_start(sta_netif);
            ESP_LOGI(TAG, "Network mode: DHCP client enabled");
        } else {
            // Bổ sung DNS dự phòng 8.8.8.8 sau khi nhận DHCP phòng trường hợp DNS của modem Wi-Fi bị treo
            esp_netif_dns_info_t dns_backup = {};
            dns_backup.ip.type = ESP_IPADDR_TYPE_V4;
            if (esp_netif_str_to_ip4("8.8.8.8", &dns_backup.ip.u_addr.ip4) == ESP_OK) {
                ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_BACKUP, &dns_backup));
            }
        }
        return;
    }

    std::string ip_str   = netcfg.GetString("ip",   "192.168.1.232");
    std::string gw_str   = netcfg.GetString("gw",   "192.168.1.241");
    std::string mask_str = netcfg.GetString("mask", "255.255.255.0");
    std::string dns1_str = netcfg.GetString("dns1", "8.8.8.8");
    std::string dns2_str = netcfg.GetString("dns2", "8.8.4.4");

    if (!dns_only) {
        esp_err_t stop_err = esp_netif_dhcpc_stop(sta_netif);
        if (stop_err != ESP_OK && stop_err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
            ESP_LOGW(TAG, "esp_netif_dhcpc_stop returned 0x%x", stop_err);
        }

        esp_netif_ip_info_t ip_info = {};
        if (esp_netif_str_to_ip4(ip_str.c_str(), &ip_info.ip) == ESP_OK &&
            esp_netif_str_to_ip4(gw_str.c_str(), &ip_info.gw) == ESP_OK &&
            esp_netif_str_to_ip4(mask_str.c_str(), &ip_info.netmask) == ESP_OK) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_set_ip_info(sta_netif, &ip_info));
        } else {
            ESP_LOGE(TAG, "Invalid static IP config (%s / %s / %s), falling back to DHCP",
                     ip_str.c_str(), gw_str.c_str(), mask_str.c_str());
            esp_netif_dhcpc_start(sta_netif);
            return;
        }
    }

    esp_netif_dns_info_t dns_main = {};
    dns_main.ip.type = ESP_IPADDR_TYPE_V4;
    if (esp_netif_str_to_ip4(dns1_str.c_str(), &dns_main.ip.u_addr.ip4) == ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_MAIN, &dns_main));
    }

    esp_netif_dns_info_t dns_backup = {};
    dns_backup.ip.type = ESP_IPADDR_TYPE_V4;
    if (esp_netif_str_to_ip4(dns2_str.c_str(), &dns_backup.ip.u_addr.ip4) == ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_BACKUP, &dns_backup));
    }

    ESP_LOGI(TAG, "Static IP configured: IP=%s, GW=%s, Mask=%s, DNS=%s / %s",
             ip_str.c_str(), gw_str.c_str(), mask_str.c_str(), dns1_str.c_str(), dns2_str.c_str());
}

}  // namespace

WifiBoard::WifiBoard() {
    Settings settings("wifi", true);
    wifi_config_mode_ = settings.GetInt("force_ap") == 1;
    if (wifi_config_mode_) {
        ESP_LOGI(TAG, "force_ap is set to 1, reset to 0");
        settings.SetInt("force_ap", 0);
    }
}

std::string WifiBoard::GetBoardType() {
    return "wifi";
}

void WifiBoard::EnterWifiConfigMode() {
    auto& application = Application::GetInstance();
    application.SetDeviceState(kDeviceStateWifiConfiguring);

    auto& wifi_ap = WifiConfigurationAp::GetInstance();
    wifi_ap.SetLanguage(Lang::CODE);
    wifi_ap.SetSsidPrefix("TienHuyIoT");
    wifi_ap.Start();

    // 等待 1.5 秒显示开发板信息
    vTaskDelay(pdMS_TO_TICKS(1500));

    // 显示 WiFi 配置 AP 的 SSID 和 Web 服务器 URL
    std::string hint = Lang::Strings::CONNECT_TO_HOTSPOT;
    hint += wifi_ap.GetSsid();
    hint += Lang::Strings::ACCESS_VIA_BROWSER;
    hint += wifi_ap.GetWebServerUrl();
    hint += "\n\n";
    
    // 播报配置 WiFi 的提示
    application.Alert(Lang::Strings::WIFI_CONFIG_MODE, hint.c_str(), "gear", Lang::Sounds::OGG_WIFICONFIG);

    #if CONFIG_USE_ACOUSTIC_WIFI_PROVISIONING
    auto display = Board::GetInstance().GetDisplay();
    auto codec = Board::GetInstance().GetAudioCodec();
    int channel = 1;
    if (codec) {
        channel = codec->input_channels();
    }
    ESP_LOGI(TAG, "Start receiving WiFi credentials from audio, input channels: %d", channel);
    audio_wifi_config::ReceiveWifiCredentialsFromAudio(&application, &wifi_ap, display, channel);
    #endif
    
    // Wait forever until reset after configuration (nhắc lại qua loa mỗi 35s nếu đang ở chế độ chờ cấu hình Wi-Fi không màn hình)
    int remind_ticks = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        remind_ticks++;
        if (remind_ticks % 7 == 0 && application.GetDeviceState() == kDeviceStateWifiConfiguring) {
            application.PlaySound(Lang::Sounds::OGG_WIFICONFIG);
        }
    }
}

void WifiBoard::StartNetwork() {
    // User can press BOOT button while starting to enter WiFi configuration mode
    if (wifi_config_mode_) {
        EnterWifiConfigMode();
        return;
    }

    // If no WiFi SSID is configured, enter WiFi configuration mode
    auto& ssid_manager = SsidManager::GetInstance();
    auto ssid_list = ssid_manager.GetSsidList();
    if (ssid_list.empty()) {
        wifi_config_mode_ = true;
        EnterWifiConfigMode();
        return;
    }

    auto& wifi_station = WifiStation::GetInstance();
    auto announced_connecting = std::make_shared<bool>(false);
    wifi_station.OnScanBegin([this, announced_connecting]() {
        auto display = Board::GetInstance().GetDisplay();
        display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
        if (!(*announced_connecting)) {
            *announced_connecting = true;
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_WIFI_CONNECTING);
        }
    });
    wifi_station.OnConnect([this, announced_connecting](const std::string& ssid) {
        ApplyStaNetworkConfig(false);
        auto display = Board::GetInstance().GetDisplay();
        std::string notification = Lang::Strings::CONNECT_TO;
        notification += ssid;
        notification += "...";
        display->ShowNotification(notification.c_str(), 30000);
        if (!(*announced_connecting)) {
            *announced_connecting = true;
            Application::GetInstance().PlaySound(Lang::Sounds::OGG_WIFI_CONNECTING);
        }
    });
    wifi_station.OnConnected([this](const std::string& ssid) {
        ApplyStaNetworkConfig(true);
        auto display = Board::GetInstance().GetDisplay();
        std::string notification = Lang::Strings::CONNECTED_TO;
        notification += ssid;
        display->ShowNotification(notification.c_str(), 30000);
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_WIFI_CONNECTED);
        
        // Debug log: Print IP address when WiFi connected
        std::string ip_address = WifiStation::GetInstance().GetIpAddress();
        ESP_LOGI(TAG, "WiFi connected successfully - SSID: %s, IP Address: %s", ssid.c_str(), ip_address.c_str());
    });
    wifi_station.Start();
    ApplyStaNetworkConfig(false);

    // Try to connect to WiFi, if failed, launch the WiFi configuration AP
    if (!wifi_station.WaitForConnected(60 * 1000)) {
        wifi_station.Stop();
        wifi_config_mode_ = true;
        EnterWifiConfigMode();
        return;
    }
}

NetworkInterface* WifiBoard::GetNetwork() {
    static EspNetwork network;
    return &network;
}

const char* WifiBoard::GetNetworkStateIcon() {
    if (wifi_config_mode_) {
        return FONT_AWESOME_WIFI;
    }
    auto& wifi_station = WifiStation::GetInstance();
    if (!wifi_station.IsConnected()) {
        return FONT_AWESOME_WIFI_SLASH;
    }
    int8_t rssi = wifi_station.GetRssi();
    if (rssi >= -60) {
        return FONT_AWESOME_WIFI;
    } else if (rssi >= -70) {
        return FONT_AWESOME_WIFI_FAIR;
    } else {
        return FONT_AWESOME_WIFI_WEAK;
    }
}

std::string WifiBoard::GetBoardJson() {
    // Set the board type for OTA
    auto& wifi_station = WifiStation::GetInstance();
    std::string board_json = R"({)";
    board_json += R"("type":")" + std::string(BOARD_TYPE) + R"(",)";
    board_json += R"("name":")" + std::string(BOARD_NAME) + R"(",)";
    if (!wifi_config_mode_) {
        board_json += R"("ssid":")" + wifi_station.GetSsid() + R"(",)";
        board_json += R"("rssi":)" + std::to_string(wifi_station.GetRssi()) + R"(,)";
        board_json += R"("channel":)" + std::to_string(wifi_station.GetChannel()) + R"(,)";
        board_json += R"("ip":")" + wifi_station.GetIpAddress() + R"(",)";
    }
    board_json += R"("mac":")" + SystemInfo::GetMacAddress() + R"(")";
    board_json += R"(})";
    return board_json;
}

void WifiBoard::SetPowerSaveMode(bool enabled) {
    auto& wifi_station = WifiStation::GetInstance();
    wifi_station.SetPowerSaveMode(enabled);
}

void WifiBoard::ResetWifiConfiguration() {
    // Set a flag and reboot the device to enter the network configuration mode
    {
        Settings settings("wifi", true);
        settings.SetInt("force_ap", 1);
    }
    GetDisplay()->ShowNotification(Lang::Strings::ENTERING_WIFI_CONFIG_MODE);
    vTaskDelay(pdMS_TO_TICKS(1000));
    // Reboot the device
    esp_restart();
}

std::string WifiBoard::GetDeviceStatusJson() {
    /*
     * 返回设备状态JSON
     * 
     * 返回的JSON结构如下：
     * {
     *     "audio_speaker": {
     *         "volume": 70
     *     },
     *     "screen": {
     *         "brightness": 100,
     *         "theme": "light"
     *     },
     *     "battery": {
     *         "level": 50,
     *         "charging": true
     *     },
     *     "network": {
     *         "type": "wifi",
     *         "ssid": "Xiaozhi",
     *         "rssi": -60
     *     },
     *     "chip": {
     *         "temperature": 25
     *     }
     * }
     */
    auto& board = Board::GetInstance();
    auto root = cJSON_CreateObject();

    // Audio speaker
    auto audio_speaker = cJSON_CreateObject();
    auto audio_codec = board.GetAudioCodec();
    if (audio_codec) {
        cJSON_AddNumberToObject(audio_speaker, "volume", audio_codec->output_volume());
    }
    cJSON_AddItemToObject(root, "audio_speaker", audio_speaker);

    // Screen brightness
    auto backlight = board.GetBacklight();
    auto screen = cJSON_CreateObject();
    if (backlight) {
        cJSON_AddNumberToObject(screen, "brightness", backlight->brightness());
    }
    auto display = board.GetDisplay();
    if (display && display->height() > 64) { // For LCD display only
        auto theme = display->GetTheme();
        if (theme != nullptr) {
            cJSON_AddStringToObject(screen, "theme", theme->name().c_str());
        }
    }
    cJSON_AddItemToObject(root, "screen", screen);

    // Battery
    int battery_level = 0;
    bool charging = false;
    bool discharging = false;
    if (board.GetBatteryLevel(battery_level, charging, discharging)) {
        cJSON* battery = cJSON_CreateObject();
        cJSON_AddNumberToObject(battery, "level", battery_level);
        cJSON_AddBoolToObject(battery, "charging", charging);
        cJSON_AddItemToObject(root, "battery", battery);
    }

    // Network
    auto network = cJSON_CreateObject();
    auto& wifi_station = WifiStation::GetInstance();
    cJSON_AddStringToObject(network, "type", "wifi");
    cJSON_AddStringToObject(network, "ssid", wifi_station.GetSsid().c_str());
    int rssi = wifi_station.GetRssi();
    if (rssi >= -60) {
        cJSON_AddStringToObject(network, "signal", "strong");
    } else if (rssi >= -70) {
        cJSON_AddStringToObject(network, "signal", "medium");
    } else {
        cJSON_AddStringToObject(network, "signal", "weak");
    }
    cJSON_AddItemToObject(root, "network", network);

    // Chip
    float esp32temp = 0.0f;
    if (board.GetTemperature(esp32temp)) {
        auto chip = cJSON_CreateObject();
        cJSON_AddNumberToObject(chip, "temperature", esp32temp);
        cJSON_AddItemToObject(root, "chip", chip);
    }

    auto json_str = cJSON_PrintUnformatted(root);
    std::string json(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return json;
}
