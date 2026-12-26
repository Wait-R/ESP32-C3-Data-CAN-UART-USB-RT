/**
 * @file main.c
 * @brief ESP-IDF 应用入口与 C3Hal 平台实现。
 *
 * 负责初始化板级外设、NVS 持久化分区、UART/USB/CAN 和 ESP-NOW，并把
 * 存储、随机数、SHA-256 及 P-256 ECDH 操作适配为核心层回调。主任务在
 * 初始化后独占核心状态机：Wi-Fi 回调只负责复制数据并唤醒主任务，避免
 * 驱动任务与主任务并发访问核心全局状态。
 */
#include "platform.h"

#include "esp_random.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "psa/crypto.h"

/** @brief NVS 句柄，指向 "store" 分区中的 "c3link" 命名空间。 */
static nvs_handle_t storage;
/** 沿用原分区和既有键，过温锁存只在状态切换时写入。 */
static const char *const keys[C3_STORAGE_COUNT] = {
    "config", "stats", "change", [C3_STORAGE_THERMAL] = "thermal",
};

/**
 * @brief 从 NVS 读取指定持久化块。
 * @param key 0=配置与绑定，1=统计，2=配对或加密变更日志，3=过温锁存。
 * @param buf 输出缓冲区。
 * @param size 期望的块大小；实际长度不符视为失败。
 * @return 读取成功且长度匹配时返回 true。旧版或新设备缺少过温键时按未锁存处理。
 */
static bool load(unsigned key, void *buf, size_t size)
{
    if (key >= C3_STORAGE_COUNT)
        return false;
    size_t got = size;
    esp_err_t err = nvs_get_blob(storage, keys[key], buf, &got);
    if (key == C3_STORAGE_THERMAL && err == ESP_ERR_NVS_NOT_FOUND && size == sizeof(uint8_t)) {
        *(uint8_t *)buf = 0;
        return true;
    }
    return err == ESP_OK && got == size;
}

/**
 * @brief 写入并提交一个 NVS blob。
 * @note NVS 在提交新索引前保持旧 blob 有效，单次 nvs_set_blob/commit 失败
 *       不会破坏上一次成功保存的配置。
 * @return key 合法、写入且提交成功时返回 true。
 */
static bool save(unsigned key, const void *buf, size_t size)
{
    // The previous blob remains valid until NVS publishes the replacement index.
    return key < C3_STORAGE_COUNT && nvs_set_blob(storage, keys[key], buf, size) == ESP_OK
           && nvs_commit(storage) == ESP_OK;
}

/**
 * @brief 初始化系统 NVS 和用户数据分区。
 *
 * 默认 "nvs" 分区只在无空闲页或版本升级时擦除；"store" 分区保存用户配置，
 * 初始化失败直接终止，绝不在错误路径擦除，以免丢失绑定和配置。
 */
static void init_storage(void)
{
    // System calibration is separate from user data. Never erase the user partition on error.
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(nvs_flash_init_partition("store"));
    ESP_ERROR_CHECK(nvs_open_from_partition("store", "c3link", NVS_READWRITE, &storage));
}

/**
 * @brief 用 PSA 计算 SHA-256 摘要。
 * @param data 输入数据。
 * @param len 输入字节数。
 * @param out 输出 32 字节摘要。
 * @note PSA 调用失败或输出长度异常时直接 abort，避免生成错误的配置校验值或 LMK。
 */
static void digest(const uint8_t *data, size_t len, uint8_t out[32])
{
    size_t written;
    // A failed hash must never silently produce a usable configuration verifier or LMK.
    if (psa_hash_compute(PSA_ALG_SHA_256, data, len, out, 32, &written) != PSA_SUCCESS
        || written != 32) {
        abort();
    }
}

/** @brief 惰性生成的 P-256 ECDH 密钥对句柄；首次导出公钥时创建。 */
static psa_key_id_t pairing_key = PSA_KEY_ID_NULL;

/**
 * @brief 导出本机 P-256 公钥。
 *
 * 首次调用时生成新的 ECDH 密钥对（仅允许派生用途），之后复用同一密钥。
 * @param pub 输出 65 字节非压缩公钥 0x04||X||Y。
 * @return 生成且导出满 65 字节时返回 true；失败时输出内容未定义。
 */
