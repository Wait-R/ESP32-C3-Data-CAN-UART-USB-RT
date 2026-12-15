/*
 * plat_nvs.c - 配置持久化
 *
 * 用一个 blob 整体存取 cfg_t，避免二十多个 key 的样板代码；
 * 用 magic + version 做兼容性判断，结构体变了就回落到默认值。
 */
#include "plat.h"
#include "nvs_flash.h"
#include "nvs.h"
#include <string.h>

#include "esp_log.h"

#define NVS_NS      "cfg"
#define NVS_KEY_BLOB "blob"

#define CFG_MAGIC   0x43334647u     /* "C3FG" */
/* 版本号在 cfg_t 的**布局**变化时递增。
 *
 * 现在读旧版本 blob 会怎样：`len == sizeof(rec)` 这一条就会失败（结构体
 * 大小变了），于是整体回落到默认值——结果是安全的，但用户的配置会被悄悄
 * 清空。所以每次改结构都要显式提版本，让"为什么配置没了"这件事在代码里
 * 有据可查，而不是变成一条玄学现场记录。
 *
 * 2：cfg_t 增加 ntc_r_fixed（NTC 分压上臂阻值可配置）。 */
#define CFG_VER     2u

typedef struct {
    uint32_t magic;
    uint32_t ver;
    cfg_t    cfg;
    uint32_t crc;                   /* 简单校验，防止读到半写的数据 */
} nvs_rec_t;

static uint32_t crc32_simple(const uint8_t *d, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= d[i];
        for (int k = 0; k < 8; k++) {
            c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
        }
    }
    return ~c;
}

esp_err_t plat_nvs_init(void)
{
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        (void)nvs_flash_erase();
        e = nvs_flash_init();
    }
    return e;
}

void plat_nvs_load(cfg_t *cfg)
{
    cfg_defaults(cfg);

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    nvs_rec_t rec;
    size_t len = sizeof(rec);
    if (nvs_get_blob(h, NVS_KEY_BLOB, &rec, &len) == ESP_OK &&
        len == sizeof(rec) && rec.magic == CFG_MAGIC && rec.ver == CFG_VER) {
        uint32_t want = crc32_simple((const uint8_t *)&rec.cfg, sizeof(cfg_t));
        if (want == rec.crc) {
            *cfg = rec.cfg;
            /* 防守：对端 MAC 全 0 就是没配对 */
            if (cfg->role != ROLE_TX && cfg->role != ROLE_RX) {
                cfg->role = ROLE_UNSET;
            }
        }
    }
    nvs_close(h);
}

esp_err_t plat_nvs_save(const cfg_t *cfg)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    nvs_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.magic = CFG_MAGIC;
    rec.ver = CFG_VER;
    rec.cfg = *cfg;
    rec.crc = crc32_simple((const uint8_t *)&rec.cfg, sizeof(cfg_t));

    e = nvs_set_blob(h, NVS_KEY_BLOB, &rec, sizeof(rec));
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

esp_err_t plat_nvs_erase(void)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = nvs_erase_all(h);
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}
