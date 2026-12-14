// SPDX-License-Identifier: GPL-3.0-or-later
// Pre-input pacing adapted from Swordpdf/ps5-mvfg@13e23e11, native/m3b3/
// antilag.inc, menu.inc and loop_label_inline.inc. This exporter never changes
// the game's flip rate. VideoOut's shown flips provide the actual display grid.
#pragma once

extern "C" int32_t sceVideoOutGetFlipStatus(int32_t handle, void *status) __attribute__((weak));

#ifndef MENU_PAD_GOT
#define MENU_PAD_GOT (GAME_BASE + 0xa3ea780ull)
#endif
static constexpr uint64_t AL_BASE_MARGIN_NS = 3000000, AL_MIN_REMAIN_NS = 15000000;
static constexpr uint64_t AL_MAX_SLEEP_NS = 18000000, AL_DEBOUNCE_NS = 5000000;
static constexpr uint64_t AL_SNAP_NS = 1500000;

static volatile uint32_t *g_al_label = nullptr;
static uint64_t g_pad_orig;
static bool g_al_enabled, g_al_installed;
static int32_t g_vo_handle = -1;

// The pad, flip and sender threads share only short arithmetic updates. Never
// hold this lock over a driver call, cache flush, log write or sleep.
static bool g_al_busy;
struct AlLock
{
    AlLock()
    {
        while (__atomic_test_and_set(&g_al_busy, __ATOMIC_ACQUIRE))
            __asm__ volatile("pause");
    }
    ~AlLock() { __atomic_clear(&g_al_busy, __ATOMIC_RELEASE); }
};

static uint64_t g_al_submit_tsc[16], g_al_last_seq;
static uint64_t g_al_gpu_seq, g_al_gpu_tsc, g_al_gpu_dt_ns, g_al_gpu_exec_ns;
static uint64_t g_al_shown_count, g_al_shown_tsc, g_al_period_ticks;
static uint64_t g_al_ren_cpu_ns, g_al_extra_margin_ns, g_al_last_wake;
static bool g_al_sleeping;

struct AlRead
{
    uint64_t enter, due, wake;
    bool gpu, stretched;
};
static AlRead g_al_pad;
static uint64_t g_al_watch_due;
struct AlCounters
{
    uint64_t sleeps, total_ns, gpu_limited, fps_limited, early_wakes, bubbles, label_failures;
};
static AlCounters g_al_stats;

static uint64_t al_ticks(uint64_t ns) { return ns * g_tsc_hz / 1000000000ull; }
static uint64_t al_ns(uint64_t ticks)
{
    // All estimator windows are sub-second. Long pauses must not wrap into one.
    return ticks >= g_tsc_hz ? 1000000000ull : ticks * 1000000000ull / g_tsc_hz;
}

static uint32_t al_read_label()
{
    ps5vk_flush_cpu_cache((const void *)g_al_label, 64);
    return *g_al_label;
}

static void al_completion(uint32_t label, uint64_t now)
{
    // Reconstruct the full flip number across the 32-bit EOP label wrap.
    const uint32_t pending = uint32_t(g_al_last_seq) - label;
    if (pending >= 16 || pending > g_al_last_seq)
        return;
    const uint64_t done = g_al_last_seq - pending;
    const uint64_t submitted = g_al_submit_tsc[done & 15u];
    if (done <= g_al_gpu_seq || !submitted || now < submitted)
        return;
    const uint64_t exec = al_ns(now - submitted);
    if (exec && exec <= 100000000)
        g_al_gpu_exec_ns = g_al_gpu_exec_ns ? (7 * g_al_gpu_exec_ns + exec) / 8 : exec;
    else
        g_al_gpu_exec_ns = 0;
    if (g_al_gpu_seq && done == g_al_gpu_seq + 1 && now > g_al_gpu_tsc)
    {
        const uint64_t dt = al_ns(now - g_al_gpu_tsc);
        if (dt >= 5000000 && dt <= 100000000)
            g_al_gpu_dt_ns = g_al_gpu_dt_ns ? (3 * g_al_gpu_dt_ns + dt) / 4 : dt;
        else
            g_al_gpu_dt_ns = 0;
    }
    else
        g_al_gpu_dt_ns = 0;
    g_al_gpu_tsc = now;
    g_al_gpu_seq = done;
}

static void al_feedback(bool missed)
{
    if (missed)
    {
        ++g_al_stats.bubbles;
        g_al_extra_margin_ns += 1000000;
        if (g_al_extra_margin_ns > 6000000)
            g_al_extra_margin_ns = 6000000;
    }
    else
        g_al_extra_margin_ns = g_al_extra_margin_ns > 40000 ? g_al_extra_margin_ns - 40000 : 0;
}

