/** 在主机上模拟两块原始分区、扇区擦除、断电撕裂和读写故障。 */
#include "internal.h"
#include "journal.h"
#include <assert.h>
#include <stdio.h>

static uint8_t diag[JOURNAL_BYTES], trend[JOURNAL_TREND_BYTES];
static unsigned reads, erases, writes;
static int fail_read = -1, cut_write = -1, cut_erase = -1;

static uint8_t *region(const void *ctx, uint32_t off, size_t n)
{
    assert(ctx == diag || ctx == trend);
    size_t size = ctx == diag ? sizeof diag : sizeof trend;
    assert(off < size && n <= size - off);
    assert(!(off % 4) && !(n % 4) && off / 4096 == (off + n - 1) / 4096);
    return (ctx == diag ? diag : trend) + off;
}

static bool read_flash(const void *ctx, uint32_t off, void *dst, size_t n)
{
    uint8_t *p = region(ctx, off, n);
    reads += n;
    if (fail_read >= 0 && fail_read-- == 0)
        return false;
    memcpy(dst, p, n);
    return true;
}

static bool write_flash(const void *ctx, uint32_t off, const void *src, size_t n)
{
    uint8_t *p = region(ctx, off, n);
    ++writes;
    for (unsigned i = 0; i < n; ++i)
        assert(p[i] == 0xff); // 禁止重复写入撕裂的槽
    int cut = cut_write;
    cut_write = -1;
    assert(cut < (int)n);
    memcpy(p, src, cut < 0 ? n : (size_t)cut);
    return cut < 0;
}

static bool erase_flash(const void *ctx, uint32_t off)
{
    uint8_t *p = region(ctx, off, 4096);
    ++erases;
    int cut = cut_erase;
    cut_erase = -1;
    assert(cut < 4096);
    memset(p, 0xff, cut < 0 ? 4096 : (size_t)cut);
    return cut < 0;
}

static const JournalIO common = {diag, read_flash, write_flash, erase_flash};
static const JournalIO curves = {trend, read_flash, write_flash, erase_flash};

static void reset_flash(void)
{
    memset(diag, 0xff, sizeof diag);
    memset(trend, 0xff, sizeof trend);
    reads = erases = writes = 0;
    fail_read = cut_erase = cut_write = -1;
}

static bool append(Journal *j, uint32_t value)
{
    uint8_t record[JOURNAL_LIFE_BYTES] = {0};
    wr32(record + 4, value);
    record[8] = j->kind;
    return journal_append(j, record);
}

static uint32_t newest(Journal *j)
{
    uint8_t rec[JOURNAL_LIFE_BYTES];
    uint32_t next;
    unsigned n;
    assert(journal_page(j, 0, 1, rec, &n, &next));
    assert(n == 1 && rec[8] == j->kind);
    return rd32(rec + 4);
}

static void rollover(void)
{
    static const unsigned capacities[] = {12288, 32768, 12288, 800};
    reset_flash();
    Journal rings[4];
    for (unsigned i = 0; i < 4; i++) {
        Journal *j = &rings[i];
        unsigned cap = capacities[i], per = i == 3 ? 25 : 128;
        assert(journal_open(j, i == 1 ? &curves : &common, i + 1));
        assert(!j->latest && !j->span);
        erases = 0;
        for (unsigned k = 1; k <= cap + per + 9; k++) {
            assert(append(j, k));
            if (k == cap)
                assert(j->span == cap);
            if (k == cap + 1)
                assert(j->span == cap - per + 1);
        }
        assert(erases == cap / per + 2);
    }
    // 全部分区已写满，此时再重启并翻遍全部页，交叉验证各环没有覆盖彼此。
    for (unsigned i = 0; i < 4; i++) {
        Journal j;
        unsigned cap = capacities[i], per = i == 3 ? 25 : 128, width = i == 3 ? 160 : 32;
        reads = 0;
        assert(journal_open(&j, rings[i].io, i + 1));
        assert(reads <= cap / per * width * 2 + 4096);
        assert(j.span == cap - per + 9 && j.latest == cap + per + 9);
        uint32_t cursor = 0;
        unsigned remaining = j.span, expect = j.latest;
        reads = 0;
        do {
            uint8_t page[256];
            unsigned n, limit = sizeof page / width;
            assert(journal_page(&j, cursor, limit, page, &n, &cursor));
            assert(n && n == (remaining < limit ? remaining : limit));
            for (unsigned k = 0; k < n; ++k) {
                uint8_t *p = page + k * width;
                assert(rd32(p) == expect && rd32(p + 4) == expect && p[8] == i + 1);
                assert(rd32(p + width - 4) == checksum(p, width - 4));
                --expect;
            }
            remaining -= n;
            assert(cursor == (remaining ? expect + 1 : 0));
        } while (cursor);
        assert(!remaining && reads <= cap * width * 2);
    }
    puts("PASS journal independent partitions, rollover, bounded recovery and cursor pagination");
}

