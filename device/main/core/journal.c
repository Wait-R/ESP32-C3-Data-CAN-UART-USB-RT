/**
 * @file journal.c 断电可恢复的定长 Flash 环。
 *
 * 每条记录自带序号和 CRC，不单独反复改写索引。序号随物理槽位前进（跳过 0），
 * 扇区内写坏的槽不重写。换扇区时整扇区回收，始终保留最新有效记录所在扇区。
 * 分页按序号差直接定位，从而避免向后翻页时从头扫描。
 */
#include "journal.h"
#include "internal.h"

enum { SECTOR_BYTES = 4096, CHUNK = JOURNAL_LIFE_BYTES };
typedef struct {
    unsigned first, sectors, width;
} Region;

static const Region rings[] = {
    {0, 96, JOURNAL_RECORD_BYTES},  // 事件
    {0, 256, JOURNAL_RECORD_BYTES}, // 趋势：独立分区
    {96, 96, JOURNAL_RECORD_BYTES}, // CAN
    {192, 32, JOURNAL_LIFE_BYTES},  // 寿命
};

_Static_assert(224 * SECTOR_BYTES == JOURNAL_BYTES && 256 * SECTOR_BYTES == JOURNAL_TREND_BYTES,
               "journal partition size");
_Static_assert(JOURNAL_TREND_BYTES / JOURNAL_RECORD_BYTES <= UINT16_MAX, "journal slot index");

static uint32_t offset(const Region *r, unsigned slot)
{
    unsigned per = SECTOR_BYTES / r->width;
    return (r->first + slot / per) * SECTOR_BYTES + (slot % per) * r->width;
}

static bool blank(const uint8_t *p, unsigned n)
{
    while (n--)
        if (*p++ != 0xff)
            return false;
    return true;
}

static bool valid(const uint8_t *p, unsigned width)
{
    return rd32(p) && rd32(p + width - 4) == checksum(p, width - 4);
}

/** 环容量远小于半个序号空间，按跳过 0 的回绕距离比较。 */
static uint32_t distance(uint32_t newer, uint32_t older)
{
    return newer >= older ? newer - older : UINT32_MAX - older + newer;
}

/**
 * 启动只探测各扇区头两条，首条被意外破坏仍可识别。若两条均无效且并非空白，
 * 兜底扫描该扇区。最后只需补扫最新扇区余下记录。
 */
static bool scan_sector(Journal *j, const Region *r, unsigned sector, bool probe, uint32_t *oldest)
{
    uint8_t buf[CHUNK];
    unsigned per = SECTOR_BYTES / r->width;
    unsigned end = probe ? 2 : per;
    for (unsigned pos = probe ? 0 : 2; pos < end;) {
        unsigned n = end - pos;
        if (n > sizeof buf / r->width)
            n = sizeof buf / r->width;
        unsigned slot = sector * per + pos;
        if (!j->io->read(j->io->ctx, offset(r, slot), buf, n * r->width))
            return false;
        if (!blank(buf, n * r->width)) {
            bool found = false;
            for (unsigned i = 0; i < n; i++) {
                const uint8_t *p = buf + i * r->width;
                if (!valid(p, r->width)) {
                    if (!blank(p, r->width))
                        j->damaged = true;
                    continue;
                }
                uint32_t seq = rd32(p);
                if (!j->latest || (int32_t)(seq - j->latest) > 0) {
                    j->latest = seq;
                    j->slot = slot + i;
                }
                if (!*oldest || (int32_t)(seq - *oldest) < 0)
                    *oldest = seq;
                found = true;
            }
            if (!found)
                end = per;
        }
        pos += n;
    }
    return true;
}

static bool recover(Journal *j)
{
    Journal state = {.io = j->io, .kind = j->kind, .uncertain = j->uncertain};
    memcpy(state.skipped, j->skipped, sizeof state.skipped);
    const Region *r = &rings[j->kind - 1];
    unsigned per = SECTOR_BYTES / r->width;
    uint32_t oldest = 0;
    for (unsigned s = 0; s < r->sectors; ++s)
        if (!scan_sector(&state, r, s, true, &oldest))
            return false;
    if (state.latest) {
        if (state.slot % per < 2 && !scan_sector(&state, r, state.slot / per, false, &oldest))
            return false;
        unsigned back = distance(state.latest, oldest);
        unsigned capacity = per * r->sectors;
        state.span = back < capacity ? back + 1 : capacity;
    }
    *j = state;
    return true;
}