static bool public_key(uint8_t pub[65])
{
    if (pairing_key == PSA_KEY_ID_NULL) {
        psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
        psa_set_key_bits(&a, 256);
        psa_set_key_usage_flags(&a, PSA_KEY_USAGE_DERIVE);
        psa_set_key_algorithm(&a, PSA_ALG_ECDH);
        psa_status_t status = psa_generate_key(&a, &pairing_key);
        psa_reset_key_attributes(&a);
        if (status != PSA_SUCCESS) {
            return false;
        }
    }
    size_t written;
    return psa_export_public_key(pairing_key, pub, 65, &written) == PSA_SUCCESS && written == 65;
}

/**
 * @brief 用本机 P-256 私钥与对端公钥计算 ECDH 共享秘密。
 * @param pub 对端 65 字节非压缩公钥，首字节必须为 0x04。
 * @param secret 输出 32 字节原始共享秘密。
 * @return 密钥存在且协商成功时返回 true。
 */
static bool shared(const uint8_t pub[65], uint8_t secret[32])
{
    size_t written;
    return pairing_key != PSA_KEY_ID_NULL && pub[0] == 4
           && psa_raw_key_agreement(PSA_ALG_ECDH, pairing_key, pub, 65, secret, 32,
                                    &written) == PSA_SUCCESS && written == 32;
}

// Reject partial/old partition tables. Never use absolute raw writes or format on failure.
static bool flash_read(const void *ctx, uint32_t off, void *dst, size_t len)
{
    return esp_partition_read(ctx, off, dst, len) == ESP_OK;
}

static bool flash_write(const void *ctx, uint32_t off, const void *src, size_t len)
{
    return esp_partition_write(ctx, off, src, len) == ESP_OK;
}

static bool flash_erase(const void *ctx, uint32_t off)
{
    return esp_partition_erase_range(ctx, off, 4096) == ESP_OK;
}

static const JournalIO *find_log(JournalIO *io, const char *name, unsigned subtype,
                                 uint32_t address, size_t length)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, subtype, name);
    if (!p || p->address != address || p->size != length || p->encrypted)
        return NULL;
    *io = (JournalIO){.ctx = p, .read = flash_read, .write = flash_write, .erase = flash_erase};
    return io;
}

/** @brief 核心层使用的平台回调表。 */
static C3Hal hal = {
    .load = load, .save = save, .digest = digest, .pubkey = public_key, .shared = shared,
    .apply = wired_apply, .write = wired_write, .can = wired_can, .flush = wired_flush,
    .sync_can = wired_sync_can, .can_runtime = wired_can_runtime, .can_boundary = wired_can_boundary,
    .radio = radio_configure, .send = radio_send, .led = board_led,
    .random = esp_random, .reboot = esp_restart, .radio_power = radio_power,
    .actual_rate = radio_actual_rate,
};

/**
 * @brief ESP-IDF 应用入口。
 *
 * 初始化顺序为板级外设、NVS、有线驱动、ESP-NOW（同时取得 MAC）和 PSA
 * 加密库，然后把当前任务提升到优先级 9 并初始化核心。循环依次轮询外设、
 * 无线、有线和核心；任务通知用于缩短轮询等待，若自上次没有收到通知的
 * 等待已超过 100 ms，则主动让出 1 tick，防止空闲任务在通知持续到来时
 * 长期得不到调度。
 */
void app_main(void)
{
    uint8_t mac[6];
    board_init();
    init_storage();
    static JournalIO diag, trend;
    hal.diag = find_log(&diag, "diag", 0x40, 0x320000, JOURNAL_BYTES);
    hal.trend = find_log(&trend, "trend", 0x41, 0x210000, JOURNAL_TREND_BYTES);
    wired_init();
    radio_init(mac);
    if (psa_crypto_init() != PSA_SUCCESS) {
        abort();
    }
    vTaskPrioritySet(NULL, 9);
    c3_init(&hal, mac, clock_ms());

    // The main task exclusively owns the core. Wi-Fi callbacks only copy data and notify.
    uint32_t last_wait = clock_ms();
    for (;;) {
        board_poll(clock_ms());
        radio_poll();
        wired_poll();
        c3_tick(clock_ms());
        if (!ulTaskNotifyTake(pdTRUE, 1)) {
            last_wait = clock_ms();
        } else if (clock_ms() - last_wait >= 100) {
            // Leave a scheduling slot for the idle task even during continuous notifications.
            vTaskDelay(1);
            last_wait = clock_ms();
        }
    }
}