static void torn(void)
{
    reset_flash();
    Journal j;
    assert(journal_open(&j, &common, 4));
    cut_write = 40; // 首槽写入失败
    assert(!append(&j, 8));
    assert(journal_open(&j, &common, 4));
    assert(!j.latest && append(&j, 9));
    cut_write = 83;
    assert(!append(&j, 10));
    assert(journal_open(&j, &common, 4));
    assert(newest(&j) == 9);
    assert(append(&j, 11) && j.latest == 3);
    uint8_t page[320];
    unsigned n;
    uint32_t next;
    assert(journal_page(&j, 0, 2, page, &n, &next));
    assert(n == 2 && !next && rd32(page) == 3 && rd32(page + 160) == 1);
    for (unsigned i = 4; i <= 800; ++i)
        assert(append(&j, i));
    cut_erase = 907; // 环回首扇区的擦除中途掉电
    assert(!append(&j, 801));
    assert(journal_open(&j, &common, 4));
    assert(newest(&j) == 800);
    assert(append(&j, 802) && newest(&j) == 802);
    assert(journal_page(&j, 0, 2, page, &n, &next));
    assert(n == 2 && next == 800 && rd32(page + 164) == 800);
    puts("PASS journal torn sector head, torn lifetime checkpoint and interrupted erase");
}

static void corruption(void)
{
    reset_flash();
    Journal j;
    assert(journal_open(&j, &common, 1));
    for (unsigned i = 1; i <= 6; i++)
        assert(append(&j, i));
    diag[9] ^= 1;
    diag[32 + 9] ^= 1;
    diag[3 * 32 + 10] ^= 1;
    diag[5 * 32 + 11] ^= 1;
    assert(journal_open(&j, &common, 1));
    assert(newest(&j) == 5);
    assert(append(&j, 7) && j.latest == 7); // 最新损坏槽也不得重复写
    uint8_t page[64];
    uint32_t next;
    unsigned n;
    assert(journal_page(&j, 0, 2, page, &n, &next));
    assert(n == 2 && next == 5 && rd32(page) == 7 && rd32(page + 32) == 5);
    assert(append(&j, 8));
    assert(journal_page(&j, next, 2, page, &n, &next));
    assert(n == 1 && next == 0 && rd32(page) == 3);
    assert(journal_page(&j, 9, 2, page, &n, &next) && !n && !next);
    puts("PASS journal CRC holes, corrupted sector prefix and new writes between pages");
}

static void failures(void)
{
    reset_flash();
    Journal j;
    assert(!journal_open(&j, &common, 0) && !journal_open(&j, &common, 5));
    assert(!journal_open(&j, NULL, 4) && !append(&j, 1));
    fail_read = 15;
    assert(!journal_open(&j, &curves, 2));
    fail_read = 2;
    assert(!append(&j, 1) && !writes && !erases);
    fail_read = 256; // 重新打开成功，写后回读失败，但记录已完整写入
    assert(!append(&j, 1));
    assert(newest(&j) == 1 && append(&j, 2));
    fail_read = 0;
    assert(!append(&j, 3) && writes == 2);
    for (unsigned i = 3; i <= 10; ++i)
        assert(append(&j, i));
    uint8_t page[256];
    uint32_t next;
    unsigned n;
    fail_read = 1;
    assert(!journal_page(&j, 0, 8, page, &n, &next));
    assert(!n && !next);
    assert(journal_page(&j, 0, 8, page, &n, &next) && n == 8 && next == 3);
    puts("PASS journal I/O errors fail closed, retry and ambiguous write recovery");
}

static void wrap(void)
{
    reset_flash();
    Journal j;
    uint8_t *start = diag + 384 * 1024;
    memset(start, 0, 32);
    wr32(start, UINT32_MAX - 1);
    wr32(start + 28, checksum(start, 28));
    assert(journal_open(&j, &common, 3));
    assert(append(&j, 2) && j.latest == UINT32_MAX);
    assert(append(&j, 3) && j.latest == 1);
    assert(append(&j, 4) && j.latest == 2);
    assert(journal_open(&j, &common, 3));
    assert(j.latest == 2 && j.span == 4);
    uint8_t page[64];
    unsigned n;
    uint32_t next;
    assert(journal_page(&j, 0, 2, page, &n, &next));
    assert(n == 2 && next == 1 && rd32(page) == 2 && rd32(page + 32) == 1);
    assert(journal_page(&j, next, 2, page, &n, &next));
    assert(n == 2 && !next && rd32(page) == UINT32_MAX && rd32(page + 32) == UINT32_MAX - 1);
    puts("PASS journal nonzero sequence wrap and exclusive paging cursor");
}

int main(void)
{
    rollover();
    torn();
    corruption();
    failures();
    wrap();
    return 0;
}