static uint64_t al_period(uint64_t dt)
{
    const uint64_t ns = al_ns(dt);
    if (ns < 12000000 || ns > 45000000)
        return 0;
    constexpr uint64_t rates[] = {16683000, 25025000, 33367000};
    for (uint64_t rate : rates)
        if (ns >= rate - AL_SNAP_NS && ns <= rate + AL_SNAP_NS)
            return al_ticks(rate);
    return dt;
}

static void al_shown(uint64_t count, uint64_t shown)
{
    if (!shown || !count || count == g_al_shown_count)
        return;
    const bool consecutive = g_al_shown_count && count == g_al_shown_count + 1 && shown > g_al_shown_tsc;
    const uint64_t delta = consecutive ? shown - g_al_shown_tsc : 0;
    // Judge against the previous grid before accepting a possible cadence change.
    const bool stretched = g_al_period_ticks && delta > g_al_period_ticks * 135 / 100;
    const uint64_t edge = shown + al_ticks(AL_SNAP_NS);
    if (g_al_watch_due && edge >= g_al_watch_due)
    {
        al_feedback(stretched);
        g_al_watch_due = 0;
    }
    if (stretched && g_al_pad.wake && !g_al_pad.gpu && edge >= g_al_pad.due)
        g_al_pad.stretched = true;
    if (count < g_al_shown_count || shown <= g_al_shown_tsc)
        g_al_period_ticks = 0;
    else if (const uint64_t measured = al_period(delta))
        g_al_period_ticks = measured;
    g_al_shown_count = count;
    g_al_shown_tsc = shown;
}

// Never extrapolate a stale grid through a pause. The pad thread may sample just
// past a boundary before VideoOut publishes it, so advance to the next one.
static uint64_t al_due(uint64_t now)
{
    if (!g_al_period_ticks || !g_al_shown_tsc || now < g_al_shown_tsc ||
        al_ns(now - g_al_shown_tsc) > 150000000)
        return 0;
    uint64_t due = g_al_shown_tsc + g_al_period_ticks;
    for (unsigned i = 0; i < 13 && due <= now; ++i)
        due += g_al_period_ticks;
    return due > now ? due : 0;
}

static AlRead al_plan(uint64_t now)
{
    AlRead plan{now, al_due(now), 0, false, false};
    if (!plan.due || !g_al_ren_cpu_ns || !g_al_gpu_tsc || now < g_al_gpu_tsc ||
        al_ns(now - g_al_gpu_tsc) > 150000000 || !g_al_submit_tsc[g_al_last_seq & 15u])
        return plan;
    const uint64_t reserve = al_ticks(AL_MIN_REMAIN_NS);
    if (plan.due - now <= reserve)
        return plan;
    const int64_t in_flight = int64_t(g_al_last_seq - g_al_gpu_seq);
    const uint64_t lead = g_al_ren_cpu_ns + AL_BASE_MARGIN_NS + g_al_extra_margin_ns;
    uint64_t deadline = plan.due;
    uint64_t lead_ns = lead;
    if (in_flight >= 1 && in_flight <= 3 && g_al_gpu_dt_ns)
    {
        plan.gpu = true;
        deadline = g_al_gpu_tsc + al_ticks(uint64_t(in_flight) * g_al_gpu_dt_ns);
    }
    else if (g_al_gpu_exec_ns && in_flight <= 3)
        lead_ns += g_al_gpu_exec_ns;
    else
        return plan;
    const uint64_t advance = al_ticks(lead_ns);
    if (deadline <= now + advance)
        return plan;
    uint64_t wake = deadline - advance;
    if (wake > plan.due - reserve)
        wake = plan.due - reserve;
    if (wake > now + al_ticks(AL_MAX_SLEEP_NS))
        wake = now + al_ticks(AL_MAX_SLEEP_NS);
    if (wake - now >= al_ticks(250000))
        plan.wake = wake;
    return plan;
}

