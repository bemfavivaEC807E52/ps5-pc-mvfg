// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic host simulation. All pad, EOP, file and VideoOut calls below
// operate on the test's storage. The production pacer runs without a console.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(condition) do { ++checks; if (!(condition)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); exit(1); } } while (0)

static uint64_t now, g_tsc_hz = 1000000000, g_flip_seq;
static bool g_armed = true, g_stop;
static uint64_t tsc() { return now += 1000; }
static uint64_t pad_slot;
#define GAME_BASE 0x400000ull
#define MENU_PAD_GOT ((uintptr_t)&pad_slot)
#define EXP_LOG "host"
static int protection;
static int mprotect(void *, size_t size, int prot) { protection = prot; return size == 0x4000 ? 0 : -1; }
static unsigned reports;
static void flog(const char *, const char *format, ...) { reports += strstr(format, "avg_sleep_us") != nullptr; }
static const char *setting;
#define O_RDONLY 0
static int open(const char *, int) { return setting ? 7 : -1; }
static int read(int, char *dst, int count)
{
    const int n = int(strlen(setting)) < count ? int(strlen(setting)) : count;
    memcpy(dst, setting, n);
    return n;
}
static void close(int) {}
static void usleep(unsigned us);
static uint64_t shown[16];
static uint32_t stamp, flushes;
alignas(64) static uint32_t page[32];
static void ps5vk_flush_cpu_cache(const void *p, size_t bytes)
{
    if (p != page + 16 || bytes != 64) abort();
    ++flushes;
}
struct agc_cb_head { uint32_t *bottom, *top, *up, *down; };
static uint32_t *sceAgcCbReleaseMem(void *, uint8_t event, int16_t control, uint64_t, int8_t, void *dest,
                                    uint32_t mode, uint64_t seq, uint16_t, uint16_t, int8_t, int32_t)
{
    if (dest != page + 16 || event != 40 || control != 0x30c || mode != 1) abort();
    stamp = uint32_t(seq);
    return page + 16;
}

#include "antilag_mv.h"

extern "C" int32_t sceVideoOutGetFlipStatus(int32_t handle, void *status)
{
    memcpy(status, shown, sizeof(shown));
    return handle == 33 ? 0 : -1;
}

static int cancel;
static void usleep(unsigned us)
{
    now += us * 1000;
    if (cancel == 1) g_stop = true;
    if (cancel == 2) g_al_enabled = false;
    if (cancel == 3) *g_al_label = uint32_t(g_al_last_seq);
}
static int32_t original(int32_t handle, void *p) { return p == page ? handle + 7 : -1; }

static void prime(uint64_t t, bool busy)
{
    now = t;
    g_al_enabled = true;
    g_stop = false;
    g_al_last_seq = 60;
    g_al_submit_tsc[60 & 15] = now - 1000000;
    g_al_gpu_seq = busy ? 59 : 60;
    *g_al_label = uint32_t(g_al_gpu_seq);
    g_al_gpu_tsc = now - 1000000;
    g_al_gpu_dt_ns = g_al_period_ticks = 25025000;
    g_al_gpu_exec_ns = 4000000;
    g_al_shown_count = 90;
    g_al_shown_tsc = now;
    g_al_ren_cpu_ns = 10000000;
    g_al_pad = {};
    g_al_extra_margin_ns = g_al_last_wake = g_al_watch_due = 0;
    cancel = 0;
}

