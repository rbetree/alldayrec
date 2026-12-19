#ifndef LR_QUIET_H
#define LR_QUIET_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Quiet hours: one daily window in local time during which the recorder keeps nothing, like CTRL 0x20 PAUSE on a
 * schedule. The phone sets it with CTRL 0x22 QUIET (lr_store.h): start_min:u16 end_min:u16 tz_off_min:i16 flags:u8,
 * little endian. start_min and end_min are local minutes of the day (0..1439), start_min > end_min crosses midnight
 * (23:00-07:00 at UTC+8: start 1380, end 420, tz_off_min 480), tz_off_min is local time minus UTC in minutes
 * (-720..+840), flags bit 0 enables it (start_min == end_min: no window, never paused).
 *
 * The wall clock is the phone's: a TIME write (UTC epoch ms, lr_store.h) says what time it is now and the firmware adds
 * the uptime since. Each boot needs a fresh TIME before quiet hours can act: with no clock (no phone yet, an
 * implausible epoch) nothing is paused, so a recorder that cannot tell the time keeps recording. After a TIME the clock
 * runs on uptime (<= 250 ppm, ~7 s over 8 h) and the window still switches with no phone connected. Restarts keep the
 * configuration in NVS (key "lr/quiet": the 7 bytes below and their bitwise complement) and lose the clock. A manual
 * pause (CTRL 0x20) adds to quiet hours: either one stops recording, and PAUSE 0 ends only the manual one.
 *
 * Pure arithmetic (host test test/quiet_check.c); under CONFIG_LR_QUIET the firmware module lr_quiet.c drives it.
 */

#define LR_QUIET_ENABLED 0x01
#define LR_QUIET_TZ_MIN (-720)
#define LR_QUIET_TZ_MAX 840
#define LR_QUIET_DAY_MS 86400000LL
#define LR_QUIET_WIRE_LEN 7   // start, end, tz, flags: CTRL 0x22's payload after the opcode
#define LR_QUIET_NVS_LEN 14   // those 7 bytes and their complement

struct lr_quiet_cfg {
    uint16_t start_min, end_min;  // local minutes of the day
    int16_t tz_off_min;           // local time minus UTC, minutes
    uint8_t flags;                // LR_QUIET_ENABLED
};

static inline uint16_t lr_quiet_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static inline void lr_quiet_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline bool lr_quiet_cfg_valid(const struct lr_quiet_cfg *c)
{
    return c->start_min < 1440 && c->end_min < 1440 && c->tz_off_min >= LR_QUIET_TZ_MIN &&
           c->tz_off_min <= LR_QUIET_TZ_MAX && !(c->flags & ~LR_QUIET_ENABLED);
}

/* CTRL 0x22's payload (after the opcode) -> c; false: wrong length or a value outside its range */
static inline bool lr_quiet_parse(const uint8_t *p, uint16_t len, struct lr_quiet_cfg *c)
{
    if (len != LR_QUIET_WIRE_LEN) {
        return false;
    }
    *c = (struct lr_quiet_cfg){0};
    c->start_min = lr_quiet_le16(p);
    c->end_min = lr_quiet_le16(p + 2);
    c->tz_off_min = (int16_t)lr_quiet_le16(p + 4);
    c->flags = p[6];
    return lr_quiet_cfg_valid(c);
}

/* NVS record: the wire bytes and their bitwise complement, so a flip anywhere fails the check */
static inline void lr_quiet_encode(const struct lr_quiet_cfg *c, uint8_t *p)
{
    lr_quiet_put16(p, c->start_min);
    lr_quiet_put16(p + 2, c->end_min);
    lr_quiet_put16(p + 4, (uint16_t)c->tz_off_min);
    p[6] = c->flags;
    for (int i = 0; i < LR_QUIET_WIRE_LEN; i++) {
        p[LR_QUIET_WIRE_LEN + i] = (uint8_t)~p[i];
    }
}

static inline bool lr_quiet_decode(const uint8_t *p, uint16_t len, struct lr_quiet_cfg *c)
{
    if (len != LR_QUIET_NVS_LEN) {
        return false;
    }
    for (int i = 0; i < LR_QUIET_WIRE_LEN; i++) {
        if ((uint8_t)~p[i] != p[LR_QUIET_WIRE_LEN + i]) {
            return false;
        }
    }
    return lr_quiet_parse(p, LR_QUIET_WIRE_LEN, c);
}

