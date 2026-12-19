// Host check of quiet hours' schedule arithmetic, CTRL 0x22's payload and the NVS record (src/lr_quiet.h):
// cc -o quiet_check test/quiet_check.c && ./quiet_check
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../src/lr_quiet.h"

#define DAY 86400000ULL
#define HOUR (3600ULL * 1000)
#define MIN 60000ULL
#define BASE (20 * DAY)  // an arbitrary UTC day

static struct lr_quiet_cfg cfg(uint16_t start, uint16_t end, int16_t tz, uint8_t flags)
{
    return (struct lr_quiet_cfg){start, end, tz, flags};
}

static void cfg_check(void)
{
    // 23:00-07:00 at UTC+8, the example in the header
    uint8_t w[7] = {0x64, 0x05, 0xa4, 0x01, 0xe0, 0x01, 0x01};  // 1380, 420, 480, enabled
    struct lr_quiet_cfg c;
    assert(lr_quiet_parse(w, sizeof(w), &c));
    assert(c.start_min == 1380 && c.end_min == 420 && c.tz_off_min == 480 && c.flags == 1);
    assert(lr_quiet_window_s(&c) == 8 * 3600);

    uint8_t t[7];
    assert(!lr_quiet_parse(w, 6, &c) && !lr_quiet_parse(w, 8, &c));
    memcpy(t, w, 7), t[0] = 0xa0, t[1] = 0x05;  // 1440: not a minute of the day
    assert(!lr_quiet_parse(t, 7, &c));
    memcpy(t, w, 7), t[2] = 0xa0, t[3] = 0x05;  // 1440
    assert(!lr_quiet_parse(t, 7, &c));
    memcpy(t, w, 7), t[4] = 0x2f, t[5] = 0xfd;  // tz -721
    assert(!lr_quiet_parse(t, 7, &c));
    memcpy(t, w, 7), t[4] = 0x49, t[5] = 0x03;  // tz +841
    assert(!lr_quiet_parse(t, 7, &c));
    memcpy(t, w, 7), t[4] = 0x30, t[5] = 0xfd;  // tz -720: ok
    assert(lr_quiet_parse(t, 7, &c) && c.tz_off_min == -720);
    memcpy(t, w, 7), t[4] = 0x48, t[5] = 0x03;  // tz +840: ok
    assert(lr_quiet_parse(t, 7, &c) && c.tz_off_min == 840);
    memcpy(t, w, 7), t[6] = 0x02;  // reserved flag bits: refused, not guessed at
    assert(!lr_quiet_parse(t, 7, &c));
    memcpy(t, w, 7), t[6] = 0x00;  // disabled with a window stored: valid
    assert(lr_quiet_parse(t, 7, &c) && !(c.flags & LR_QUIET_ENABLED));

    // NVS: the 7 wire bytes and their complement; any flipped bit fails, any other length fails
    uint8_t r[LR_QUIET_NVS_LEN];
    lr_quiet_encode(&c, r);
    struct lr_quiet_cfg d;
    assert(lr_quiet_decode(r, sizeof(r), &d));
    assert(d.start_min == c.start_min && d.end_min == c.end_min && d.tz_off_min == c.tz_off_min && d.flags == c.flags);
    assert(!lr_quiet_decode(r, sizeof(r) - 1, &d) && !lr_quiet_decode(r, sizeof(r) + 1, &d));
    for (size_t i = 0; i < sizeof(r); i++) {
        for (int b = 0; b < 8; b++) {
            r[i] ^= 1 << b;
            assert(!lr_quiet_decode(r, sizeof(r), &d));
            r[i] ^= 1 << b;
        }
    }
    assert(lr_quiet_decode(r, sizeof(r), &d));
    uint8_t z[LR_QUIET_NVS_LEN] = {0};
    assert(!lr_quiet_decode(z, sizeof(z), &d));  // all zero: complements not equal (not a written record)
}

static void midnight_check(void)
{
    // 23:00-07:00 at UTC+8: local = UTC + 8 h
    struct lr_quiet_cfg c = cfg(23 * 60, 7 * 60, 480, LR_QUIET_ENABLED);
    assert(!lr_quiet_active(&c, BASE + 15 * HOUR - 1));
    assert(lr_quiet_next_ms(&c, BASE + 15 * HOUR - 1) == 1);
    assert(lr_quiet_left_ms(&c, BASE + 15 * HOUR - 1) == 0);

    assert(lr_quiet_active(&c, BASE + 15 * HOUR));  // 23:00:00.000 local
    assert(lr_quiet_left_ms(&c, BASE + 15 * HOUR) == 8 * HOUR);
    assert(lr_quiet_next_ms(&c, BASE + 15 * HOUR) == 8 * HOUR);
    assert(lr_quiet_left_ms(&c, BASE + 15 * HOUR + 30 * MIN) == 7 * HOUR + 30 * MIN);
    assert(lr_quiet_active(&c, BASE + 16 * HOUR));  // 00:00 local
    assert(lr_quiet_left_ms(&c, BASE + 16 * HOUR) == 7 * HOUR);
    assert(!lr_quiet_active(&c, BASE));             // 08:00 local
    assert(lr_quiet_next_ms(&c, BASE) == 15 * HOUR);
    assert(lr_quiet_active(&c, BASE + 22 * HOUR + 59 * MIN + 59999));
    assert(lr_quiet_left_ms(&c, BASE + 22 * HOUR + 59 * MIN + 59999) == 1);
    assert(!lr_quiet_active(&c, BASE + 23 * HOUR));  // 07:00 local
    assert(lr_quiet_left_ms(&c, BASE + 23 * HOUR) == 0);
    assert(lr_quiet_next_ms(&c, BASE + 23 * HOUR) == 16 * HOUR);  // to 23:00 local

    // same window at UTC-5: 23:00 local is 04:00 UTC the next day
    struct lr_quiet_cfg m = cfg(23 * 60, 7 * 60, -300, LR_QUIET_ENABLED);
    assert(!lr_quiet_active(&m, BASE + 4 * HOUR - 1));
    assert(lr_quiet_next_ms(&m, BASE + 4 * HOUR - 1) == 1);
    assert(lr_quiet_active(&m, BASE + 4 * HOUR));
    assert(lr_quiet_left_ms(&m, BASE + 4 * HOUR) == 8 * HOUR);
    assert(lr_quiet_active(&m, BASE + 11 * HOUR + 59 * MIN + 59999));
    assert(lr_quiet_left_ms(&m, BASE + 11 * HOUR + 59 * MIN + 59999) == 1);
    assert(!lr_quiet_active(&m, BASE + 12 * HOUR));
    assert(lr_quiet_next_ms(&m, BASE + 12 * HOUR) == 16 * HOUR);

    // UTC+5:30: 23:00 local is 17:30 UTC
    struct lr_quiet_cfg h = cfg(23 * 60, 7 * 60, 330, LR_QUIET_ENABLED);
    assert(!lr_quiet_active(&h, BASE + 17 * HOUR + 29 * MIN + 59999));
    assert(lr_quiet_active(&h, BASE + 17 * HOUR + 30 * MIN));
    assert(lr_quiet_left_ms(&h, BASE + 17 * HOUR + 30 * MIN) == 8 * HOUR);
}

