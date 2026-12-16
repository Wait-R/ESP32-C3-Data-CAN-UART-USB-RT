#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef int esp_err_t;
enum { ESP_OK = 0, ESP_FAIL = -1, ESP_NOW_ETH_ALEN = 6, ESP_NOW_KEY_LEN = 16, WIFI_IF_STA = 0 };
enum { WIFI_PHY_MODE_11G, WIFI_PHY_MODE_LR, WIFI_PHY_RATE_6M, WIFI_PHY_RATE_12M, WIFI_PHY_RATE_LORA_250K };
typedef struct {
    uint8_t peer_addr[ESP_NOW_ETH_ALEN], lmk[ESP_NOW_KEY_LEN], channel;
    int ifidx;
    bool encrypt;
} esp_now_peer_info_t;
typedef struct {
    int phymode, rate;
} esp_now_rate_config_t;

esp_err_t esp_now_set_pmk(const uint8_t *pmk);
esp_err_t esp_now_add_peer(const esp_now_peer_info_t *peer);
esp_err_t esp_now_mod_peer(const esp_now_peer_info_t *peer);
esp_err_t esp_now_del_peer(const uint8_t *mac);
esp_err_t esp_now_set_peer_rate_config(const uint8_t *mac, esp_now_rate_config_t *config);
