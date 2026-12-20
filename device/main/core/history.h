/** @file history.h 单消费任务的历史采集状态。Flash 地址和校验由 journal 层负责。 */
#pragma once
#include "journal.h"

enum {
    HIST_EVENT = 1, HIST_TREND, HIST_CAN, HIST_LIFE,
    HISTORY_PAGE = 8 + 8 * JOURNAL_RECORD_BYTES,
    HISTORY_DEPTH = 40,
    HIST_BOOT = 26, HIST_FACTORY, HIST_CLEAR, HIST_RESTART
};

typedef struct {
    uint32_t start, samples, signals, online, expected, retries, disconnects;
    int32_t sum, signal_sum;
    int16_t low, high;
    int8_t weak, strong;
} Trend;

typedef struct {
    uint8_t kind, bytes[JOURNAL_RECORD_BYTES];
} HistoryItem;

typedef struct {
    Journal rings[4];
    uint64_t total[17];
    uint32_t previous[17];
    uint32_t boot, seconds, second_at, saved, last_write, failed_at, dropped;
    uint32_t last_poll;
    int16_t peak;
    bool ready, fault, backoff, paused, short_window, checkpoint;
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
