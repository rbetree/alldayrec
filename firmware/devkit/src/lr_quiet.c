#include "lr_quiet.h"

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/util.h>

#include "lr_log.h"
#include "transport.h"

LOG_MODULE_REGISTER(lr_quiet, CONFIG_LOG_DEFAULT_LEVEL);

/*
 * The wall clock: the last TIME write (UTC epoch ms at a k_uptime_get) plus the uptime since. Nothing carries the clock
 * across a reset: until the phone writes TIME again the clock is unknown and quiet hours do not act, so a recorder
 * that cannot tell the time keeps recording. The phone's TIME names the frame being encoded (~50 ms late), well inside
 * the minute the window is set in. The timer re-arms at the next boundary (or hourly while the wait is longer: a tick
 * count stays small, and every wake re-reads the clock, which drifts up to 250 ppm).
 */
#define QUIET_KEY "lr/quiet"
#define TIMER_MAX_MS 3600000LL
#define EPOCH_MIN_MS 1577836800000ULL  // 2020-01-01T00:00:00Z
#define EPOCH_MAX_MS 4102444800000ULL  // 2100-01-01T00:00:00Z

static struct lr_quiet_cfg cfg;  // zero: off
static bool cfg_kept = true;
static bool clock_known;
static uint64_t clock_epoch_ms;
static int64_t clock_uptime_ms;
static int64_t active_end_ms;    // uptime the window now in force ends at
static int64_t active_since_ms;  // uptime the window started at (for the event log)
static volatile bool active;     // in the window now: lock-free for lr_paused()
static K_MUTEX_DEFINE(quiet_mtx);

static void eval(void);

static void quiet_timeout(struct k_work *work)
{
    eval();
}
static K_WORK_DELAYABLE_DEFINE(quiet_work, quiet_timeout);

static void eval(void)
{
    int64_t now = k_uptime_get();
    bool started = false, ended = false, changed;
    uint32_t window_s = 0;

    // state and the timer under one lock: a TIME write and the timer see each other's result, never a stale one
    k_mutex_lock(&quiet_mtx, K_FOREVER);
    uint64_t epoch = clock_epoch_ms + (uint64_t)(now - clock_uptime_ms);
    bool was = active;
    bool in = clock_known && lr_quiet_active(&cfg, epoch);
    int64_t delay = clock_known ? lr_quiet_next_ms(&cfg, epoch) : -1;
    if (in) {
        active_end_ms = now + lr_quiet_left_ms(&cfg, epoch);
        if (!was) {
            active_since_ms = now;
            window_s = lr_quiet_window_s(&cfg);
            started = true;
        }
    } else if (was) {
        ended = true;
        window_s = (uint32_t)MIN((now - active_since_ms) / 1000, (int64_t)UINT32_MAX);
    }
    changed = in != was;
    active = in;  // after active_end_ms: lr_pause_left() takes the mutex
    if (delay >= 0) {
        k_work_reschedule(&quiet_work, K_MSEC((uint32_t)MIN(delay, TIMER_MAX_MS)));
    } else {
        k_work_cancel_delayable(&quiet_work);
    }
    if (started) {
        LOG_INF("quiet hours: paused for %u s", window_s);
        lr_log(LR_QUIET, 3, window_s, 0);
    }
    if (ended) {
        LOG_INF("quiet hours over: %u s, recording again", window_s);
        lr_log(LR_QUIET, 4, window_s, 0);
    }
    k_mutex_unlock(&quiet_mtx);

    if (changed) {
        lr_pause_refresh();
    }
}

void lr_quiet_time(uint64_t epoch_ms)
{
    if (epoch_ms < EPOCH_MIN_MS || epoch_ms >= EPOCH_MAX_MS) {
        return;
    }
    k_mutex_lock(&quiet_mtx, K_FOREVER);
    clock_epoch_ms = epoch_ms;
    clock_uptime_ms = k_uptime_get();
    clock_known = true;
    k_mutex_unlock(&quiet_mtx);
    eval();
}

static void save(struct k_work *work)
{
    uint8_t r[LR_QUIET_NVS_LEN];
    struct lr_quiet_cfg c;
    k_mutex_lock(&quiet_mtx, K_FOREVER);
    c = cfg;
    k_mutex_unlock(&quiet_mtx);
    lr_quiet_encode(&c, r);
    int err = settings_save_one(QUIET_KEY, r, sizeof(r));
    k_mutex_lock(&quiet_mtx, K_FOREVER);
    // fields, not memcmp: struct padding is not part of the configuration; changed meanwhile -> queued again
    bool same = c.start_min == cfg.start_min && c.end_min == cfg.end_min && c.tz_off_min == cfg.tz_off_min &&
                c.flags == cfg.flags;
    cfg_kept = !err && same;
    k_mutex_unlock(&quiet_mtx);
    if (err) {
        lr_log(LR_QUIET, 1, (uint32_t)err, 0);
    }
    lr_log_sync();  // the change's record (and a failure's) kept at once, not in up to 5 minutes
}
static K_WORK_DEFINE(save_work, save);

int lr_quiet_set(const uint8_t *p, uint16_t len)
{
    struct lr_quiet_cfg c;
    if (!lr_quiet_parse(p, len, &c)) {
        return -EINVAL;
    }
    k_mutex_lock(&quiet_mtx, K_FOREVER);
    cfg = c;
    cfg_kept = false;
    k_mutex_unlock(&quiet_mtx);
    k_work_submit(&save_work);
    lr_log(LR_QUIET, 0, c.start_min | (uint32_t)c.end_min << 16, (uint16_t)c.tz_off_min | (uint32_t)c.flags << 16);
    LOG_INF("quiet hours %02u:%02u-%02u:%02u local, UTC%+d min, %s", c.start_min / 60, c.start_min % 60, c.end_min / 60,
            c.end_min % 60, c.tz_off_min, c.flags & LR_QUIET_ENABLED ? "on" : "off");
    eval();
    return 0;
}

bool lr_quiet_paused(void)
{
    return active;
}

uint32_t lr_quiet_left_s(void)
{
    if (!active) {
        return 0;
    }
    k_mutex_lock(&quiet_mtx, K_FOREVER);
    int64_t left = active ? active_end_ms - k_uptime_get() : 0;
    k_mutex_unlock(&quiet_mtx);
    return left > 0 ? (uint32_t)((left + 999) / 1000) : 0;
}

void lr_quiet_get(struct lr_quiet_cfg *c, bool *kept, bool *known)
{
    k_mutex_lock(&quiet_mtx, K_FOREVER);
    *c = cfg;
    *kept = cfg_kept;
    *known = clock_known;
    k_mutex_unlock(&quiet_mtx);
}

/* settings_load() (transport_start) at boot, before any TIME or CTRL write */
static int quiet_loaded(const char *key, size_t len, settings_read_cb read, void *arg)
{
    uint8_t r[LR_QUIET_NVS_LEN] = {0};
    ssize_t n = read(arg, r, len < sizeof(r) ? len : sizeof(r));
    struct lr_quiet_cfg c;
    if (len == sizeof(r) && n == (ssize_t)sizeof(r) && lr_quiet_decode(r, (uint16_t)sizeof(r), &c)) {
        cfg = c;
        cfg_kept = true;
        return 0;
    }
    cfg = (struct lr_quiet_cfg){0};
    cfg_kept = false;
    lr_log(LR_QUIET, 2, (uint32_t)len, r[0] | r[1] << 8 | r[2] << 16 | (uint32_t)r[3] << 24);
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(lr_quiet, QUIET_KEY, NULL, quiet_loaded, NULL, NULL);