static void al_flip_entry(uint64_t prev, uint64_t entry)
{
    if (!__atomic_load_n(&g_al_enabled, __ATOMIC_ACQUIRE))
        return;
    const uint32_t label = al_read_label();
    AlLock lock;
    al_completion(label, entry);
    if (g_al_pad.enter && entry >= g_al_pad.enter)
    {
        const uint64_t cpu = al_ns(entry - g_al_pad.enter);
        if (cpu >= 4000000 && cpu <= 25000000)
            g_al_ren_cpu_ns = g_al_ren_cpu_ns ? (7 * g_al_ren_cpu_ns + cpu) / 8 : cpu;
        if (g_al_pad.wake && !g_al_pad.gpu)
        {
            // VideoOut may report the miss either side of flip entry. Charge
            // this sleep at most once, even when both indicators fire.
            if (g_al_pad.stretched || entry + al_ticks(g_al_gpu_exec_ns) > g_al_pad.due)
                al_feedback(true);
            else if (g_al_shown_tsc + al_ticks(AL_SNAP_NS) >= g_al_pad.due)
                al_feedback(false);
            else
                g_al_watch_due = g_al_pad.due;
        }
        else
            al_feedback(g_al_pad.wake && g_al_pad.gpu && entry >= g_al_pad.due &&
                        int32_t(label - uint32_t(prev)) >= 0);
        g_al_pad = {};
    }
    else
        al_feedback(false);
}

static void al_flip(void *cb, int32_t handle, uint64_t n)
{
    // Every game flip has its own EOP, including idle flips or a missed export.
    // The export FIFO marker has a different lifetime and sequence.
    const agc_cb_head *c = static_cast<agc_cb_head *>(cb);
    const bool written = c && c->bottom <= c->up && c->up <= c->down &&
        sceAgcCbReleaseMem(cb, 40, 0x30c, 0, 0, (void *)g_al_label, 1, uint64_t(uint32_t(n)), 0, 0, 0, 0);
    const uint64_t submit = tsc();
    AlLock lock;
    if (handle != g_vo_handle)
    {
        g_vo_handle = handle;
        g_al_shown_count = g_al_shown_tsc = g_al_period_ticks = g_al_watch_due = 0;
    }
    if (!written)
        ++g_al_stats.label_failures;
    g_al_submit_tsc[n & 15u] = written ? submit : 0;
    g_al_last_seq = n;
}

static bool al_running()
{
    return __atomic_load_n(&g_al_enabled, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE) && __atomic_load_n(&g_armed, __ATOMIC_ACQUIRE);
}

static void al_before_pad()
{
    const uint64_t enter = tsc();
    const uint32_t label = al_read_label();
    AlRead plan;
    uint64_t seq;
    {
        AlLock lock;
        if (g_al_sleeping || g_al_pad.wake || !al_running() ||
            (g_al_last_wake && enter < g_al_last_wake + al_ticks(AL_DEBOUNCE_NS)))
            return;
        al_completion(label, enter);
        seq = g_al_last_seq;
        plan = al_plan(enter);
        g_al_pad = plan; // publish ENTER before sleeping, even across a flip
        if (!plan.wake)
        {
            g_al_last_wake = enter;
            return;
        }
        g_al_sleeping = true;
    }

    bool early = false;
    uint32_t observed = 0;
    uint64_t next_poll = enter;
    const uint64_t spin = al_ticks(500000), poll = al_ticks(25000);
    while (al_running())
    {
        const uint64_t now = tsc();
        if (now >= plan.wake)
            break;
        if (plan.gpu && now >= next_poll)
        {
            observed = al_read_label();
            if (int32_t(observed - uint32_t(seq)) >= 0)
            {
                early = true;
                break;
            }
            next_poll = now + poll;
        }
        // Recheck stop, toggle and the GPU stamp between short sleep slices.
        if (plan.wake - now > spin)
            usleep(200);
        else
            __asm__ volatile("pause");
    }
    const uint64_t done = tsc();
    AlLock lock;
    if (early)
        al_completion(observed, done);
    g_al_sleeping = false;
    g_al_last_wake = done;
    ++g_al_stats.sleeps;
    g_al_stats.total_ns += al_ns(done - enter);
    if (plan.gpu)
        ++g_al_stats.gpu_limited;
    else
        ++g_al_stats.fps_limited;
    g_al_stats.early_wakes += early;
}

using AlPadRead = int32_t (*)(int32_t, void *);
static int32_t pad_read_hook(int32_t handle, void *data)
{
    if (al_running())
        al_before_pad();
    return ((AlPadRead)(uintptr_t)__atomic_load_n(&g_pad_orig, __ATOMIC_ACQUIRE))(handle, data);
}