bool journal_open(Journal *j, const JournalIO *io, unsigned kind)
{
    if (!j)
        return false;
    *j = (Journal){0};
    if (!io || !io->read || !io->write || !io->erase || !kind || kind > sizeof rings / sizeof *rings)
        return false;
    *j = (Journal){.io = io, .kind = kind, .rescan = true};
    return recover(j);
}

static bool ready(Journal *j)
{
    return j && j->io && (!j->rescan || recover(j));
}

bool journal_append(Journal *j, const void *record)
{
    if (!record || !ready(j))
        return false;
    const Region *r = &rings[j->kind - 1];
    unsigned per = SECTOR_BYTES / r->width, capacity = per * r->sectors;
    unsigned slot = j->latest ? j->slot + 1 : 0;
    uint32_t seq = j->latest;
    uint8_t buf[JOURNAL_LIFE_BYTES], verify[JOURNAL_LIFE_BYTES];
    if (j->uncertain) {
        // A lost verify read may follow a successful write. Only the exact
        // outstanding record, at its attempted sequence, can finish a retry.
        if (j->uncertain == j->latest) {
            if (!j->io->read(j->io->ctx, offset(r, j->slot), verify, r->width))
                return false;
            if (!valid(verify, r->width) || rd32(verify) != j->uncertain) {
                j->rescan = true;
                return false;
            }
            j->uncertain = 0;
            if (!memcmp(verify + 4, (const uint8_t *)record + 4, r->width - 8))
                return true;
        }
        j->uncertain = 0;
    }
    // Keep sequence distance aligned with physical slots even across holes.
    // A full quarantine must never wrap into the last good sector.
    for (unsigned step = 0;; ++step, ++slot) {
        if (step == capacity)
            return false;
        if (++seq == 0)
            ++seq;
        if (slot == capacity)
            slot = 0;
        unsigned sector = slot / per;
        uint32_t mask = UINT32_C(1) << (sector % 32);
        if (slot % per == 0 && j->latest && sector == j->slot / per)
            return false;
        if (j->skipped[sector / 32] & mask)
            continue;
        if (slot % per == 0) {
            if (!j->io->erase(j->io->ctx, offset(r, slot))) {
                j->skipped[sector / 32] |= mask;
                return false;
            }
            break;
        }
        if (!j->io->read(j->io->ctx, offset(r, slot), verify, r->width))
            return false;
        if (blank(verify, r->width))
            break;
    }
    wr32(buf, seq);
    memcpy(buf + 4, (const uint8_t *)record + 4, r->width - 8);
    wr32(buf + r->width - 4, checksum(buf, r->width - 4));
    uint32_t addr = offset(r, slot);
    bool written = j->io->write(j->io->ctx, addr, buf, r->width);
    bool checked = j->io->read(j->io->ctx, addr, verify, r->width);
    bool mismatch = checked && memcmp(buf, verify, r->width);
    if (!written || !checked || mismatch) {
        if (mismatch) {
            unsigned sector = slot / per;
            j->skipped[sector / 32] |= UINT32_C(1) << (sector % 32);
        }
        j->uncertain = seq;
        j->rescan = true;
        return false;
    }
    unsigned span = j->latest ? j->span + distance(seq, j->latest) : 1;
    unsigned available = capacity - per + slot % per + 1;
    j->span = span < available ? span : available;
    j->slot = slot;
    j->latest = seq;
    return true;
}

bool journal_page(Journal *j, uint32_t before, unsigned limit, void *out, unsigned *count,
                  uint32_t *next)
{
    if (!count || !next)
        return false;
    *count = 0;
    *next = 0;
    if (!out || !limit || !ready(j))
        return false;
    const Region *r = &rings[j->kind - 1];
    unsigned per = SECTOR_BYTES / r->width, capacity = per * r->sectors;
    uint8_t buf[CHUNK], *dst = out;
    unsigned skip = before ? distance(j->latest, before) + 1 : 0;
    unsigned used = 0;
    while (skip < j->span) {
        unsigned slot = (j->slot + capacity - skip) % capacity;
        unsigned n = slot % per + 1;
        if (n > j->span - skip)
            n = j->span - skip;
        if (n > sizeof buf / r->width)
            n = sizeof buf / r->width;
        if (!j->io->read(j->io->ctx, offset(r, slot + 1 - n), buf, n * r->width))
            return false;
        while (n) {
            const uint8_t *p = buf + --n * r->width;
            unsigned age_slots = skip++;
            if (!rd32(p) || distance(j->latest, rd32(p)) != age_slots || !valid(p, r->width))
                continue;
            if (used == limit) {
                *next = rd32(dst - r->width);
                *count = used;
                return true;
            }
            memcpy(dst, p, r->width);
            dst += r->width;
            ++used;
        }
    }
    *count = used;
    return true;
}
