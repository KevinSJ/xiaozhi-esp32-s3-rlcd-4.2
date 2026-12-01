#include "board.h"
#include "audio/codecs/dummy_audio_codec.h"
#include "config.h"

#include <esp_eth.h>
#include <esp_eth_mac_openeth.h>
#include <esp_eth_phy.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_network.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <material_symbols.h>

#include <string>

#define TAG "QemuEsp32S3Board"

// QEMU does not emulate ESP32-S3 SAR ADC hardware; stub out esp_adc's startup constructor
// calibration call so boot proceeds to app_main().
extern "C" void __wrap_adc_calc_hw_calibration_code(int, int) {}

class QemuEsp32S3Board : public Board {
private:
    NetworkEventCallback network_event_callback_;
    esp_netif_t* eth_netif_ = nullptr;
    esp_eth_handle_t eth_handle_ = nullptr;
    bool connected_ = false;
    std::string ip_address_;

    static void EthEventHandler(void* arg, esp_event_base_t, int32_t event_id, void*) {
        auto* self = static_cast<QemuEsp32S3Board*>(arg);
        if (event_id == ETHERNET_EVENT_CONNECTED) {
            ESP_LOGI(TAG, "OpenETH link up");
        } else if (event_id == ETHERNET_EVENT_DISCONNECTED) {
            ESP_LOGW(TAG, "OpenETH link down");
            self->connected_ = false;
            if (self->network_event_callback_) {
                self->network_event_callback_(NetworkEvent::Disconnected, "");
            }
        }
    }

    static void GotIpEventHandler(void* arg, esp_event_base_t, int32_t, void* event_data) {
        auto* self = static_cast<QemuEsp32S3Board*>(arg);
        auto* event = static_cast<ip_event_got_ip_t*>(event_data);
        char ip_buf[16];
        esp_ip4addr_ntoa(&event->ip_info.ip, ip_buf, sizeof(ip_buf));
        self->ip_address_ = ip_buf;
        self->connected_ = true;
        ESP_LOGI(TAG, "OpenETH got IP: %s", self->ip_address_.c_str());
        if (self->network_event_callback_) {
            self->network_event_callback_(NetworkEvent::Connected, self->ip_address_);
        }
    }

    void StartOpenEth() {
        esp_err_t ret = esp_netif_init();
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(ret));
            return;
        }
        ret = esp_event_loop_create_default();
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(ret));
            return;
        }

        esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
        eth_netif_ = esp_netif_new(&netif_cfg);

        eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
        esp_eth_mac_t* mac = esp_eth_mac_new_openeth(&mac_cfg);

        eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
        phy_cfg.autonego_timeout_ms = 100;
        esp_eth_phy_t* phy = esp_eth_phy_new_generic(&phy_cfg);

        esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
        ESP_ERROR_CHECK(esp_eth_driver_install(&eth_cfg, &eth_handle_));
        ESP_ERROR_CHECK(esp_netif_attach(eth_netif_, esp_eth_new_netif_glue(eth_handle_)));

        ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, EthEventHandler, this));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, GotIpEventHandler, this));
        ESP_ERROR_CHECK(esp_eth_start(eth_handle_));
    }

public:
    QemuEsp32S3Board() { ESP_LOGI(TAG, "Initializing QEMU ESP32-S3 simulator board"); }

    std::string GetBoardType() override { return "qemu-esp32-s3"; }

    AudioCodec* GetAudioCodec() override {
        static DummyAudioCodec codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE);
        return &codec;
    }

    NetworkInterface* GetNetwork() override {
        static EspNetwork network;
        return &network;
    }

    void StartNetwork() override {
        xTaskCreate(
            [](void* arg) {
                static_cast<QemuEsp32S3Board*>(arg)->StartOpenEth();
                vTaskDelete(nullptr);
            },
            "qemu_eth", 4096, this, 5, nullptr);
    }

    void SetNetworkEventCallback(NetworkEventCallback callback) override {
        network_event_callback_ = std::move(callback);
    }

    const char* GetNetworkStateIcon() override { return connected_ ? "ETH" : ""; }

    void SetPowerSaveLevel(PowerSaveLevel) override {}

    std::string GetBoardJson() override {
        return "{\"type\":\"qemu-esp32-s3\",\"name\":\"qemu-esp32-s3\",\"ip\":\"" + ip_address_ +
               "\"}";
    }

    std::string GetDeviceStatusJson() override {
        return "{\"network\":{\"type\":\"openeth\",\"connected\":" +
               std::string(connected_ ? "true" : "false") + ",\"ip\":\"" + ip_address_ + "\"}}";
    }
};

DECLARE_BOARD(QemuEsp32S3Board);