static bool al_set_pad(uint64_t expected, uint64_t replacement)
{
    void *const page = (void *)(uintptr_t)(MENU_PAD_GOT & ~0x3fffull);
    if (mprotect(page, 0x4000, 0x3) != 0)
        return false;
    const bool swapped = __atomic_compare_exchange_n((uint64_t *)(uintptr_t)MENU_PAD_GOT, &expected, replacement,
                                                       false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (mprotect(page, 0x4000, 0x1) != 0)
        flog(EXP_LOG, "antilag: could not restore pad page read protection\n");
    return swapped;
}

static void al_install(void *marker_page)
{
    g_al_label = (volatile uint32_t *)((uint8_t *)marker_page + 64);
    *g_al_label = 0;
    ps5vk_flush_cpu_cache((const void *)g_al_label, 64);
    const uint64_t original = __atomic_load_n((uint64_t *)(uintptr_t)MENU_PAD_GOT, __ATOMIC_ACQUIRE);
    if (!original || (original >= GAME_BASE && original < GAME_BASE + 0xe7c8000ull))
    {
        flog(EXP_LOG, "antilag: unresolved pad function, pacing disabled\n");
        return;
    }
    __atomic_store_n(&g_pad_orig, original, __ATOMIC_RELEASE);
    g_al_installed = al_set_pad(original, (uint64_t)(uintptr_t)&pad_read_hook);
    if (!g_al_installed)
        flog(EXP_LOG, "antilag: pad installation failed, pacing disabled\n");
    if (!sceVideoOutGetFlipStatus)
        flog(EXP_LOG, "antilag: VideoOut status unavailable, no display grid\n");
}

static void al_uninstall()
{
    __atomic_store_n(&g_al_enabled, false, __ATOMIC_RELEASE);
    // The original remains callable by a pad read already in progress.
    if (g_al_installed && !al_set_pad((uint64_t)(uintptr_t)&pad_read_hook,
                                     __atomic_load_n(&g_pad_orig, __ATOMIC_ACQUIRE)))
        flog(EXP_LOG, "antilag: pad restoration failed or slot changed\n");
    g_al_installed = false;
}

static void al_poll_switch()
{
    if (!g_al_installed)
        return;
    bool on = false;
    const int fd = open("/data/ps5-mv-antilag", O_RDONLY);
    if (fd >= 0)
    {
        char prefix[4] = {};
        const auto bytes = read(fd, prefix, 3);
        close(fd);
        on = bytes >= 0 && prefix[0] != '0' && strcmp(prefix, "off") != 0 && strcmp(prefix, "OFF") != 0;
    }
    if (on == __atomic_load_n(&g_al_enabled, __ATOMIC_ACQUIRE))
        return;
    {
        AlLock lock;
        g_al_pad = {};
        g_al_extra_margin_ns = g_al_watch_due = g_al_last_wake = 0;
        __atomic_store_n(&g_al_enabled, on, __ATOMIC_RELEASE);
    }
    flog(EXP_LOG, "antilag: %s (/data/ps5-mv-antilag)\n", on ? "on" : "off");
}

static void al_worker_poll()
{
    static uint64_t last_grid_poll, reported;
    const uint32_t label = al_read_label();
    const uint64_t now = tsc();
    int32_t handle;
    {
        AlLock lock;
        al_completion(label, now);
        handle = g_vo_handle;
    }
    if (handle >= 0 && sceVideoOutGetFlipStatus && now - last_grid_poll >= al_ticks(1000000))
    {
        last_grid_poll = now;
        uint64_t st[16] = {};
        if (sceVideoOutGetFlipStatus(handle, st) == 0)
        {
            AlLock lock;
            if (g_vo_handle == handle)
                al_shown(st[0], st[2]);
        }
    }
    const uint64_t flips = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
    if (flips < reported + 120)
        return;
    reported = flips - flips % 120;
    AlCounters stats;
    uint64_t cpu, exec, dt, period, margin;
    {
        AlLock lock;
        stats = g_al_stats;
        cpu = g_al_ren_cpu_ns;
        exec = g_al_gpu_exec_ns;
        dt = g_al_gpu_dt_ns;
        period = al_ns(g_al_period_ticks);
        margin = AL_BASE_MARGIN_NS + g_al_extra_margin_ns;
    }
    flog(EXP_LOG, "antilag: %s sleeps=%llu gpu_limited=%llu fps_limited=%llu avg_sleep_us=%llu "
                  "ren_cpu_us=%llu gpu_exec_us=%llu gpu_dt_us=%llu period_us=%llu margin_us=%llu "
                  "early_wakes=%llu bubbles=%llu label_failures=%llu\n",
         al_running() ? "on" : "off", (unsigned long long)stats.sleeps,
         (unsigned long long)stats.gpu_limited, (unsigned long long)stats.fps_limited,
         (unsigned long long)(stats.sleeps ? stats.total_ns / stats.sleeps / 1000 : 0),
         (unsigned long long)(cpu / 1000), (unsigned long long)(exec / 1000),
         (unsigned long long)(dt / 1000), (unsigned long long)(period / 1000),
         (unsigned long long)(margin / 1000), (unsigned long long)stats.early_wakes,
         (unsigned long long)stats.bubbles, (unsigned long long)stats.label_failures);
}