/* ms since local midnight at epoch_ms */
static inline int64_t lr_quiet_local_ms(const struct lr_quiet_cfg *c, uint64_t epoch_ms)
{
    int64_t t = (int64_t)(epoch_ms % (uint64_t)LR_QUIET_DAY_MS) + (int64_t)c->tz_off_min * 60000;
    return t < 0 ? t + LR_QUIET_DAY_MS : t >= LR_QUIET_DAY_MS ? t - LR_QUIET_DAY_MS : t;
}

static inline bool lr_quiet_in_window(const struct lr_quiet_cfg *c, int64_t tod_ms)
{
    int64_t s = (int64_t)c->start_min * 60000, e = (int64_t)c->end_min * 60000;
    return s < e ? tod_ms >= s && tod_ms < e : tod_ms >= s || tod_ms < e;
}

static inline bool lr_quiet_active(const struct lr_quiet_cfg *c, uint64_t epoch_ms)
{
    if (!(c->flags & LR_QUIET_ENABLED) || c->start_min == c->end_min) {
        return false;
    }
    return lr_quiet_in_window(c, lr_quiet_local_ms(c, epoch_ms));
}

/* ms from epoch_ms to the end of the window now in force; 0 when not active */
static inline int64_t lr_quiet_left_ms(const struct lr_quiet_cfg *c, uint64_t epoch_ms)
{
    if (!lr_quiet_active(c, epoch_ms)) {
        return 0;
    }
    int64_t tod = lr_quiet_local_ms(c, epoch_ms), e = (int64_t)c->end_min * 60000;
    return tod < e ? e - tod : LR_QUIET_DAY_MS - tod + e;
}

/* ms from epoch_ms to the next start or end, whichever comes first; -1: no window, nothing to schedule */
static inline int64_t lr_quiet_next_ms(const struct lr_quiet_cfg *c, uint64_t epoch_ms)
{
    if (!(c->flags & LR_QUIET_ENABLED) || c->start_min == c->end_min) {
        return -1;
    }
    if (lr_quiet_active(c, epoch_ms)) {
        return lr_quiet_left_ms(c, epoch_ms);
    }
    int64_t tod = lr_quiet_local_ms(c, epoch_ms), s = (int64_t)c->start_min * 60000;
    return tod < s ? s - tod : LR_QUIET_DAY_MS - tod + s;
}

/* seconds the window covers (0: none) */
static inline uint32_t lr_quiet_window_s(const struct lr_quiet_cfg *c)
{
    if (!(c->flags & LR_QUIET_ENABLED) || c->start_min == c->end_min) {
        return 0;
    }
    uint32_t m = c->start_min < c->end_min ? c->end_min - c->start_min : 1440 - c->start_min + c->end_min;
    return m * 60;
}

static inline bool lr_quiet_supported(void)
{
#ifdef CONFIG_LR_QUIET
    return true;
#else
    return false;
#endif
}

#ifdef CONFIG_LR_QUIET
/* A TIME write (UTC epoch ms). Epochs outside 2020..2099 are no wall clock a phone has: ignored for quiet hours. */
void lr_quiet_time(uint64_t epoch_ms);
/* CTRL 0x22's payload after the opcode: applied at once and saved to NVS; 0, or -EINVAL (nothing changed) */
int lr_quiet_set(const uint8_t *p, uint16_t len);
/* In the window now (transport.c's lr_paused and lr_pause_left) */
bool lr_quiet_paused(void);
uint32_t lr_quiet_left_s(void);
/* TIME's readback: configuration in force, whether NVS keeps it, whether a TIME has set the clock this boot */
void lr_quiet_get(struct lr_quiet_cfg *c, bool *kept, bool *clock_known);
#else
static inline void lr_quiet_time(uint64_t epoch_ms)
{
    (void)epoch_ms;
}
static inline int lr_quiet_set(const uint8_t *p, uint16_t len)
{
    (void)p;
    (void)len;
    return -22;  // EINVAL
}
static inline bool lr_quiet_paused(void)
{
    return false;
}
static inline uint32_t lr_quiet_left_s(void)
{
    return 0;
}
static inline void lr_quiet_get(struct lr_quiet_cfg *c, bool *kept, bool *clock_known)
{
    *c = (struct lr_quiet_cfg){0};
    *kept = true;
    *clock_known = false;
}
#endif

#endif