int main()
{
    constexpr uint64_t t = 5000000000;
    pad_slot = GAME_BASE + 16;
    al_install(page);
    CHECK(!g_al_installed && pad_slot == GAME_BASE + 16);
    pad_slot = 0;
    al_install(page);
    CHECK(!g_al_installed && !pad_slot);
    const uint64_t real = (uintptr_t)&original;
    pad_slot = real;
    al_install(page);
    CHECK(g_al_installed && pad_slot == (uintptr_t)&pad_read_hook && protection == 1);
    CHECK(g_al_label == page + 16 && !*g_al_label && !g_al_enabled && pad_read_hook(23, page) == 30);
    const char *values[] = {nullptr, "0\n", "off", "OFF\n", "", "1", "on"};
    for (unsigned i = 0; i < 7; ++i)
    {
        setting = values[i];
        al_poll_switch();
        CHECK(g_al_enabled == (i >= 4));
    }
    CHECK(al_period(16660000) == 16683000 && al_period(25100000) == 25025000 && al_period(33300000) == 33367000);
    CHECK(!al_period(11999000) && !al_period(45001000) && al_period(21000000) == 21000000);
    CHECK(al_period(23525000) == 25025000 && al_period(23524000) == 23524000);

    uint32_t buffer[32] = {};
    agc_cb_head cb{buffer, buffer + 32, buffer, buffer + 32};
    now = t;
    shown[0] = 6;
    shown[2] = now;
    for (uint64_t n = 1; n <= 2; ++n)
    {
        al_flip(&cb, 33, n);
        CHECK(stamp == n && page[0] == 0 && g_al_last_seq == n);
        *g_al_label = stamp;
        now += 4000000;
        al_worker_poll();
        if (n == 1) CHECK(!g_al_period_ticks);
        now = t + 25000000 * n;
        ++shown[0];
        shown[2] = now;
    }
    CHECK(g_al_gpu_exec_ns == 4001000 && g_al_gpu_dt_ns == 25000000 && g_al_period_ticks == 25025000);
    CHECK(al_due(now + 100000) == t + 25000000 + 2 * 25025000);
    CHECK(!al_due(now + 200000000));
    cb.up = buffer + 6;
    cb.down = buffer + 5;
    al_flip(&cb, 33, 3);
    CHECK(stamp == 2 && g_al_stats.label_failures == 1 && !al_plan(now).wake);
    cb.down = buffer + 32;
    al_flip(&cb, 33, 0x100000000ull);
    al_completion(stamp, now + 1000000);
    CHECK(!stamp && g_al_gpu_seq == 0x100000000ull && !g_al_gpu_dt_ns);

    prime(t, false);
    AlRead plan = al_plan(now);
    CHECK(!plan.gpu && plan.wake == t + 8025000);
    g_al_period_ticks = 16683000;
    CHECK(!al_plan(now).wake);
    g_al_period_ticks = 33367000;
    g_al_ren_cpu_ns = 5000000;
    CHECK(al_plan(now).wake == t + AL_MAX_SLEEP_NS);
    g_al_shown_tsc = t - 18200000;
    CHECK(!al_plan(now).wake);
    prime(t, true);
    plan = al_plan(now);
    CHECK(plan.gpu && plan.wake == t + 10025000);
    g_al_gpu_dt_ns = 20000000;
    CHECK(al_plan(now).wake == t + 6000000);
    cancel = 3;
    CHECK(pad_read_hook(19, page) == 26 && now - t < 500000 && g_al_stats.early_wakes == 1);
    CHECK(g_al_gpu_seq == g_al_last_seq && g_al_pad.enter == t + 1000);
    al_flip_entry(60, t + 26000000);
    CHECK(g_al_stats.bubbles == 1 && g_al_extra_margin_ns == 1000000);
    for (int i = 0; i < 7; ++i) al_feedback(true);
    CHECK(g_al_extra_margin_ns == 6000000);
    al_feedback(false);
    CHECK(g_al_extra_margin_ns == 5960000);

    prime(t, false);
    al_before_pad();
    CHECK(now >= t + 8025000 && now < t + 8030000 && g_al_stats.fps_limited == 1);
    al_flip_entry(60, t + 12001000);
    CHECK(g_al_ren_cpu_ns == 10250000 && g_al_watch_due == t + 25025000);
    now += 4000000;
    al_before_pad();
    CHECK(!g_al_pad.enter);
    al_shown(91, t + 35000000);
    CHECK(g_al_extra_margin_ns == 1000000 && !g_al_watch_due);
    prime(t, false);
    al_before_pad();
    al_flip_entry(60, t + 22000000);
    CHECK(g_al_extra_margin_ns == 1000000 && !g_al_watch_due);
    al_shown(91, t + 35000000);
    CHECK(g_al_extra_margin_ns == 1000000);
    prime(t, false);
    al_before_pad();
    al_shown(91, t + 35000000);
    al_flip_entry(60, t + 36000000);
    CHECK(g_al_extra_margin_ns == 1000000 && !g_al_watch_due);

    for (int reason = 1; reason <= 2; ++reason)
    {
        prime(t, false);
        cancel = reason;
        CHECK(pad_read_hook(8, page) == 15 && now - t < 300000 && !al_running());
    }
    g_flip_seq = 120;
    al_worker_poll();
    al_worker_poll();
    CHECK(reports == 1 && flushes > 6);
    g_stop = true;
    al_uninstall();
    CHECK(pad_slot == real && protection == 1 && !g_al_installed);
    printf("PASS Anti-Lag v3 host simulation: %u checks, 0 failures\n", checks);
}