static void day_check(void)
{
    // 13:00-14:00 at UTC
    struct lr_quiet_cfg c = cfg(13 * 60, 14 * 60, 0, LR_QUIET_ENABLED);
    assert(lr_quiet_window_s(&c) == 3600);
    assert(!lr_quiet_active(&c, BASE + 13 * HOUR - 1));
    assert(lr_quiet_next_ms(&c, BASE + 13 * HOUR - 1) == 1);
    assert(lr_quiet_active(&c, BASE + 13 * HOUR));
    assert(lr_quiet_left_ms(&c, BASE + 13 * HOUR) == HOUR);
    assert(lr_quiet_active(&c, BASE + 13 * HOUR + 59 * MIN + 59999));
    assert(lr_quiet_left_ms(&c, BASE + 13 * HOUR + 59 * MIN + 59999) == 1);
    assert(!lr_quiet_active(&c, BASE + 14 * HOUR));
    assert(lr_quiet_next_ms(&c, BASE + 14 * HOUR) == 23 * HOUR);
    assert(lr_quiet_next_ms(&c, BASE + 13 * HOUR + 59 * MIN) == MIN);
    assert(lr_quiet_active(&c, BASE + DAY + 13 * HOUR + 30 * MIN));  // every day

    // disabled, and an empty window, never pause and schedule nothing
    struct lr_quiet_cfg off = cfg(13 * 60, 14 * 60, 0, 0);
    struct lr_quiet_cfg empty = cfg(13 * 60, 13 * 60, 0, LR_QUIET_ENABLED);
    assert(!lr_quiet_active(&off, BASE + 13 * HOUR) && lr_quiet_next_ms(&off, BASE + 13 * HOUR) == -1);
    assert(!lr_quiet_active(&empty, BASE + 13 * HOUR) && lr_quiet_next_ms(&empty, BASE + 13 * HOUR) == -1);
    assert(lr_quiet_window_s(&off) == 0 && lr_quiet_window_s(&empty) == 0);
    assert(lr_quiet_left_ms(&off, BASE + 13 * HOUR) == 0);
}

/* Every point of a day: active agrees with the boundary a step later, left lands exactly on the end, next exactly on
 * the next transition. */
static void sweep(const struct lr_quiet_cfg *c)
{
    for (uint64_t d = 0; d < 2; d++) {
        for (uint64_t t = 0; t < DAY; t += 7 * MIN + 12345) {
            uint64_t e = BASE + d * DAY + t;
            bool a = lr_quiet_active(c, e);
            int64_t left = lr_quiet_left_ms(c, e), next = lr_quiet_next_ms(c, e);
            assert(next > 0);
            if (a) {
                assert(left > 0 && next == left && left <= (int64_t)lr_quiet_window_s(c) * 1000);
                assert(lr_quiet_active(c, e + left - 1));
                assert(!lr_quiet_active(c, e + left));
            } else {
                assert(left == 0);
                assert(!lr_quiet_active(c, e + next - 1));
                assert(lr_quiet_active(c, e + next));
            }
        }
    }
}

static void sweep_check(void)
{
    struct lr_quiet_cfg a = cfg(23 * 60, 7 * 60, 480, LR_QUIET_ENABLED);
    struct lr_quiet_cfg b = cfg(13 * 60, 14 * 60, 0, LR_QUIET_ENABLED);
    struct lr_quiet_cfg d = cfg(0, 23 * 60 + 59, -720, LR_QUIET_ENABLED);   // 23 h 59 min, UTC-12: almost all day
    struct lr_quiet_cfg f = cfg(6 * 60 + 15, 6 * 60 + 16, 840, LR_QUIET_ENABLED);  // one minute, UTC+14
    struct lr_quiet_cfg g = cfg(22 * 60, 2 * 60, 330, LR_QUIET_ENABLED);     // UTC+5:30, crosses midnight
    sweep(&a);
    sweep(&b);
    sweep(&d);
    sweep(&f);
    sweep(&g);
}

int main(void)
{
    cfg_check();
    midnight_check();
    day_check();
    sweep_check();
    puts("quiet_check ok");
    return 0;
}
