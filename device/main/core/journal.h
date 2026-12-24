/** @file journal.h 两个诊断分区中的四个定长环，所有操作由主任务串行调用。 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    JOURNAL_BYTES = 896 * 1024,
    JOURNAL_TREND_BYTES = 1024 * 1024,
    JOURNAL_RECORD_BYTES = 32,
    JOURNAL_LIFE_BYTES = 160
};

/** 地址相对对应分区，erase 每次擦除一个对齐的 4096 字节扇区。 */
typedef struct {
    const void *ctx;
    bool (*read)(const void *ctx, uint32_t off, void *dst, size_t len);
    bool (*write)(const void *ctx, uint32_t off, const void *src, size_t len);
    bool (*erase)(const void *ctx, uint32_t off);
} JournalIO;

typedef struct {
    const JournalIO *io;
    uint32_t latest; /**< 最新有效序号，空环为 0。 */
    uint16_t slot;   /**< 最新记录的物理槽号。 */
    uint16_t span;   /**< 可回查的槽数，包含损坏和撕裂的空洞。 */
    uint8_t kind;
    bool rescan, damaged;
    uint32_t uncertain; /**< 写入结果未确认的序号，重扫时核对是否已生效。 */
    uint32_t skipped[8]; /**< 本次打开后已隔离的扇区，最多 256 个；再次 journal_open 会清零。 */
} Journal;

/** kind 1=事件、2=趋势（独立分区）、3=CAN、4=寿命。io 在使用期间须始终有效。 */
bool journal_open(Journal *j, const JournalIO *io, unsigned kind);
/** 输入为完整记录，首尾各 4 字节由日志层填入小端非零序号及 CRC32。 */
bool journal_append(Journal *j, const void *record);
/**
 * 从新到旧取序号早于 before 的有效记录，before=0 从最新开始。
 * out 至少可容纳 limit 条完整记录，next 为本页最后一条的序号，已到末尾时为 0。
 * 返回 false 代表参数或存储错误，此时不能使用 out。
 */
bool journal_page(Journal *j, uint32_t before, unsigned limit, void *out, unsigned *count,
                  uint32_t *next);
