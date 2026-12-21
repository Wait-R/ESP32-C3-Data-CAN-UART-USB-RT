/** @file history.h 单消费任务的历史采集状态。Flash 地址和校验由 journal 层负责。 */
#pragma once
#include "journal.h"

enum {
    HIST_EVENT = 1, HIST_TREND, HIST_CAN, HIST_LIFE,
    HISTORY_PAGE = 8 + 8 * JOURNAL_RECORD_BYTES,
    HISTORY_DEPTH = 40,
    HIST_BUS_OFF = 22,
    HIST_BOOT = 26, HIST_FACTORY, HIST_CLEAR, HIST_RESTART,
    HIST_BUS_RECOVERED = 31, HIST_ADC = 36, HIST_ROLLBACK
};

typedef struct {
    uint32_t start, samples, signals, online, expected, retries, disconnects;
    int32_t sum, signal_sum;
    int16_t low, high;
    int8_t weak, strong;
} Trend;

typedef struct {
    uint8_t kind, bytes[JOURNAL_RECORD_BYTES];
    bool pending;
} HistoryItem;

typedef struct {
    Journal rings[4];
    uint64_t total[17];
    uint32_t previous[17];
    uint32_t boot, seconds, second_at, saved, last_write, failed_at[4], dropped;
    uint32_t last_poll;
    uint32_t record_boot; /**< 首次写入记录后固定，避免寿命索引晚恢复切分同次启动。 */
    int16_t peak;
    bool ready, fault, paused, short_window, checkpoint;
    uint8_t backoff, opening; /**< 各环独立退避及启动重试位图。 */
    unsigned flush; /**< 仅加速落盘已经排队的记录，随后继续合并高频异常。 */
    Trend window;
    unsigned used;
    HistoryItem queue[HISTORY_DEPTH];
} History;

void history_init(void);
void history_event(unsigned code, unsigned count);
void history_temperature(void);
void history_ntc_fault(void);
void history_clear(void);
void history_tick(void);
void history_shutdown(void);
unsigned history_read(unsigned kind, uint32_t before, uint8_t *out, unsigned *size);
void can_count(unsigned counter, unsigned count);
