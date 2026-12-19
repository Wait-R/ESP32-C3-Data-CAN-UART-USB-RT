// Exercise the actual ESP-NOW peer adapter, using two known SHA-256 test vectors.
#include "radio_peer.h"
#include "esp_now.h"
#include "psa/crypto.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t mac[2][6] = {{2, 0, 0, 0, 0, 0}, {2, 0, 0, 0, 0, 1}};
static const uint8_t lmk[2][16] = {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
                                   {16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31}};
static const uint8_t digest[2][32] = {
    {0xe7, 0xba, 0x7d, 0xc6, 0x6f, 0x85, 0xf0, 0x00, 0x85, 0x1d, 0x12, 0xd9, 0x13, 0xf8, 0x9d, 0xb4,
     0x40, 0x65, 0x83, 0x45, 0xda, 0xfe, 0x11, 0xcd, 0xa8, 0x2e, 0xe9, 0x73, 0x65, 0xec, 0x1e, 0xe6},
    {0xe9, 0x26, 0xf1, 0xe5, 0xf3, 0xef, 0x89, 0x0d, 0x53, 0xba, 0xa1, 0x7c, 0x86, 0x46, 0xcd, 0xb4,
     0xe6, 0x00, 0x7b, 0x5a, 0xa7, 0x35, 0x7b, 0x3b, 0x83, 0x51, 0xc1, 0x6c, 0xbe, 0x75, 0xc4, 0xb6}};

psa_status_t psa_hash_compute(psa_algorithm_t algorithm, const uint8_t *input, size_t length,
                              uint8_t *output, size_t capacity, size_t *written)
{
    const char label[] = "C3Link/ESP-NOW/PMK/v1";
    assert(algorithm == PSA_ALG_SHA_256 && capacity >= 32);
    assert(length == sizeof label - 1 + 16 && !memcmp(input, label, sizeof label - 1));
    const uint8_t *key = input + sizeof label - 1;
    unsigned i = key[0] == 0 ? 0 : 1;
    assert(!memcmp(key, lmk[i], 16));
    memcpy(output, digest[i], 32);
    *written = 32;
    return PSA_SUCCESS;
}

// Record the PMK at the instant the driver installs each LMK, not just after configuration.
static struct {
    uint8_t pmk[16];
    unsigned writes;
    int rate;
    struct {
        bool present;
        uint8_t pmk[16], lmk[16];
    } slot[2];
} driver;
typedef enum { NONE, PMK, ADD, MODIFY, RATE, DELETE_OLD } Failure;
static Failure fail;
static bool reject_lr;

esp_err_t esp_now_set_pmk(const uint8_t *pmk)
{
    if (fail == PMK)
        return ESP_FAIL;
    memcpy(driver.pmk, pmk, 16);
    driver.writes++;
    return ESP_OK;
}

static esp_err_t install(const esp_now_peer_info_t *peer, bool modify)
{
    unsigned i = peer->peer_addr[5];
    assert(i < 2 && !memcmp(mac[i], peer->peer_addr, 6) && driver.slot[i].present == modify);
    assert(peer->encrypt && peer->channel == CHANNEL && peer->ifidx == WIFI_IF_STA);
    if (fail == (modify ? MODIFY : ADD))
        return ESP_FAIL;
    driver.slot[i].present = true;
    memcpy(driver.slot[i].lmk, peer->lmk, 16);
    memcpy(driver.slot[i].pmk, driver.pmk, 16);
    driver.writes++;
    return ESP_OK;
}

esp_err_t esp_now_add_peer(const esp_now_peer_info_t *peer) { return install(peer, false); }
esp_err_t esp_now_mod_peer(const esp_now_peer_info_t *peer) { return install(peer, true); }

esp_err_t esp_now_del_peer(const uint8_t *address)
{
    unsigned i = address[5];
    assert(i < 2 && driver.slot[i].present);
    if (fail == DELETE_OLD && i == 1)
        return ESP_FAIL;
    driver.slot[i].present = false;
    return ESP_OK;
}

esp_err_t esp_now_set_peer_rate_config(const uint8_t *address, esp_now_rate_config_t *config)
{
    assert(address[5] < 2 && driver.slot[address[5]].present && config);
    if (fail == RATE || (reject_lr && config->rate == WIFI_PHY_RATE_LORA_250K))
        return ESP_FAIL;
    driver.rate = config->rate;
    return ESP_OK;
}

static void check(unsigned peer, unsigned key)
{
    assert(radio_peer_address() && !memcmp(radio_peer_address(), mac[peer], 6));
    assert(driver.slot[peer].present && !driver.slot[1 - peer].present);
    assert(!memcmp(driver.slot[peer].lmk, lmk[key], 16));
    assert(!memcmp(driver.slot[peer].pmk, digest[key], 16));
    assert(!memcmp(driver.pmk, digest[key], 16));
}

static void expect_rollback(unsigned peer, Failure reason)
{
    fail = reason;
    assert(!radio_configure(mac[peer], lmk[0], true, 3));
    fail = NONE;
    check(1, 1);
}

int main(void)
{
    // A sees B, B sees A, then A reboots and reloads the stored LMK.
    for (unsigned i = 0; i < 3; i++) {
        assert(radio_configure(NULL, NULL, false, 0) && !radio_peer_address());
        memset(&driver, 0, sizeof driver);
        unsigned peer = 1 - i % 2;
        assert(radio_configure(mac[peer], lmk[0], true, 3));
        check(peer, 0);
    }
    unsigned writes = driver.writes;
    assert(driver.rate == WIFI_PHY_RATE_LORA_250K);
    assert(radio_configure(mac[1], lmk[0], true, 1));
    assert(driver.rate == WIFI_PHY_RATE_12M && driver.writes == writes);
    assert(radio_configure(mac[1], lmk[1], true, 2));
    check(1, 1);

    // Both in-place rekeying and switching peers must preserve the old keys on failure.
    expect_rollback(1, PMK);
    expect_rollback(1, MODIFY);
    expect_rollback(1, RATE);
    expect_rollback(0, PMK);
    expect_rollback(0, ADD);
    expect_rollback(0, RATE);
    expect_rollback(0, DELETE_OLD);
    assert(radio_configure(mac[0], lmk[0], true, 3));
    check(0, 0);
    assert(radio_actual_rate() == 3);
    reject_lr = true;
    assert(radio_configure(mac[0], lmk[0], true, 3));
    assert(radio_actual_rate() == 2 && driver.rate == WIFI_PHY_RATE_6M);
    radio_peer_reset();
    assert(!radio_actual_rate());
    puts("PASS ESP-NOW peer keys, reboot, rate change, fallback telemetry and rollback");
    return 0;
}
