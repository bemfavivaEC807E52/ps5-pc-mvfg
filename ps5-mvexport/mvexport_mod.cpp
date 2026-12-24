/* mvexport_mod.cpp - Lightweight PS5 Pure Native MV + Depth Exporter (Variant T passthrough).
 *
 * Zero Lossless.dll, zero reghook, zero extra 4K display buffers, zero on-console frame generation,
 * zero flip-rate override. Hooks:
 *   1. Fallback upscaler vtable slot 13 (0xb3d2db0) -> copies MV/Depth/Colour 32B GPU descriptors.
 *   2. sceAgcDcbSetFlip -> inlines the selected grid and optional VGA4/VGA5 UI dispatch, stamps
 *      a separate GPU completion label, then forwards original sceAgcDcbSetFlip untouched.
 *   3. scePadReadState -> optional pre-input pacing (/data/ps5-mv-antilag, default off).
 *
 * The build worker records PM4 for the next flip. The send worker:
 *   - Polls GPU completion marker, flushes CPU cache on the ring slot, computes live bad-vector stats.
 *   - Logs telemetry every 120 frames to /data/ps5-framegen-logs/ps5-mvexport.txt.
 *   - On /data/ps5-mv-capture: saves 5 binary snapshots (/data/ps5-mvexport-00-<seq>.bin .. 04-<seq>.bin).
 *   - On /data/ps5-mv-udp.txt ("<ip> <port> <vga5|vga4|vga3|vga2|vga1|raw160>"): streams UDP packets to PC.
 *   - On /data/ps5-mvexport-stop: restores the hooks and exits.
 */
#include "GS/Renderers/Vulkan/VKLoader.h"
#include "vk_mem_alloc.h"
#include "alloc_shared.h"
#include "mvexport_spv.h"
#include "mvexport_ui_spv.h"
#include "mvexport_ui.h"
#include "vga3_codec.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>

extern "C" {
void _init_env(void *process_parameters);
void _init(void);
void ps5vk_ps5_set_pool(void *base, uint64_t bytes);
void ps5vk_ps5_set_raw_view(VkImageView view, const uint32_t *words);
uint32_t ps5vk_ps5_build_inline(VkCommandBuffer cmd, uint32_t *dst, uint32_t max_words,
                                const void *wait_address, uint32_t wait_value, uint32_t *marker,
                                uint32_t marker_value);
void ps5vk_flush_cpu_cache(const void *address, size_t bytes);
void lsfg_heap_init(void *(*)(size_t), void (*)(void *), void *(*)(size_t, size_t),
                    void *(*)(void *, size_t), int (*)(void **, size_t, size_t));
void lsfg_heap_arena(void *base, size_t size);
void lsfg_heap_scope(int delta);
bool lsfg_heap_probe(void);
void lsfg_heap_add_chunk(void *base, size_t size);
int mprotect(void *addr, size_t len, int prot);
int setenv(const char *name, const char *value, int overwrite);
uint64_t sceKernelGetTscFrequency(void);
int64_t sceKernelGetDirectMemorySize(void);
int sceKernelQueryMemoryProtection(void *addr, void **start, void **end, uint32_t *prot) __attribute__((weak));
int32_t sceKernelAllocateDirectMemory(int64_t searchStart, int64_t searchEnd, size_t len, size_t alignment,
                                      int memoryType, int64_t *physAddrOut);
int32_t sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, int64_t directMemoryStart,
                                 size_t alignment);
uint32_t *sceAgcCbReleaseMem(void *buffer, uint8_t event, int16_t control, uint64_t a, int8_t b,
                             void *c, uint32_t d, uint64_t e, uint16_t f, uint16_t g, int8_t h, int32_t i);
uint32_t *sceAgcCbNop(void *cb, uint32_t dwords) __attribute__((weak));
}

#define PS5FG_LOG_DIR "/data/ps5-framegen-logs"
#define EXP_LOG       PS5FG_LOG_DIR "/ps5-mvexport.txt"
#define EXP_LOG_PREV  PS5FG_LOG_DIR "/ps5-mvexport-prev.txt"
#define MARKER_OK_LOG PS5FG_LOG_DIR "/ps5-lsfg-ok.txt"
#define GAME_BASE     0x400000ull
#define SETFLIP_GOT   (GAME_BASE + 0xa3eb6c0ull)

#define MV_ACTIVE_ADDR     (GAME_BASE + 0xb3d2138ull)
#define MV_OBJ_PSSR        (GAME_BASE + 0xb3d2b70ull)
#define MV_VT_PSSR         (GAME_BASE + 0xa34c440ull)
#define MV_APPLY_SLOT_PSSR (MV_VT_PSSR + 13ull * 8ull)
#define MV_APPLY_ORIG_PSSR (GAME_BASE + 0x62e6c60ull)
#define MV_OBJ_FALLBACK    (GAME_BASE + 0xb3d2db0ull)
#define MV_VT_FALLBACK     (GAME_BASE + 0xa34c4e0ull)
#define MV_APPLY_SLOT      (MV_VT_FALLBACK + 13ull * 8ull)
#define MV_APPLY_ORIG      (GAME_BASE + 0x62eae60ull)
// Update/render buffer indices at +0x58/+0x5c, selected by the thread flags at fs:-0xf0.
#define MV_BUFFER_INDEX_ADDR (GAME_BASE + 0xe6b6f90ull)

static constexpr size_t SLOT_BYTES = vga3::max_width * vga3::max_height * sizeof(vga3::Cell);
#define RING_N 8u
#define INLINED_Q_SIZE 32u
#define INLINE_MAX_WORDS 4096u
static constexpr uint32_t UDP_CHUNK_LEGACY = 1140u, UDP_CHUNK_V5 = 1400u;
#define VGA_HDR_LEN 60u
static_assert(VGA_HDR_LEN + UDP_CHUNK_V5 + 28u <= 1500u);
// The pacing multiplies the bytes of one frame on the wire by the TSC rate.
// Even at 16 GHz the product of the largest frame stays inside 64 bits.
static_assert((vga3::max_vga56_payload / UDP_CHUNK_V5 + 1u) * (UDP_CHUNK_V5 + VGA_HDR_LEN + 42ull) <=
              UINT64_MAX / 16000000000ull);

/* Driver log redirection (prebuilt ps5vk calls open/fopen renamed to these) */
static const char *ps5fg_log_path(const char *p, char *buf, size_t n)
{
    if (!p || strncmp(p, "/data/ps5-", 10) != 0 || strchr(p + 6, '/') || strlen(p) + sizeof(PS5FG_LOG_DIR) >= n)
        return p;
    snprintf(buf, n, PS5FG_LOG_DIR "/%s", p + 6);
    return buf;
}
extern "C" int ps5fg_log_open(const char *path, int flags, ...)
{
    int mode = 0;
    if (flags & O_CREAT)
    {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    char buf[192];
    return open(ps5fg_log_path(path, buf, sizeof(buf)), flags, mode);
}
extern "C" FILE *ps5fg_log_fopen(const char *path, const char *how)
{
    char buf[192];
    return fopen(ps5fg_log_path(path, buf, sizeof(buf)), how);
}

static void flog(const char *path, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof(buf))
        n = (int)sizeof(buf) - 1;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0)
    {
        (void)!write(fd, buf, (size_t)n);
        close(fd);
    }
}

static inline uint64_t tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static uint64_t g_tsc_hz = 1596300000ull;
static inline uint64_t tsc_to_us(uint64_t dt)
{
    return (dt * 1000000ull) / (g_tsc_hz ? g_tsc_hz : 1596300000ull);
}

static inline bool plausible_ptr(uint64_t p)
{
    return p >= 0x10000ull && (p & 7ull) == 0 && p < 0x0000800000000000ull;
}
static inline uint64_t ld64(uint64_t p, uint64_t off)
{
    return plausible_ptr(p) ? *(const volatile uint64_t *)(uintptr_t)(p + off) : 0;
}
static inline void decode_desc_size(uint32_t d1, uint32_t d2, uint32_t *w, uint32_t *h)
{
    *w = ((d1 >> 30) | ((d2 & 0xfffu) << 2)) + 1u;
    *h = ((d2 >> 14) & 0x3fffu) + 1u;
}

/* ---------------- Upscaler apply hook ---------------- */
typedef uint64_t (*fn6_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static uint64_t g_mv_slot_addr = 0;
static uint64_t g_mv_orig = 0;
static uint64_t g_mv_seq = 0;
static uint64_t g_mv_revision = 0;
// A nonzero token publishes one verified descriptor to the build and flip threads.
// Revoking it also invalidates already-recorded UI passes and pending ring readbacks.
static uint64_t g_ui_mapped = 0;
static uint64_t g_ui_revision = 0;
static uint32_t g_ui_words[8];
static bool g_ui_ready = false;
static uint64_t g_ui_suppressed = 0, g_ui_disarms = 0;
static uint32_t g_sparse_hits = 0;
static uint64_t g_mv_words[3][4];
static uint64_t g_mv_projection = 0;
static uint32_t g_mv_cut = 0;
static uint32_t g_mv_far = 0;
// Raw float bits of the upscaler's own sub-pixel jitter (x low, y high) and
// its kind: 0 unknown, 1 fallback TAAU, 2 PSSR.
static uint64_t g_mv_jitter = 0;
static uint32_t g_mv_jitter_kind = 0;
static uint64_t g_jit_last = 0;
static uint32_t g_jit_last_kind = 0;
static uint64_t g_jit_f8_bad = 0, g_jit_p_bad = 0;
static bool g_mv_valid = false;
static bool g_stop = false;

static inline uint32_t ld32(uint64_t address)
{
    return *(const volatile uint32_t *)(uintptr_t)address;
}

// Both apply functions choose their buffer index with these four instructions.
static inline uint32_t game_buffer_index(void)
{
    uint64_t tp;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(tp));
    const uint32_t flags = ld32(tp - 0xf0ull);
    return ld32(MV_BUFFER_INDEX_ADDR + ((flags & 0x26u) ? 0x5cull : 0x58ull));
}

// Exact x2 of a normal or zero float. The game stores jitter * (+-2, -+2).
static inline uint32_t f32_bits_times2(uint32_t bits)
{
    return (bits & 0x7f800000u) ? bits + 0x00800000u : bits;
}

static uint64_t mv_apply_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE) && plausible_ptr(c))
    {
        const volatile uint64_t *q = (const volatile uint64_t *)(uintptr_t)c;
        uint64_t s = __atomic_load_n(&g_mv_seq, __ATOMIC_RELAXED);
        if (!(s & 1) &&
            __atomic_compare_exchange_n(&g_mv_seq, &s, s + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        {
            // Integer loads only: the original apply still has to run after this.
            const bool pssr = g_mv_orig == MV_APPLY_ORIG_PSSR;
            uint64_t jitter = 0;
            uint32_t jitter_kind = 0;
            if (b == (pssr ? MV_OBJ_PSSR : MV_OBJ_FALLBACK))
            {
                // The previous fallback apply copied the jitter it used into its constants.
                if (g_jit_last_kind == 1u &&
                    (uint64_t(ld32(b + 0xf8)) | (uint64_t(ld32(b + 0xfc)) << 32)) != g_jit_last)
                    __atomic_add_fetch(&g_jit_f8_bad, 1, __ATOMIC_RELAXED);
                const uint32_t index = game_buffer_index();
                if (index < 2u)
                {
                    const uint64_t x = pssr ? b + 0xe0 + index * 4ull : b + 0x190 + index * 16ull;
                    const uint64_t y = pssr ? b + 0xe8 + index * 4ull : x + 4;
                    const uint32_t jx = ld32(x), jy = ld32(y);
                    jitter = uint64_t(jx) | (uint64_t(jy) << 32);
                    jitter_kind = pssr ? 2u : 1u;
                    // The camera projection takes (2x, -2y) on fallback and (-2x, 2y) on PSSR.
                    const uint32_t px = f32_bits_times2(jx) ^ (pssr ? 0x80000000u : 0u);
                    const uint32_t py = f32_bits_times2(jy) ^ (pssr ? 0u : 0x80000000u);
                    if (ld32(b + 0x0c + index * 8ull) != px || ld32(b + 0x10 + index * 8ull) != py)
                        __atomic_add_fetch(&g_jit_p_bad, 1, __ATOMIC_RELAXED);
                }
            }
            g_jit_last = jitter;
            g_jit_last_kind = jitter_kind;
            __atomic_store_n(&g_mv_jitter, jitter, __ATOMIC_RELAXED);
            __atomic_store_n(&g_mv_jitter_kind, jitter_kind, __ATOMIC_RELAXED);
            __atomic_store_n(&g_mv_far, uint32_t(q[8] >> 32), __ATOMIC_RELAXED);
            const int input_index[3] = {5, 1, 0}; /* motion, depth, colour */
            bool valid = true;
            bool changed = false;
            for (int t = 0; t < 3; t++)
            {
                const uint64_t desc = ld64(ld64(ld64(q[input_index[t]], 8), 0x28), 0x18);
                valid &= plausible_ptr(desc);
                for (int j = 0; j < 4; j++)
                {
                    const uint64_t w = ld64(desc, (uint64_t)j * 8);
                    changed |= w != __atomic_load_n(&g_mv_words[t][j], __ATOMIC_RELAXED);
                    __atomic_store_n(&g_mv_words[t][j], w, __ATOMIC_RELAXED);
                }
            }
            changed |= valid != __atomic_load_n(&g_mv_valid, __ATOMIC_RELAXED);
            __atomic_store_n(&g_mv_valid, valid, __ATOMIC_RELAXED);
            const uint64_t projection = (uint64_t(uint32_t(q[9])) << 32) | uint32_t(q[8]);
            __atomic_store_n(&g_mv_projection, projection, __ATOMIC_RELAXED);
            __atomic_store_n(&g_mv_cut, uint32_t(((q[7] >> 40) & 0xffu) != 0), __ATOMIC_RELAXED);
            if (changed)
            {
                __atomic_add_fetch(&g_mv_revision, 1, __ATOMIC_RELAXED);
                __atomic_store_n(&g_ui_mapped, 0, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&g_mv_seq, s + 2, __ATOMIC_RELEASE);
        }
    }
    return ((fn6_t)g_mv_orig)(a, b, c, d, e, f);
}

static bool mv_snapshot(uint32_t words[3][8], uint32_t *rw, uint32_t *rh, uint64_t *revision)
{
    for (int tries = 0; tries < 64; tries++)
    {
        const uint64_t s0 = __atomic_load_n(&g_mv_seq, __ATOMIC_ACQUIRE);
        if (s0 == 0 || (s0 & 1))
            continue;
        for (int t = 0; t < 3; t++)
            for (int j = 0; j < 4; j++)
            {
                const uint64_t w = __atomic_load_n(&g_mv_words[t][j], __ATOMIC_RELAXED);
                words[t][2 * j] = (uint32_t)w;
                words[t][2 * j + 1] = (uint32_t)(w >> 32);
            }
        const bool valid = __atomic_load_n(&g_mv_valid, __ATOMIC_RELAXED);
        *revision = __atomic_load_n(&g_mv_revision, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&g_mv_seq, __ATOMIC_RELAXED) == s0)
        {
            if (!valid)
                return false;
            decode_desc_size(words[0][1], words[0][2], rw, rh);
            return (*rw >= 256u && *rw <= 3840u && *rh >= 144u && *rh <= 2160u);
        }
    }
    return false;
}

static bool install_mv_hook(void)
{
    const uint64_t active = *(volatile uint64_t *)(uintptr_t)MV_ACTIVE_ADDR;
    const uint64_t vptr = plausible_ptr(active) ? *(volatile uint64_t *)(uintptr_t)active : 0;
    const bool is_pssr = (vptr == MV_VT_PSSR);
    const bool is_fb = (vptr == MV_VT_FALLBACK);
    if (!is_pssr && !is_fb)
    {
        flog(EXP_LOG, "mv_hook: unknown active=%#llx vptr=%#llx\n", (unsigned long long)active, (unsigned long long)vptr);
        return false;
    }
    const uint64_t slot = is_pssr ? MV_APPLY_SLOT_PSSR : MV_APPLY_SLOT;
    const uint64_t expected = is_pssr ? MV_APPLY_ORIG_PSSR : MV_APPLY_ORIG;
    const uint64_t cur = *(volatile uint64_t *)(uintptr_t)slot;
    if (cur != expected)
    {
        flog(EXP_LOG, "mv_hook: slot %#llx has %#llx (expected %#llx)\n", (unsigned long long)slot,
             (unsigned long long)cur, (unsigned long long)expected);
        return false;
    }
    const uint64_t page = slot & ~0x3fffull;
    if (mprotect((void *)(uintptr_t)page, 0x4000, 0x3) != 0)
        return false;
    g_mv_orig = cur;
    g_mv_slot_addr = slot;
    *(volatile uint64_t *)(uintptr_t)slot = (uint64_t)(uintptr_t)&mv_apply_hook;
    (void)mprotect((void *)(uintptr_t)page, 0x4000, 0x1);
    flog(EXP_LOG, "mv_hook: installed on %s (%#llx)\n", is_pssr ? "PSSR" : "fallback", (unsigned long long)slot);
    return true;
}

static bool uninstall_mv_hook(void)
{
    if (!g_mv_slot_addr || !g_mv_orig)
        return true;
    const uint64_t page = g_mv_slot_addr & ~0x3fffull;
    if (mprotect((void *)(uintptr_t)page, 0x4000, 0x3) != 0)
        return false;
    *(volatile uint64_t *)(uintptr_t)g_mv_slot_addr = g_mv_orig;
    return mprotect((void *)(uintptr_t)page, 0x4000, 0x1) == 0;
}

/* ---------------- GPU export ring & Variant T passthrough flip hook ---------------- */
struct agc_cb_head
{
    uint32_t *bottom, *top, *up, *down;
};

enum
{
    SLOT_FREE = 0,
    SLOT_BUILDING = 1,
    SLOT_READY = 2,
    SLOT_INLINED = 3,
    SLOT_CONSUMING = 4
};

enum UdpMode { UDP_OFF = 0, UDP_VGA2 = 1, UDP_VGA1_320 = 2, UDP_VGA1_160 = 3,
               UDP_VGA3 = 4, UDP_VGA4 = 5, UDP_VGA5 = 6 };

static bool sends_ui(UdpMode mode)
{
    return mode == UDP_VGA4 || mode == UDP_VGA5;
}

struct inline_slot
{
    int state;
    UdpMode mode;
    uint32_t gw, gh;
    uint64_t seq;
    uint64_t mv_revision;
    uint64_t flip_tsc;
    uint32_t words;
    uint32_t rw, rh;
    uint32_t cut;
    uint32_t jitter_kind;
    uint64_t jitter;
    float fov, near_m;
    uint32_t buf[INLINE_MAX_WORDS];
    uint64_t ui_generation;
    uint32_t ui_words;
    uint32_t ui_buf[INLINE_MAX_WORDS];
};

static inline_slot g_slots[RING_N];
static VkDevice g_device = VK_NULL_HANDLE;
static VmaAllocator g_allocator = VK_NULL_HANDLE;
static VkCommandPool g_cpool = VK_NULL_HANDLE;
static VkCommandBuffer g_cmds[RING_N] = {};
static VkPipelineLayout g_playout = VK_NULL_HANDLE;
static VkPipeline g_pipe = VK_NULL_HANDLE;
static VkImageView g_views[4] = {};
static VkDescriptorSet g_sets[RING_N] = {};
static VkBuffer g_ring_bufs[RING_N] = {};
static vga3::Cell *g_ring_mapped[RING_N] = {};
static VkPipelineLayout g_ui_layout = VK_NULL_HANDLE;
static VkPipeline g_ui_pipe = VK_NULL_HANDLE;
static VkCommandBuffer g_ui_cmds[RING_N] = {};
static VkDescriptorSet g_ui_sets[RING_N] = {};
static VkBuffer g_ui_bufs[RING_N] = {};
static uint32_t *g_ui_data[RING_N] = {};
static volatile uint32_t *g_marker = nullptr;

static uint64_t g_orig_setflip = 0;
static bool g_armed = false;
static bool g_inline_ok = true;
static uint64_t g_flip_seq = 0;
static uint64_t g_last_flip_mv_seq = 0;
static uint64_t g_boot_tsc = 0;
static uint64_t g_inline_hits = 0, g_inline_misses = 0, g_inline_bad = 0, g_idle_flips = 0;
static uint64_t g_slot_busy = 0, g_q_drops = 0, g_desc_misses = 0, g_build_fail = 0;

/* SetFlip is the producer. The sender keeps the FIFO head until its GPU marker
 * passes; each queued item owns a unique slot, including across a timeout. */
static_assert(INLINED_Q_SIZE > RING_N && (INLINED_Q_SIZE & (INLINED_Q_SIZE - 1)) == 0);
static uint64_t g_inlined_q[INLINED_Q_SIZE];
alignas(64) static uint32_t g_q_write = 0;
alignas(64) static uint32_t g_q_read = 0;

static uint64_t ui_generation(uint64_t revision)
{
    const uint64_t token = __atomic_load_n(&g_ui_mapped, __ATOMIC_ACQUIRE);
    return token && __atomic_load_n(&g_ui_ready, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&g_ui_revision, __ATOMIC_RELAXED) == revision &&
           __atomic_load_n(&g_mv_revision, __ATOMIC_ACQUIRE) == revision ? token : 0;
}

static void inline_export_into(void *cb, uint64_t prev)
{
    if (!g_inline_ok || prev == 0 || !cb || !sceAgcCbNop)
        return;

    const uint32_t write = __atomic_load_n(&g_q_write, __ATOMIC_RELAXED);
    if (write - __atomic_load_n(&g_q_read, __ATOMIC_ACQUIRE) >= INLINED_Q_SIZE)
    {
        __atomic_add_fetch(&g_q_drops, 1, __ATOMIC_RELAXED);
        return;
    }
    inline_slot &s = g_slots[prev % RING_N];
    int expect = SLOT_READY;
    if (__atomic_load_n(&s.state, __ATOMIC_ACQUIRE) != SLOT_READY ||
        __atomic_load_n(&s.seq, __ATOMIC_RELAXED) != prev ||
        !__atomic_compare_exchange_n(&s.state, &expect, SLOT_INLINED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        __atomic_add_fetch(&g_inline_misses, 1, __ATOMIC_RELAXED);
        return;
    }

    /* The driver copies raw image descriptors when recording the dispatch.
     * An upscaler update can change them between that recording and SetFlip. */
    const uint64_t mv_seq = __atomic_load_n(&g_mv_seq, __ATOMIC_ACQUIRE);
    const uint64_t revision = __atomic_load_n(&g_mv_revision, __ATOMIC_RELAXED);
    const uint64_t projection = __atomic_load_n(&g_mv_projection, __ATOMIC_RELAXED);
    const uint32_t cut = __atomic_load_n(&g_mv_cut, __ATOMIC_RELAXED);
    const uint64_t jitter = __atomic_load_n(&g_mv_jitter, __ATOMIC_RELAXED);
    const uint32_t jitter_kind = __atomic_load_n(&g_mv_jitter_kind, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (mv_seq == g_last_flip_mv_seq)
    {
        /* No 3D upscaler pass ran since the previous flip (2D pause menu / map / load screen). */
        __atomic_add_fetch(&g_idle_flips, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&s.state, SLOT_FREE, __ATOMIC_RELEASE);
        return;
    }
    if ((mv_seq & 1) || revision != s.mv_revision ||
        __atomic_load_n(&g_mv_seq, __ATOMIC_RELAXED) != mv_seq)
    {
        __atomic_add_fetch(&g_desc_misses, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_inline_misses, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&s.state, SLOT_FREE, __ATOMIC_RELEASE);
        return;
    }
    s.cut = cut;
    s.jitter = jitter;
    s.jitter_kind = jitter_kind;
    const uint32_t fbits = (uint32_t)(projection >> 32);
    const uint32_t nbits = (uint32_t)projection;
    memcpy(&s.fov, &fbits, sizeof(fbits));
    memcpy(&s.near_m, &nbits, sizeof(nbits));

    agc_cb_head *const c = (agc_cb_head *)cb;
    if (c->bottom > c->up || c->up > c->down)
    {
        if (__atomic_load_n(&g_inline_hits, __ATOMIC_RELAXED) == 0)
            g_inline_ok = false;
        __atomic_add_fetch(&g_inline_bad, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&s.state, SLOT_FREE, __ATOMIC_RELEASE);
        return;
    }
    // The mapping, UDP mode or content guard may have changed since recording.
    // Only one stream is submitted. Both use this slot's original completion marker.
    if (s.ui_generation && s.ui_generation != ui_generation(revision))
        s.ui_generation = 0;
    const uint32_t nw = s.ui_generation ? s.ui_words : s.words;
    /* Flush game render targets right before inlining our compute dispatch (skip during 2D idle flips). */
    (void)sceAgcCbReleaseMem(cb, 45, 12, 1, 0, nullptr, 0, 0, 0, 1, 0, 0);
    uint32_t *const p = sceAgcCbNop(cb, nw);
    const int64_t delta = p ? (int64_t)(c->up - p) : -1;
    if (!p || (delta != (int64_t)nw && delta != (int64_t)nw + 1))
    {
        if (__atomic_load_n(&g_inline_hits, __ATOMIC_RELAXED) == 0)
            g_inline_ok = false;
        __atomic_add_fetch(&g_inline_bad, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&s.state, SLOT_FREE, __ATOMIC_RELEASE);
        return;
    }
    memcpy(p, s.ui_generation ? s.ui_buf : s.buf, (size_t)nw * sizeof(uint32_t));
    if (delta == (int64_t)nw + 1)
        p[nw] = 0xffff1000u;
    s.flip_tsc = tsc();
    g_last_flip_mv_seq = mv_seq;
    g_inlined_q[write & (INLINED_Q_SIZE - 1)] = prev;
    __atomic_store_n(&g_q_write, write + 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_inline_hits, 1, __ATOMIC_RELAXED);
}

#include "antilag_mv.h"

static uint64_t flip_hook(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    if (__atomic_load_n(&g_armed, __ATOMIC_ACQUIRE) && !__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE))
    {
        const uint64_t flip_entry = tsc();
        const uint64_t prev = __atomic_load_n(&g_flip_seq, __ATOMIC_RELAXED);
        const uint64_t n = prev + 1;
        al_flip_entry(prev, flip_entry);
        inline_export_into((void *)a, prev);
        al_flip((void *)a, (int32_t)b, n);
        __atomic_store_n(&g_flip_seq, n, __ATOMIC_RELEASE);
    }
    /* Variant T: always forward the original flip completely untouched (zero added PS5 display latency). */
    return ((fn6_t)g_orig_setflip)(a, b, c, d, e, f);
}

static bool write_setflip_got(uint64_t val)
{
    const uint64_t page = SETFLIP_GOT & ~0x3fffull;
    if (mprotect((void *)(uintptr_t)page, 0x4000, 0x3) != 0)
        return false;
    *(volatile uint64_t *)(uintptr_t)SETFLIP_GOT = val;
    if (mprotect((void *)(uintptr_t)page, 0x4000, 0x1) != 0)
        flog(EXP_LOG, "mvexport: failed to restore read-only SetFlip page errno=%d\n", errno);
    return true;
}

/* ---------------- CRC32 + VGA1..VGA5 UDP streaming ---------------- */
static inline void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline void put_be64(uint8_t *p, uint64_t v) { put_be32(p, (uint32_t)(v >> 32)); put_be32(p + 4, (uint32_t)v); }

static bool parse_ipv4(const char *s, uint32_t *out_net)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
        return false;
    uint8_t oct[4] = {(uint8_t)a, (uint8_t)b, (uint8_t)c, (uint8_t)d};
    memcpy(out_net, oct, 4);
    return true;
}

static int g_udp_fd = -1;
static struct sockaddr_in g_udp_dst = {};
static UdpMode g_udp_mode = UDP_OFF;
// Sender thread only. "vga54" is VGA5 with the per-frame extension block.
// "vga55" also raises the sparse limit and states a truncated map's floor.
// "vga56" is "vga55" with the colour hints of the mixed cells it sends.
static uint8_t g_udp_ext_version = 0;
static bool g_udp_hints = false;
// Older PC builds reject any nonzero FrameExt byte 5. Only peers
// configured as vga58 use non-sky priority and receive the new bit.
static bool g_udp_sky_flag = false;
static uint64_t g_sparse_trunc = 0, g_sky_trunc = 0;
// Since the last stats line: the most mixed cells in one frame before the
// limit, the highest floor of a truncated map, and the largest frame on the
// wire with the longest time to encode and to send one.
static uint32_t g_sparse_raw_max = 0, g_sparse_floor_max = 0;
static uint32_t g_udp_wire_max = 0, g_udp_enc_us_max = 0, g_udp_send_us_max = 0;
static uint32_t g_stream_id = 0x50353031u; /* randomized per boot from tsc() */
static uint16_t g_disp_w = 2560u, g_disp_h = 1440u;
static uint64_t g_udp_ok = 0, g_udp_err = 0, g_udp_bytes_acc = 0, g_udp_enc_us_acc = 0, g_udp_send_us_acc = 0;
static uint64_t g_udp_retries = 0;
static int g_udp_last_errno = 0;

static UdpMode poll_udp_cfg(void)
{
    FILE *f = fopen("/data/ps5-mv-udp.txt", "r");
    if (!f)
        return UDP_OFF;
    char ip[64] = {}, mode_str[32] = {};
    unsigned port = 45941, dw = 0, dh = 0;
    int got = fscanf(f, "%63s %u %31s %u %u", ip, &port, mode_str, &dw, &dh);
    fclose(f);
    uint32_t net_ip = 0;
    if (got < 2 || !parse_ipv4(ip, &net_ip) || port == 0 || port > 65535)
        return UDP_OFF;
    UdpMode m = UDP_VGA2;
    g_udp_sky_flag = got >= 3 && strcmp(mode_str, "vga58") == 0;
    g_udp_hints = g_udp_sky_flag || (got >= 3 && strcmp(mode_str, "vga56") == 0);
    g_udp_ext_version = got < 3 ? 0 : (g_udp_hints || strcmp(mode_str, "vga55") == 0) ? vga3::frame_ext55_version :
                        strcmp(mode_str, "vga54") == 0 ? vga3::frame_ext_version : 0;
    if (got >= 3)
    {
        if (strcmp(mode_str, "vga5") == 0 || g_udp_ext_version)
            m = UDP_VGA5;
        else if (strcmp(mode_str, "vga4") == 0)
            m = UDP_VGA4;
        else if (strcmp(mode_str, "vga3") == 0)
            m = UDP_VGA3;
        else if (strcmp(mode_str, "vga1") == 0 || strcmp(mode_str, "raw320") == 0)
            m = UDP_VGA1_320;
        else if (strcmp(mode_str, "raw160") == 0)
            m = UDP_VGA1_160;
    }
    if (got >= 5 && dw >= 192u && dw <= 8192u && dh >= 8u && dh <= 8192u)
    {
        g_disp_w = (uint16_t)dw;
        g_disp_h = (uint16_t)dh;
    }
    else
    {
        g_disp_w = 2560u;
        g_disp_h = 1440u;
    }
    if (g_udp_fd < 0)
    {
        g_udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (g_udp_fd < 0)
        {
            g_udp_last_errno = errno;
            flog(EXP_LOG, "udp: socket() failed errno=%d\n", g_udp_last_errno);
            return UDP_OFF;
        }
        int sndbuf = 1024 * 1024;
        (void)setsockopt(g_udp_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        flog(EXP_LOG, "udp: socket fd=%d ready -> %s:%u mode=%d vga58=%u disp=%ux%u\n",
             g_udp_fd, ip, port, (int)m, (unsigned)g_udp_sky_flag, g_disp_w, g_disp_h);
    }
    memset(&g_udp_dst, 0, sizeof(g_udp_dst));
    g_udp_dst.sin_len = sizeof(g_udp_dst);
    g_udp_dst.sin_family = AF_INET;
    g_udp_dst.sin_port = htons((uint16_t)port);
    memcpy(&g_udp_dst.sin_addr, &net_ip, 4);
    return m;
}

// The sender owns file I/O, memory queries and content checks. The build and
// render threads only inspect the published token and immutable slot data.
struct ui_control
{
    static constexpr const char *path = "/data/ps5-mv-uidesc.txt";
    uint64_t revision = UINT64_MAX, serial = 0, addr = 0;
    uint64_t high_since = 0, last_sample = 0, disarm_until = 0;
    uint32_t last_strong_pct = 0;
    struct timespec mtime = {};
    bool present = false, manual = false;
    uint32_t descriptor[8] = {};

    bool refresh_override()
    {
        struct stat st = {};
        const bool found = stat(path, &st) == 0;
        if (found == present && (!found || (mtime.tv_sec == st.st_mtim.tv_sec && mtime.tv_nsec == st.st_mtim.tv_nsec)))
            return false;
        present = found;
        mtime = st.st_mtim;
        manual = false;
        if (found)
        {
            char text[256] = {};
            FILE *f = fopen(path, "r");
            if (f)
            {
                const size_t bytes = fread(text, 1, sizeof(text), f);
                manual = !ferror(f) && bytes < sizeof(text) && !memchr(text, 0, bytes) &&
                         mv_ui::parse_descriptor(text, descriptor);
                fclose(f);
            }
            if (!manual)
                flog(EXP_LOG, "ui_mask: invalid %s, using built-in profile\n", path);
        }
        return true;
    }

    void poll(bool periodic)
    {
        if (!sends_ui(__atomic_load_n(&g_udp_mode, __ATOMIC_ACQUIRE)) ||
            !__atomic_load_n(&g_ui_ready, __ATOMIC_ACQUIRE))
            return;
        const uint64_t rev = __atomic_load_n(&g_mv_revision, __ATOMIC_ACQUIRE);
        const bool expired = disarm_until && tsc() >= disarm_until;
        if (!periodic && revision == rev && !expired)
            return;
        const bool changed = (periodic && refresh_override()) || revision != rev;
        if (changed || expired)
        {
            __atomic_store_n(&g_ui_mapped, 0, __ATOMIC_RELEASE);
            revision = rev;
            disarm_until = 0;
            high_since = 0;
        }
        if (disarm_until)
            return;

        uint32_t images[3][8], rw, rh;
        uint64_t snapshot_rev;
        if (!mv_snapshot(images, &rw, &rh, &snapshot_rev) || snapshot_rev != rev)
        {
            __atomic_store_n(&g_ui_mapped, 0, __ATOMIC_RELEASE);
            return;
        }
        const int64_t direct_bytes = sceKernelGetDirectMemorySize();
        if (!manual && (direct_bytes < 0 || !mv_ui::known_descriptor(uint64_t(direct_bytes), rh, descriptor)))
        {
            __atomic_store_n(&g_ui_mapped, 0, __ATOMIC_RELEASE);
            if (changed || addr)
                flog(EXP_LOG, "ui_mask: untrusted direct memory (%lld bytes), no built-in profile\n",
                     (long long)direct_bytes);
            addr = high_since = 0;
            return;
        }
        const bool valid = mv_ui::mapped(sceKernelQueryMemoryProtection, descriptor);
        const bool was_valid = ui_generation(rev) != 0;
        if (!valid || !was_valid || addr != mv_ui::base(descriptor))
        {
            __atomic_store_n(&g_ui_mapped, 0, __ATOMIC_RELEASE);
            high_since = 0;
            addr = mv_ui::base(descriptor);
            if (changed || valid != was_valid)
                flog(EXP_LOG, "ui_mask: %s base=%#llx meta=%#llx render=%ux%u mapped=%d\n",
                     manual ? "override" : "profile", (unsigned long long)addr,
                     (unsigned long long)descriptor[7] << 16, rw, rh, valid);
            if (!valid)
                return;
            for (int i = 0; i < 8; ++i)
                __atomic_store_n(&g_ui_words[i], descriptor[i], __ATOMIC_RELAXED);
            __atomic_store_n(&g_ui_revision, rev, __ATOMIC_RELAXED);
            __atomic_store_n(&g_ui_mapped, ++serial, __ATOMIC_RELEASE);
            // An apply or a failed UI recording can race a mapping query.
            if (__atomic_load_n(&g_mv_revision, __ATOMIC_ACQUIRE) != rev ||
                !__atomic_load_n(&g_ui_ready, __ATOMIC_ACQUIRE))
                __atomic_store_n(&g_ui_mapped, 0, __ATOMIC_RELEASE);
        }
    }

    const uint32_t *read_mask(const inline_slot &s, uint32_t si)
    {
        if (!s.ui_generation || s.ui_generation != ui_generation(s.mv_revision))
        {
            high_since = 0;
            return nullptr;
        }
        const uint32_t *words = g_ui_data[si];
        ps5vk_flush_cpu_cache(words, vga3::ui_raw_bytes);
        constexpr uint32_t total = vga3::ui_width * vga3::ui_height;
        const uint32_t strong = mv_ui::strong_cells(words);
        last_strong_pct = uint32_t(strong * 100ull / total);
        // Count consecutive sampled flips, including those suppressed below.
        if (strong <= total * 85u / 100u)
            high_since = 0;
        else if (!high_since || s.flip_tsc - last_sample > g_tsc_hz / 4)
            high_since = s.flip_tsc;
        else if (s.flip_tsc - high_since > 15 * g_tsc_hz)
        {
            __atomic_store_n(&g_ui_mapped, 0, __ATOMIC_RELEASE);
            disarm_until = s.flip_tsc + 30 * g_tsc_hz;
            ++g_ui_disarms;
            high_since = 0;
            last_sample = s.flip_tsc;
            flog(EXP_LOG, "ui_mask: cooldown-disarmed 30s (>85%% strong for >15s; strong=%u%% base=%#llx; override via %s)\n",
                 last_strong_pct, (unsigned long long)addr, path);
            return nullptr;
        }
        last_sample = s.flip_tsc;
        if (strong > total / 2)
        {
            ++g_ui_suppressed;
            return nullptr;
        }
        return s.ui_generation == ui_generation(s.mv_revision) ? words : nullptr;
    }
};

static uint8_t g_raw_payload[vga3::legacy_width * vga3::legacy_height * 6u];
static_assert(sizeof(g_raw_payload) == 320u * 180u * 6u);
static uint8_t g_comp_payload[vga3::max_vga56_payload];
static vga3::Workspace g_codec_workspace;

static bool valid_fov(float fov)
{
    return fov >= 0.1f && fov <= 3.1f;
}

// Sample offset of the frame's render texels in render pixels (+X right, +Y
// down). The fallback upscaler stores it directly; PSSR stores the image shift.
static bool slot_jitter(const inline_slot &s, float offset[2])
{
    if (!s.jitter_kind)
        return false;
    const uint32_t bits[2] = {uint32_t(s.jitter), uint32_t(s.jitter >> 32)};
    float raw[2];
    memcpy(raw, bits, sizeof(raw));
    const float sign = s.jitter_kind == 2u ? -1.0f : 1.0f;
    offset[0] = sign * raw[0];
    offset[1] = sign * raw[1];
    // Also rejects NaN.
    return __builtin_fabsf(offset[0]) <= 1.0f && __builtin_fabsf(offset[1]) <= 1.0f;
}

static void send_udp_frame(const inline_slot &s, const vga3::Cell *cells, const uint32_t *ui_words,
                           uint32_t flags, uint64_t src_us)
{
    if (s.mode == UDP_OFF || g_udp_fd < 0)
        return;
    const bool vga5 = s.mode == UDP_VGA5;
    if (s.gw != (vga5 ? vga3::v5_width : vga3::legacy_width) ||
        s.gh != (vga5 ? vga3::v5_height : vga3::legacy_height))
    {
        ++g_udp_err;
        return;
    }

    const uint64_t t0 = tsc();
    const uint8_t *payload = nullptr;
    g_sparse_hits = 0;
    size_t payload_len = 0;
    uint16_t gw = uint16_t(s.gw), gh = uint16_t(s.gh);
    const char *magic = "VGA1";
    uint8_t ver = 1;

    if (s.mode == UDP_VGA3 || sends_ui(s.mode))
    {
        vga3::Payload encoded{};
        if (vga5)
        {
            magic = "VGA5";
            ver = 5;
            const bool vga55 = g_udp_ext_version == vga3::frame_ext55_version;
            encoded = vga3::encode_vga5_payload(cells, gw, gh, g_comp_payload,
                                                 sizeof(g_comp_payload) - vga3::frame_ext55_bytes, g_codec_workspace,
                                                 ui_words, vga55 ? vga3::v56_sparse_limit : vga3::v5_sparse_limit,
                                                 g_udp_hints, g_udp_sky_flag);
            g_sparse_trunc += (encoded.flags & vga3::has_sparse_truncated) != 0;
            g_sky_trunc += (encoded.ext_flags & vga3::frame_ext_flag_sky_only_trunc) != 0;
            if (encoded.sparse_hits > g_sparse_raw_max)
                g_sparse_raw_max = encoded.sparse_hits;
            if (encoded.sparse_floor > g_sparse_floor_max)
                g_sparse_floor_max = encoded.sparse_floor;
            float offset[2];
            if (g_udp_ext_version && slot_jitter(s, offset))
            {
                const vga3::FrameExt ext{int16_t(__builtin_lrintf(offset[0] * 16384.0f)),
                                         int16_t(__builtin_lrintf(offset[1] * 16384.0f)), uint8_t(s.jitter_kind),
                                         g_udp_ext_version};
                encoded = vga3::append_frame_ext(encoded, g_comp_payload, sizeof(g_comp_payload), ext);
            }
        }
        else if (s.mode == UDP_VGA4)
        {
            magic = "VGA4";
            ver = 4;
            encoded = vga3::encode_vga4_payload(cells, gw, gh, g_comp_payload, vga3::max_payload,
                                                 g_codec_workspace, ui_words);
        }
        else
        {
            magic = "VGA3";
            ver = 3;
            encoded = vga3::encode_vga3_payload(cells, gw, gh, g_comp_payload, vga3::max_vga3_payload,
                                                 g_codec_workspace);
        }
        payload_len = encoded.bytes;
        // All layered versions store the actual post-cap count as BE16 at +2.
        if (payload_len)
            g_sparse_hits = (uint32_t(g_comp_payload[2]) << 8) | g_comp_payload[3];
        flags |= encoded.flags;
        payload = g_comp_payload;
    }
    else if (s.mode == UDP_VGA2)
    {
        magic = "VGA2";
        ver = 2;
        payload_len = vga3::encode_primary_strips<false>(cells, gw, gh, g_comp_payload,
                                                         vga3::max_vga3_payload, g_codec_workspace);
        payload = g_comp_payload;
    }
    else if (s.mode == UDP_VGA1_160)
    {
        gw = 160; gh = 90;
        uint8_t *dst = g_raw_payload;
        for (uint32_t y = 0; y < 90; y++)
        {
            for (uint32_t x = 0; x < 160; x++)
            {
                const uint32_t idx = (y * 2u) * s.gw + (x * 2u);
                const uint32_t w0 = cells[idx].w0;
                const uint32_t w1 = cells[idx].w1;
                dst[0] = (uint8_t)(w0 & 0xffu);
                dst[1] = (uint8_t)((w0 >> 8) & 0xffu);
                dst[2] = (uint8_t)((w0 >> 16) & 0xffu);
                dst[3] = (uint8_t)((w0 >> 24) & 0xffu);
                dst[4] = (uint8_t)(w1 & 0xffu);
                dst[5] = (uint8_t)((w1 >> 8) & 0xffu);
                dst += 6;
            }
        }
        payload = g_raw_payload;
        payload_len = 160u * 90u * 6u;
    }
    else if (s.mode == UDP_VGA1_320)
    {
        uint8_t *dst = g_raw_payload;
        for (uint32_t i = 0; i < s.gw * s.gh; i++)
        {
            const uint32_t w0 = cells[i].w0;
            const uint32_t w1 = cells[i].w1;
            dst[0] = (uint8_t)(w0 & 0xffu);
            dst[1] = (uint8_t)((w0 >> 8) & 0xffu);
            dst[2] = (uint8_t)((w0 >> 16) & 0xffu);
            dst[3] = (uint8_t)((w0 >> 24) & 0xffu);
            dst[4] = (uint8_t)(w1 & 0xffu);
            dst[5] = (uint8_t)((w1 >> 8) & 0xffu);
            dst += 6;
        }
        payload = g_raw_payload;
        payload_len = sizeof(g_raw_payload);
    }
    if (!payload_len)
    {
        ++g_udp_err;
        return;
    }
    const uint64_t t1 = tsc();

    uint8_t hdr[VGA_HDR_LEN];
    memcpy(hdr, magic, 4);
    hdr[4] = ver;
    hdr[5] = (uint8_t)(flags & 0xffu);
    put_be16(hdr + 6, VGA_HDR_LEN);
    put_be32(hdr + 8, g_stream_id);
    put_be32(hdr + 12, (uint32_t)s.seq);
    put_be32(hdr + 16, (uint32_t)(s.seq > 0 ? s.seq - 1 : 0));
    put_be64(hdr + 20, src_us);
    put_be16(hdr + 28, (uint16_t)s.rw);
    put_be16(hdr + 30, (uint16_t)s.rh);
    put_be16(hdr + 32, g_disp_w); /* target capture display width */
    put_be16(hdr + 34, g_disp_h); /* target capture display height */
    put_be16(hdr + 36, gw);
    put_be16(hdr + 38, gh);
    uint32_t near_bits = 0, fov_bits = 0;
    const float near_m = (s.near_m >= 0.001f && s.near_m <= 10.0f) ? s.near_m : 0.05f;
    const float fov_use = valid_fov(s.fov) ? s.fov : 1.05f;
    memcpy(&near_bits, &near_m, 4);
    memcpy(&fov_bits, &fov_use, 4);
    put_be32(hdr + 40, near_bits);
    put_be32(hdr + 44, fov_bits);
    put_be32(hdr + 48, (uint32_t)payload_len);
    uint32_t crc = vga3::crc32(0, hdr, 52);
    crc = vga3::crc32(crc, payload, payload_len);
    put_be32(hdr + 52, crc);

    const size_t chunk = vga5 ? UDP_CHUNK_V5 : UDP_CHUNK_LEGACY;
    const uint16_t chunks = (uint16_t)((payload_len + chunk - 1u) / chunk);
    put_be16(hdr + 58, chunks);

    uint8_t pkt[VGA_HDR_LEN + UDP_CHUNK_V5];
    uint64_t send_origin_tsc = vga5 ? tsc() : 0;
    uint64_t paced_bytes = 0;
    unsigned frame_retries = 0;
    bool ok = true;
    for (uint16_t ci = 0; ci < chunks; ci++)
    {
        if (vga5 && ci > 0 && (ci & 3u) == 0u)
        {
            // 800 Mbit/s on the wire. Account for actual successful packet
            // lengths and the time already spent inside sendto().
            const uint64_t target_tsc = send_origin_tsc + vga3::pace_ticks(paced_bytes, g_tsc_hz);
            const uint64_t batch_cap = tsc() + (500ull * g_tsc_hz) / 1000000ull;
            const uint64_t deadline = int64_t(target_tsc - batch_cap) > 0 ? batch_cap : target_tsc;
            while (int64_t(deadline - tsc()) > 0)
                __builtin_ia32_pause();
        }
        const size_t off = (size_t)ci * chunk;
        const size_t len = (off + chunk <= payload_len) ? chunk : (payload_len - off);
        put_be16(hdr + 56, ci);
        memcpy(pkt, hdr, VGA_HDR_LEN);
        memcpy(pkt + VGA_HDR_LEN, payload + off, len);
        for (unsigned packet_retries = 0; ; ++packet_retries)
        {
            const ssize_t r = sendto(g_udp_fd, pkt, VGA_HDR_LEN + len, MSG_DONTWAIT,
                                     (const struct sockaddr *)&g_udp_dst, sizeof(g_udp_dst));
            if (r >= 0)
                break;
            const int error = errno;
            if (!vga5 || packet_retries >= 3u || frame_retries >= 8u ||
                (error != EAGAIN && error != EWOULDBLOCK && error != ENOBUFS))
            {
                g_udp_last_errno = error;
                ok = false;
                break;
            }
            ++frame_retries;
            ++g_udp_retries;
            const uint64_t retry_at = tsc() + (100ull * g_tsc_hz) / 1000000ull;
            while (int64_t(retry_at - tsc()) > 0)
                __builtin_ia32_pause();
            // The backoff must not buy a catch-up burst on the next batch.
            send_origin_tsc = tsc();
            paced_bytes = 0;
        }
        if (!ok)
            break;
        if (vga5)
            paced_bytes += len + VGA_HDR_LEN + 42u;
    }
    const uint64_t t2 = tsc();
    if (ok)
    {
        const uint64_t wire = payload_len + (size_t)chunks * VGA_HDR_LEN;
        const uint64_t enc_us = tsc_to_us(t1 - t0), send_us = tsc_to_us(t2 - t1);
        g_udp_ok++;
        g_udp_bytes_acc += wire;
        g_udp_enc_us_acc += enc_us;
        g_udp_send_us_acc += send_us;
        if (wire > g_udp_wire_max)
            g_udp_wire_max = (uint32_t)wire;
        if (enc_us > g_udp_enc_us_max)
            g_udp_enc_us_max = (uint32_t)enc_us;
        if (send_us > g_udp_send_us_max)
            g_udp_send_us_max = (uint32_t)send_us;
    }
    else
    {
        g_udp_err++;
    }
}

/* ---------------- Snapshot saver ---------------- */
struct snap_hdr
{
    char magic[4]; /* "MVEX" */
    uint32_t version;
    uint64_t seq;
    uint32_t rw, rh, grid_w, grid_h;
    uint32_t bad_cells, sentinel_cells, valid_cells, cut_flag;
    float fov_y, max_mv_px, min_d, max_d;
};

static void save_snapshot(const char *tag, int idx, const inline_slot &s, const vga3::Cell *cells,
                          uint32_t bad, uint32_t sent, uint32_t valid, float max_mv, float min_d, float max_d)
{
    char path[128];
    snprintf(path, sizeof(path), "/data/ps5-mvexport-%s%02d-%llu.bin", tag, idx, (unsigned long long)s.seq);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0)
        return;
    snap_hdr h = {};
    memcpy(h.magic, "MVEX", 4);
    h.version = 1;
    h.seq = s.seq;
    h.rw = s.rw;
    h.rh = s.rh;
    h.grid_w = s.gw;
    h.grid_h = s.gh;
    h.bad_cells = bad;
    h.sentinel_cells = sent;
    h.valid_cells = valid;
    h.cut_flag = s.cut;
    h.fov_y = s.fov;
    h.max_mv_px = max_mv;
    h.min_d = min_d;
    h.max_d = max_d;
    // MVEX v1 remains two words per cell for the existing offline readers.
    uint32_t row[vga3::max_width * 2];
    const size_t row_bytes = s.gw * 2u * sizeof(uint32_t);
    bool saved = write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h);
    const bool v5_cells = s.gw > vga3::legacy_width || s.gh > vga3::legacy_height;
    for (uint32_t y = 0; saved && y < s.gh; ++y)
    {
        for (uint32_t x = 0; x < s.gw; ++x)
        {
            const vga3::Cell &cell = cells[y * s.gw + x];
            row[2 * x] = cell.w0;
            // The readers know the two flag bits of a mixed VGA5 cell as clear.
            row[2 * x + 1] = v5_cells && (cell.w3 >> 16) != 0xffffu ? cell.w1 & 0x3fffffffu : cell.w1;
        }
        saved = write(fd, row, row_bytes) == (ssize_t)row_bytes;
    }
    close(fd);
    if (!saved)
    {
        flog(EXP_LOG, "snapshot #%d incomplete: %s\n", idx, path);
        return;
    }
    flog(EXP_LOG, "snapshot #%d saved: %s (%ux%u bad=%u sent=%u valid=%u max_mv=%.1f d=[%.4f..%.4f])\n",
         idx, path, s.rw, s.rh, bad, sent, valid, (double)max_mv, (double)min_d, (double)max_d);
}

/* ---------------- Export workers ---------------- */
alignas(0x4000) static uint8_t g_build_stack[4u * 1024u * 1024u];
alignas(0x4000) static uint8_t g_send_stack[8u * 1024u * 1024u];
static pthread_t g_build_thread;

static uint32_t record_inline(uint32_t si, uint64_t seq, uint32_t rw, uint32_t rh, const uint32_t *ui_words)
{
    VkCommandBuffer cmd = ui_words ? g_ui_cmds[si] : g_cmds[si];
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    if (vkResetCommandBuffer(cmd, 0) != VK_SUCCESS || vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS)
        return 0;

    const inline_slot &s = g_slots[si];
    struct { uint32_t rw, rh, gw, gh; } pc = {rw, rh, s.gw, s.gh};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_playout, 0, 1, &g_sets[si], 0, nullptr);
    vkCmdPushConstants(cmd, g_playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (s.gw + 7u) / 8u, (s.gh + 7u) / 8u, 1u);
    if (ui_words)
    {
        ps5vk_ps5_set_raw_view(g_views[3], ui_words);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_ui_pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_ui_layout, 0, 1, &g_ui_sets[si], 0, nullptr);
        vkCmdDispatch(cmd, vga3::ui_width / 16u, vga3::ui_height / 4u, 1u);
    }
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS)
        return 0;

    uint32_t *dst = ui_words ? g_slots[si].ui_buf : g_slots[si].buf;
    return ps5vk_ps5_build_inline(cmd, dst, INLINE_MAX_WORDS, nullptr, 0, (uint32_t *)g_marker, (uint32_t)seq);
}

static void *build_worker(void *)
{
    uint64_t last_built_seq = 0, last_busy_seq = 0;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE))
    {
        const uint64_t next_build_seq = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
        uint32_t words[3][8], rw, rh;
        uint64_t revision;
        if (next_build_seq <= last_built_seq || !mv_snapshot(words, &rw, &rh, &revision))
        {
            usleep(400);
            continue;
        }
        if (__atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE) != next_build_seq)
            continue;

        const uint32_t si = (uint32_t)(next_build_seq % RING_N);
        inline_slot &s = g_slots[si];
        int state = __atomic_load_n(&s.state, __ATOMIC_ACQUIRE);
        if ((state != SLOT_FREE &&
             !(state == SLOT_READY && __atomic_load_n(&s.seq, __ATOMIC_RELAXED) < next_build_seq)) ||
            !__atomic_compare_exchange_n(&s.state, &state, SLOT_BUILDING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        {
            if (last_busy_seq != next_build_seq)
            {
                last_busy_seq = next_build_seq;
                __atomic_add_fetch(&g_slot_busy, 1, __ATOMIC_RELAXED);
            }
            usleep(200);
            continue;
        }
        if (__atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE) != next_build_seq)
        {
            __atomic_store_n(&s.state, SLOT_FREE, __ATOMIC_RELEASE);
            continue;
        }

        // Capture once while owning SLOT_BUILDING. Both command streams and
        // the eventual readback must use the same grid, even across a live switch.
        s.mode = __atomic_load_n(&g_udp_mode, __ATOMIC_ACQUIRE);
        s.gw = s.mode == UDP_VGA5 ? vga3::v5_width : vga3::legacy_width;
        s.gh = s.mode == UDP_VGA5 ? vga3::v5_height : vga3::legacy_height;
        for (int i = 0; i < 3; i++)
            ps5vk_ps5_set_raw_view(g_views[i], words[i]);

        // The primary recording keeps its own live descriptor tables, so a
        // late UI revocation never requires recording inside SetFlip.
        const uint32_t nw = record_inline(si, next_build_seq, rw, rh, nullptr);
        s.ui_generation = 0;
        const uint64_t token = sends_ui(s.mode) ? ui_generation(revision) : 0;
        if (nw && token)
        {
            uint32_t ui_words[8];
            for (int i = 0; i < 8; ++i)
                ui_words[i] = __atomic_load_n(&g_ui_words[i], __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (ui_generation(revision) == token)
            {
                s.ui_words = record_inline(si, next_build_seq, rw, rh, ui_words);
                if (s.ui_words)
                    s.ui_generation = token;
                else
                {
                    __atomic_store_n(&g_ui_ready, false, __ATOMIC_RELEASE);
                    __atomic_store_n(&g_ui_mapped, 0, __ATOMIC_RELEASE);
                    flog(EXP_LOG, "ui_mask: inline recording failed (limit=%u), disabling UI pass\n", INLINE_MAX_WORDS);
                }
            }
        }
        last_built_seq = next_build_seq;
        if (!nw || __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE) != next_build_seq)
        {
            if (!nw)
                __atomic_add_fetch(&g_build_fail, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&s.state, SLOT_FREE, __ATOMIC_RELEASE);
            continue;
        }

        __atomic_store_n(&s.seq, next_build_seq, __ATOMIC_RELAXED);
        s.words = nw;
        s.rw = rw;
        s.rh = rh;
        s.mv_revision = revision;
        __atomic_store_n(&s.state, SLOT_READY, __ATOMIC_RELEASE);
    }
    return nullptr;
}

static void *send_worker(void *)
{
    while (!__atomic_load_n(&g_armed, __ATOMIC_ACQUIRE) && !__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE))
        usleep(200);

    flog(EXP_LOG, "workers: started (max_grid=%ux%u, ring=%u, Variant T passthrough)\n",
         vga3::max_width, vga3::max_height, RING_N);
    uint64_t frames_done = 0, reported_frames = 0, corrupt_frames = 0, total_bad_cells = 0, marker_timeouts = 0;
    uint64_t bad_minor = 0, bad_invalid = 0, bad_bursts = 0, cut_frames = 0;
    uint32_t burst_run_cur = 0, burst_run_max = 0;
    const uint64_t t_start = tsc();
    uint64_t t_report = t_start, flips_at_report = 0;
    uint64_t t_switches = 0, t_udp = 0, marker_wait_start = 0;
    bool marker_timed_out = false;
    int cap_left = 0, cap_idx = 0;
    uint64_t cap_next_seq = 0;
    bool cap_seen = false;
    int burst_cap_left = 0, burst_cap_idx = 0;
    uint64_t burst_cap_next_seq = 0;
    bool burst_cap_armed = false;
    float previous_fov = 0.0f;
    // Per report window: frames with a readable jitter, its range and last value.
    uint32_t jit_n = 0, jit_kind = 0;
    float jit_min[2] = {0.0f, 0.0f}, jit_max[2] = {0.0f, 0.0f}, jit_last[2] = {0.0f, 0.0f};
    ui_control ui;
    uint64_t ui_pass = 0;
    uint32_t max_inline_words = 0;

    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE))
    {
        const uint64_t now = tsc();
        bool periodic = false;
        if (!t_switches || tsc_to_us(now - t_switches) >= 25000ull)
        {
            t_switches = now;
            struct stat st;
            if (stat("/data/ps5-mvexport-stop", &st) == 0)
            {
                __atomic_store_n(&g_stop, true, __ATOMIC_RELEASE);
                break;
            }
            const bool cap_want = stat("/data/ps5-mv-capture", &st) == 0;
            if (cap_want && !cap_seen && cap_left == 0)
            {
                cap_left = 5;
                cap_idx = 0;
                cap_next_seq = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE) + 5;
                flog(EXP_LOG, "capture: armed for 5 snapshots starting at seq %llu\n", (unsigned long long)cap_next_seq);
            }
            cap_seen = cap_want;
            if (!t_udp || tsc_to_us(now - t_udp) >= 1000000ull)
            {
                t_udp = now;
                periodic = true;
                const UdpMode mode = poll_udp_cfg();
                if (!sends_ui(mode))
                    __atomic_store_n(&g_ui_mapped, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&g_udp_mode, mode, __ATOMIC_RELEASE);
                al_poll_switch();
            }
        }

        ui.poll(periodic);
        al_worker_poll();
        const uint32_t read = __atomic_load_n(&g_q_read, __ATOMIC_RELAXED);
        if (read == __atomic_load_n(&g_q_write, __ATOMIC_ACQUIRE))
        {
            usleep(200);
            continue;
        }
        const uint64_t target = g_inlined_q[read & (INLINED_Q_SIZE - 1)];
        ps5vk_flush_cpu_cache((const void *)g_marker, 64);
        if ((int32_t)(*g_marker - (uint32_t)target) < 0)
        {
            if (!marker_wait_start)
                marker_wait_start = now;
            if (!marker_timed_out && tsc_to_us(now - marker_wait_start) >= 60000ull)
            {
                marker_timeouts++;
                marker_timed_out = true;
            }
            /* Keep the head and its GPU-owned slot until completion. Stop
             * polling is handled above even when the game stops submitting. */
            usleep(200);
            continue;
        }

        marker_wait_start = 0;
        marker_timed_out = false;
        const uint32_t si = (uint32_t)(target % RING_N);
        inline_slot &s = g_slots[si];
        __atomic_store_n(&s.state, SLOT_CONSUMING, __ATOMIC_RELAXED);
        __atomic_store_n(&g_q_read, read + 1, __ATOMIC_RELEASE);
        const vga3::Cell *cells = g_ring_mapped[si];
        const uint32_t cell_count = s.gw * s.gh;
        ps5vk_flush_cpu_cache(cells, size_t(cell_count) * sizeof(vga3::Cell));
        if (valid_fov(s.fov))
        {
            if (valid_fov(previous_fov) && __builtin_fabsf(s.fov - previous_fov) > 0.08f)
                s.cut = 1;
            previous_fov = s.fov;
        }

        uint32_t bad = 0, sent = 0, valid = 0;
        int max_q4 = 0;
        uint32_t min_d16 = 65535u, max_d16 = 0u;
        uint32_t min_l14 = 16383u, max_l14 = 0u;
        // A mixed VGA5 cell is neither bad nor sentinel: the exporter keeps
        // its colour hint in those two bits.
        const bool v5_cells = s.gw > vga3::legacy_width || s.gh > vga3::legacy_height;
        uint32_t hints[4] = {};
        // In the frame that is reported: the cells whose closest and farthest
        // texel pass the first test for a mixed cell, and the mixed cells whose
        // far layer is the sky.
        const bool reported = (frames_done + 1u) % 120u == 0u;
        uint32_t pairs = 0, sky_backed = 0;
        for (uint32_t i = 0; i < cell_count; i++)
        {
            const uint32_t w0 = cells[i].w0;
            const uint32_t w1 = cells[i].w1;
            const int16_t mx = (int16_t)(w0 & 0xffffu);
            const int16_t my = (int16_t)(w0 >> 16);
            const uint16_t d16 = (uint16_t)(w1 & 0xffffu);
            const bool mixed = v5_cells && (cells[i].w3 >> 16) != 0xffffu;
            const uint16_t hi = (uint16_t)((w1 >> 16) & (mixed ? 0x3fffu : 0xffffu));
            const uint32_t l14 = (uint32_t)(hi & 0x3fffu);
            if (mixed)
            {
                hints[w1 >> vga3::sparse_hint_shift]++;
                sky_backed += (cells[i].w3 & 0xffffu) == 0u;
            }
            if (reported && v5_cells && vga3::layer_pair(cells[i]))
                pairs++;
            if (hi & 0x8000u)
                bad++;
            if (hi & 0x4000u)
                sent++;
            else
            {
                valid++;
                int ax = mx < 0 ? -mx : mx;
                int ay = my < 0 ? -my : my;
                if (ax > max_q4) max_q4 = ax;
                if (ay > max_q4) max_q4 = ay;
            }
            if (d16 < min_d16) min_d16 = d16;
            if (d16 > max_d16) max_d16 = d16;
            if (l14 < min_l14) min_l14 = l14;
            if (l14 > max_l14) max_l14 = l14;
        }
        frames_done++;
        float jitter_offset[2];
        if (slot_jitter(s, jitter_offset))
        {
            for (int axis = 0; axis < 2; axis++)
            {
                if (!jit_n || jitter_offset[axis] < jit_min[axis]) jit_min[axis] = jitter_offset[axis];
                if (!jit_n || jitter_offset[axis] > jit_max[axis]) jit_max[axis] = jitter_offset[axis];
                jit_last[axis] = jitter_offset[axis];
            }
            jit_kind = s.jitter_kind;
            jit_n++;
        }
        total_bad_cells += bad;
        // 0.5% invalid threshold (648 cells at 480x270) avoids flagging sparse near-camera
        // particles (e.g. rain streaks) as whole-frame MV corruption; >=1.0% stays burst.
        const uint32_t bad_thresh = (cell_count * 288u + 57599u) / 57600u;
        const uint32_t burst_thresh = (cell_count * 576u + 57599u) / 57600u;
        const bool mv_invalid = bad >= bad_thresh;
        const bool mv_burst = bad >= burst_thresh;
        if (mv_burst)
            bad_bursts++;
        else if (mv_invalid)
            bad_invalid++;
        else if (bad >= 1u)
            bad_minor++;
        if (mv_invalid)
            corrupt_frames++;
        if (s.cut)
            cut_frames++;
        if (mv_burst)
        {
            burst_run_cur++;
            if (burst_run_cur > burst_run_max)
                burst_run_max = burst_run_cur;
            if (!burst_cap_armed)
            {
                burst_cap_armed = true;
                burst_cap_left = 5;
                burst_cap_idx = 0;
                burst_cap_next_seq = target;
                flog(EXP_LOG, "burst-capture: auto-armed 5 snapshots at seq %llu (bad=%u)\n",
                     (unsigned long long)target, bad);
            }
        }
        else
        {
            burst_run_cur = 0;
        }

        if (cap_left > 0 && target >= cap_next_seq)
        {
            save_snapshot("", cap_idx++, s, cells, bad, sent, valid,
                          (float)max_q4 / 16.0f, (float)min_d16 / 65535.0f, (float)max_d16 / 65535.0f);
            cap_left--;
            cap_next_seq = target + 15;
            if (cap_left == 0)
                (void)unlink("/data/ps5-mv-capture");
        }

        if (burst_cap_left > 0 && target >= burst_cap_next_seq)
        {
            save_snapshot("burst-", burst_cap_idx++, s, cells, bad, sent, valid,
                          (float)max_q4 / 16.0f, (float)min_d16 / 65535.0f, (float)max_d16 / 65535.0f);
            burst_cap_left--;
            burst_cap_next_seq = target + 3;
        }

        uint32_t vflags = (s.cut ? 1u : 0u) | (mv_invalid ? 2u : 0u);
        const uint64_t flip_us = (s.flip_tsc >= g_boot_tsc) ? (tsc_to_us(s.flip_tsc - g_boot_tsc) + 1ull) : 1ull;
        const uint32_t submitted_words = s.ui_generation ? s.ui_words : s.words;
        if (submitted_words > max_inline_words)
            max_inline_words = submitted_words;
        ui_pass += s.ui_generation != 0;
        send_udp_frame(s, cells, ui.read_mask(s, si), vflags, flip_us);

        if (frames_done % 120u == 0)
        {
            const uint64_t report_at = tsc();
            const double dt_s = (double)tsc_to_us(report_at - t_report) / 1e6;
            const uint64_t cur_flips = __atomic_load_n(&g_flip_seq, __ATOMIC_ACQUIRE);
            const double game_fps = dt_s > 0.01 ? (double)(cur_flips - flips_at_report) / dt_s : 0.0;
            const double export_fps = dt_s > 0.01 ? (double)(frames_done - reported_frames) / dt_s : 0.0;
            const double avg_wire = g_udp_ok ? (double)g_udp_bytes_acc / (double)g_udp_ok : 0.0;
            const double avg_enc = g_udp_ok ? (double)g_udp_enc_us_acc / (double)g_udp_ok : 0.0;
            const double avg_snd = g_udp_ok ? (double)g_udp_send_us_acc / (double)g_udp_ok : 0.0;
            // The upscaler input carries (near, far) as one pair. Logged, not sent.
            const uint32_t far_bits = __atomic_load_n(&g_mv_far, __ATOMIC_RELAXED);
            float far_m;
            memcpy(&far_m, &far_bits, sizeof(far_m));
            flog(EXP_LOG,
                 "stats: game_fps=%.2f export_fps=%.2f render=%ux%u grid=%ux%u done=%llu corrupt=%llu "
                 "(bad_cells_cur=%u sent=%u valid=%u max_mv=%.1fpx d=[%.4f..%.4f] lum=[%.3f..%.3f] "
                 "buckets=%llu/%llu/%llu run_max=%u cuts=%llu) "
                 "inline=%llu/%llu idle_flips=%llu inline_bad=%llu slot_busy=%llu q_drops=%llu marker_to=%llu "
                 "desc_revision=%llu desc_miss=%llu build_fail=%llu max_inline_words=%u ui_pass=%llu "
                 "ui_sup=%llu ui_disarms=%llu ui_strong_pct=%u sparse=%u sparse_trunc=%llu sky_trunc=%llu "
                 "udp_ok=%llu udp_err=%llu(errno=%d) udp_retries=%llu avg_wire=%.0fB enc=%.0fus send=%.0fus "
                 "far=%.1f jit=%s n=%u x=[%.4f..%.4f] y=[%.4f..%.4f] last=(%.4f,%.4f) jit_bad=%llu/%llu "
                 "sparse_raw_max=%u sparse_floor_max=%u wire_max=%uB enc_max=%uus send_max=%uus "
                 "hints=%u/%u/%u/%u pairs=%u sky=%u\n",
                 game_fps, export_fps, s.rw, s.rh, s.gw, s.gh, (unsigned long long)frames_done, (unsigned long long)corrupt_frames,
                 bad, sent, valid, (double)max_q4 / 16.0, (double)min_d16 / 65535.0, (double)max_d16 / 65535.0,
                 (double)min_l14 / 16383.0, (double)max_l14 / 16383.0,
                 (unsigned long long)bad_minor, (unsigned long long)bad_invalid, (unsigned long long)bad_bursts,
                 burst_run_max, (unsigned long long)cut_frames,
                 (unsigned long long)__atomic_load_n(&g_inline_hits, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&g_inline_misses, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&g_idle_flips, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&g_inline_bad, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&g_slot_busy, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&g_q_drops, __ATOMIC_RELAXED),
                 (unsigned long long)marker_timeouts,
                 (unsigned long long)__atomic_load_n(&g_mv_revision, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&g_desc_misses, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&g_build_fail, __ATOMIC_RELAXED),
                 max_inline_words, (unsigned long long)ui_pass,
                 (unsigned long long)g_ui_suppressed, (unsigned long long)g_ui_disarms,
                 ui.last_strong_pct, g_sparse_hits, (unsigned long long)g_sparse_trunc,
                 (unsigned long long)g_sky_trunc,
                 (unsigned long long)g_udp_ok, (unsigned long long)g_udp_err, g_udp_last_errno,
                 (unsigned long long)g_udp_retries, avg_wire, avg_enc, avg_snd,
                 (double)far_m, jit_kind == 2u ? "P" : (jit_kind == 1u ? "F" : "-"), jit_n,
                 (double)jit_min[0], (double)jit_max[0], (double)jit_min[1], (double)jit_max[1],
                 (double)jit_last[0], (double)jit_last[1],
                 (unsigned long long)__atomic_load_n(&g_jit_f8_bad, __ATOMIC_RELAXED),
                 (unsigned long long)__atomic_load_n(&g_jit_p_bad, __ATOMIC_RELAXED),
                 g_sparse_raw_max, g_sparse_floor_max, g_udp_wire_max, g_udp_enc_us_max, g_udp_send_us_max,
                 hints[0], hints[1], hints[2], hints[3], pairs, sky_backed);
            g_sparse_raw_max = g_sparse_floor_max = 0;
            g_udp_wire_max = g_udp_enc_us_max = g_udp_send_us_max = 0;
            jit_n = jit_kind = 0;
            t_report = report_at;
            flips_at_report = cur_flips;
            reported_frames = frames_done;
        }
        __atomic_store_n(&s.state, SLOT_FREE, __ATOMIC_RELEASE);
    }

    __atomic_store_n(&g_armed, false, __ATOMIC_RELEASE);
    const bool flip_restored = write_setflip_got(g_orig_setflip);
    al_uninstall();
    const bool mv_restored = uninstall_mv_hook();
    const int build_join = pthread_join(g_build_thread, nullptr);
    if (g_udp_fd >= 0)
    {
        close(g_udp_fd);
        g_udp_fd = -1;
    }
    /* GPU-owned slots and driver allocations remain mapped for any commands
     * already copied into the game's DCB. No queue entry is recycled on stop. */
    const uint32_t pending = __atomic_load_n(&g_q_write, __ATOMIC_ACQUIRE) -
                             __atomic_load_n(&g_q_read, __ATOMIC_RELAXED);
    flog(EXP_LOG, "workers: stopped (done=%llu corrupt=%llu total_bad=%llu marker_to=%llu queued=%u "
                  "flip_restored=%d mv_restored=%d build_join=%d)\n",
         (unsigned long long)frames_done, (unsigned long long)corrupt_frames, (unsigned long long)total_bad_cells,
         (unsigned long long)marker_timeouts, pending, flip_restored, mv_restored, build_join);
    return nullptr;
}

static int start_worker(pthread_t *thread, void *(*entry)(void *), void *stack, size_t stack_bytes)
{
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc != 0)
        return rc;
    rc = pthread_attr_setstack(&attr, stack, stack_bytes);
    if (rc == 0)
        rc = pthread_create(thread, &attr, entry, nullptr);
    pthread_attr_destroy(&attr);
    return rc;
}
static VkImageView make_dummy_view(VkDevice dev, VmaAllocator alloc, VkFormat fmt)
{
    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {8, 8, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    VkImage img = VK_NULL_HANDLE;
    VmaAllocation va = VK_NULL_HANDLE;
    if (vmaCreateImage(alloc, &ii, &aci, &img, &va, nullptr) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(dev, &vi, nullptr, &view) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return view;
}

static VkResult create_export_pipeline(bool ui, VkDescriptorSetLayout &dsl)
{
    const uint32_t images = ui ? 1u : 3u;
    VkPipelineLayout &layout = ui ? g_ui_layout : g_playout;
    VkPipeline &pipe = ui ? g_ui_pipe : g_pipe;
    lsfg_heap_scope(1);
    VkShaderModuleCreateInfo smi{};
    smi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smi.codeSize = (ui ? g_mvexport_ui_spv_words : g_mvexport_spv_words) * 4u;
    smi.pCode = ui ? g_mvexport_ui_spv : g_mvexport_spv;
    VkShaderModule sm = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(g_device, &smi, nullptr, &sm);
    if (r != VK_SUCCESS)
    {
        lsfg_heap_scope(-1);
        return r;
    }
    VkDescriptorSetLayoutBinding bindings[4] = {};
    for (uint32_t i = 0; i <= images; i++)
    {
        bindings[i].binding = i;
        bindings[i].descriptorType = (i < images) ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = images + 1;
    dslci.pBindings = bindings;
    r = vkCreateDescriptorSetLayout(g_device, &dslci, nullptr, &dsl);

    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16u};
    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &dsl;
    plci.pushConstantRangeCount = ui ? 0 : 1;
    plci.pPushConstantRanges = &pcr;
    if (r == VK_SUCCESS) r = vkCreatePipelineLayout(g_device, &plci, nullptr, &layout);

    if (r == VK_SUCCESS)
    {
        VkComputePipelineCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = sm;
        cpci.stage.pName = "main";
        cpci.layout = layout;
        r = vkCreateComputePipelines(g_device, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipe);
    }
    vkDestroyShaderModule(g_device, sm, nullptr);
    lsfg_heap_scope(-1);
    return r;
}

static int create_export_ring(bool ui, VkDescriptorPool dpool, VkDescriptorSetLayout dsl)
{
    const uint32_t images = ui ? 1u : 3u;
    const size_t bytes = ui ? vga3::ui_raw_bytes : SLOT_BYTES;
    VkBuffer *bufs = ui ? g_ui_bufs : g_ring_bufs;
    VkDescriptorSet *sets = ui ? g_ui_sets : g_sets;
    for (uint32_t i = 0; i < RING_N; i++)
    {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VmaAllocationCreateInfo aci = {};
        aci.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocation va = VK_NULL_HANDLE;
        VmaAllocationInfo info = {};
        if (vmaCreateBuffer(g_allocator, &bci, &aci, &bufs[i], &va, &info) != VK_SUCCESS || !info.pMappedData)
            return 13;
        if (ui)
            g_ui_data[i] = static_cast<uint32_t *>(info.pMappedData);
        else
            g_ring_mapped[i] = static_cast<vga3::Cell *>(info.pMappedData);
        /* Clean any dirty CPU cache lines ONCE before GPU writes here */
        ps5vk_flush_cpu_cache(info.pMappedData, bytes);

        VkDescriptorSetAllocateInfo dsai{};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = dpool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &dsl;
        if (vkAllocateDescriptorSets(g_device, &dsai, &sets[i]) != VK_SUCCESS)
            return 14;

        VkDescriptorImageInfo ii[3] = {};
        VkWriteDescriptorSet w[4] = {};
        for (uint32_t k = 0; k < images; k++)
        {
            ii[k].imageView = g_views[ui ? 3 : k];
            ii[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[k].dstSet = sets[i];
            w[k].dstBinding = (uint32_t)k;
            w[k].descriptorCount = 1;
            w[k].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            w[k].pImageInfo = &ii[k];
        }
        VkDescriptorBufferInfo dbi = {bufs[i], 0, bytes};
        w[images].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[images].dstSet = sets[i];
        w[images].dstBinding = images;
        w[images].descriptorCount = 1;
        w[images].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[images].pBufferInfo = &dbi;
        vkUpdateDescriptorSets(g_device, images + 1, w, 0, nullptr);
    }
    return 0;
}

static bool create_ui_resources(VkDescriptorPool pool, const VkCommandBufferAllocateInfo &cbai)
{
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkResult result = create_export_pipeline(true, dsl);
    if (result != VK_SUCCESS)
    {
        flog(EXP_LOG, "ui_mask: pipeline creation failed rc=%d\n", (int)result);
        return false;
    }
    g_views[3] = make_dummy_view(g_device, g_allocator, VK_FORMAT_R8G8B8A8_UNORM);
    if (!g_views[3])
    {
        flog(EXP_LOG, "ui_mask: could not create RGBA8 view\n");
        return false;
    }
    const int ring = create_export_ring(true, pool, dsl);
    if (ring)
    {
        flog(EXP_LOG, "ui_mask: ring setup failed (%s)\n", ring == 13 ? "SSBO" : "descriptor set");
        return false;
    }
    result = vkAllocateCommandBuffers(g_device, &cbai, g_ui_cmds);
    if (result != VK_SUCCESS)
        flog(EXP_LOG, "ui_mask: command allocation failed rc=%d\n", (int)result);
    return result == VK_SUCCESS;
}

static void write_ok_marker(const char *s)
{
    int fd = open(MARKER_OK_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd >= 0)
    {
        (void)!write(fd, s, strlen(s));
        close(fd);
    }
}

extern "C" __attribute__((visibility("default"))) int module_start(long argc, const void *argp)
{
    (void)argp;
    (void)mkdir(PS5FG_LOG_DIR, 0777);
    {
        struct stat st;
        if (stat(EXP_LOG, &st) == 0 && st.st_size > 0)
        {
            if (rename(EXP_LOG, EXP_LOG_PREV) != 0)
                (void)unlink(EXP_LOG);
        }
        else
        {
            (void)unlink(EXP_LOG);
        }
    }
    (void)unlink("/data/ps5-mvexport-stop");

    const struct alloc_shared *sh = (const struct alloc_shared *)(uintptr_t)argc;
    if (sh && sh->fn_malloc)
        lsfg_heap_init((void *(*)(size_t))sh->fn_malloc, (void (*)(void *))sh->fn_free,
                       (void *(*)(size_t, size_t))sh->fn_calloc, (void *(*)(void *, size_t))sh->fn_realloc,
                       (int (*)(void **, size_t, size_t))sh->fn_posix_memalign);
    if (sh && sh->pool_base && sh->pool_bytes)
        ps5vk_ps5_set_pool((void *)(uintptr_t)sh->pool_base, sh->pool_bytes);

    _init_env(nullptr);
    _init();

    /* Provide 32 MiB shader-compiler arena from direct memory (exact pattern of lsfg_test.cpp) */
    void *arena = malloc(32u * 1024u * 1024u);
    if (arena)
        lsfg_heap_arena(arena, 32u * 1024u * 1024u);

    const uint64_t hz = sceKernelGetTscFrequency();
    if (hz > 100000000ull)
        g_tsc_hz = hz;

    const uint64_t t_boot = tsc();
    g_boot_tsc = t_boot;
    const uint32_t sid = (uint32_t)(t_boot ^ (t_boot >> 32)) ^ 0x50350000u;
    g_stream_id = sid ? sid : 0x50353031u;

    flog(EXP_LOG, "mvexport: boot v1.1.0 (tsc=%llu Hz, stream_id=%#x, orig_setflip=%#llx)\n",
         (unsigned long long)g_tsc_hz, g_stream_id, (unsigned long long)(sh ? sh->orig_setflip : 0));

    if (!Vulkan::LoadVulkanLibrary())
        return 1;
    VkApplicationInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS)
        return 2;
    if (!Vulkan::LoadVulkanInstanceFunctions(instance))
        return 3;

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    if (count == 0 || vkEnumeratePhysicalDevices(instance, &count, &pd) != VK_SUCCESS)
        return 4;
    uint32_t qcount = 8;
    VkQueueFamilyProperties qfp[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, qfp);
    uint32_t qf = 0xffffffffu;
    for (uint32_t i = 0; i < qcount; i++)
        if (qfp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qf = i; break; }
    if (qf == 0xffffffffu)
        return 5;

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{};
    qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qi.queueFamilyIndex = qf;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qi;
    if (vkCreateDevice(pd, &dci, nullptr, &g_device) != VK_SUCCESS)
        return 6;
    if (!Vulkan::LoadVulkanDeviceFunctions(g_device))
        return 7;

    VmaAllocatorCreateInfo vci = {};
    vci.vulkanApiVersion = VK_API_VERSION_1_1;
    vci.flags = VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT;
    vci.physicalDevice = pd;
    vci.device = g_device;
    vci.instance = instance;
    if (vmaCreateAllocator(&vci, &g_allocator) != VK_SUCCESS)
        return 8;

    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    const VkResult r = create_export_pipeline(false, dsl);
    if (r != VK_SUCCESS)
    {
        flog(EXP_LOG, "mvexport: pipeline creation failed rc=%d\n", (int)r);
        return 10;
    }

    /* 3 dummy views for raw descriptors + CPU-mapped export ring */
    g_views[0] = make_dummy_view(g_device, g_allocator, VK_FORMAT_R16G16_SFLOAT);
    g_views[1] = make_dummy_view(g_device, g_allocator, VK_FORMAT_R32_SFLOAT);
    g_views[2] = make_dummy_view(g_device, g_allocator, VK_FORMAT_R16G16B16A16_SFLOAT);
    if (!g_views[0] || !g_views[1] || !g_views[2])
        return 11;

    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4u * RING_N},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2u * RING_N}};
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 2u * RING_N;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = ps;
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    const bool ui_pool = vkCreateDescriptorPool(g_device, &dpci, nullptr, &dpool) == VK_SUCCESS;
    if (!ui_pool)
    {
        flog(EXP_LOG, "ui_mask: descriptor pool creation failed, retrying primary only\n");
        ps[0].descriptorCount = 3u * RING_N;
        ps[1].descriptorCount = dpci.maxSets = RING_N;
        if (vkCreateDescriptorPool(g_device, &dpci, nullptr, &dpool) != VK_SUCCESS)
            return 12;
    }

    // The loader already resolves sceKernelAvailableDirectMemorySize. It
    // reports the largest contiguous run, not a sum across fragmented ranges.
    const auto log_direct = [sh](const char *phase) {
        if (!sh || !sh->fn_avail_direct)
            return;
        using Available = int32_t (*)(int64_t, int64_t, uint64_t, int64_t *, uint64_t *);
        const auto available = reinterpret_cast<Available>(sh->fn_avail_direct);
        const int64_t limit = sceKernelGetDirectMemorySize();
        int64_t phys = 0;
        uint64_t bytes = 0;
        const int rc = limit > 0 ? available(0, limit, 0x4000, &phys, &bytes) : -1;
        flog(EXP_LOG, "ring: %s direct_largest_free_bytes=%llu rc=%d\n", phase, (unsigned long long)bytes, rc);
    };
    log_direct("before");
    const int ring = create_export_ring(false, dpool, dsl);
    if (ring)
        return ring;

    /* One command buffer per slot keeps recorded descriptor tables in flight. */
    VkCommandPoolCreateInfo cpci2{};
    cpci2.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci2.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci2.queueFamilyIndex = qf;
    if (vkCreateCommandPool(g_device, &cpci2, nullptr, &g_cpool) != VK_SUCCESS)
        return 15;
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = g_cpool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = RING_N;
    if (vkAllocateCommandBuffers(g_device, &cbai, g_cmds) != VK_SUCCESS)
        return 15;

    /* GPU completion marker page */
    int64_t phys = -1;
    void *maddr = nullptr;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), 0x4000, 0x4000, 12, &phys) != 0 ||
        sceKernelMapDirectMemory(&maddr, 0x4000, 0x33, 0, phys, 0x4000) != 0 || !maddr)
        return 16;
    memset(maddr, 0, 0x4000);
    ps5vk_flush_cpu_cache(maddr, 0x4000);
    g_marker = (volatile uint32_t *)maddr;

    // Complete all mandatory allocations before attempting optional UI setup.
    g_ui_ready = ui_pool && create_ui_resources(dpool, cbai);
    log_direct("after");
    flog(EXP_LOG, "ui_mask: ready=%d grid=%ux%u bytes=%u\n", g_ui_ready, vga3::ui_width,
         vga3::ui_height, (unsigned)vga3::ui_raw_bytes);

    const uint64_t orig = sh ? sh->orig_setflip : 0;
    if (!orig || (orig >= GAME_BASE && orig < GAME_BASE + 0xe7c8000ull))
        return 19;
    g_orig_setflip = orig;
    if (!install_mv_hook())
        return 17;
    if (!write_setflip_got((uint64_t)(uintptr_t)&flip_hook))
    {
        if (!uninstall_mv_hook())
            flog(EXP_LOG, "mvexport: failed to restore apply hook after SetFlip install failure\n");
        return 20;
    }

    pthread_t send_thread;
    const int build_rc = start_worker(&g_build_thread, build_worker, g_build_stack, sizeof(g_build_stack));
    const int send_rc = build_rc ? 0 : start_worker(&send_thread, send_worker, g_send_stack, sizeof(g_send_stack));
    if (build_rc || send_rc)
    {
        __atomic_store_n(&g_stop, true, __ATOMIC_RELEASE);
        const bool flip_restored = write_setflip_got(g_orig_setflip);
        const bool mv_restored = uninstall_mv_hook();
        const int join_rc = build_rc ? 0 : pthread_join(g_build_thread, nullptr);
        flog(EXP_LOG, "mvexport: worker start failed (build=%d send=%d flip_restored=%d mv_restored=%d join=%d)\n",
             build_rc, send_rc, flip_restored, mv_restored, join_rc);
        return 18;
    }
    const int detach_rc = pthread_detach(send_thread);
    if (detach_rc != 0)
        flog(EXP_LOG, "mvexport: pthread_detach(send) failed rc=%d\n", detach_rc);
    al_install(maddr);
    __atomic_store_n(&g_armed, true, __ATOMIC_RELEASE);
    write_ok_marker("mvexport armed\n");
    flog(EXP_LOG, "mvexport: ARMED cleanly (no reghook, no Lossless.dll, Variant T passthrough)\n");
    return 0;
}

extern "C" __attribute__((visibility("default"))) int module_stop(long, const void *) { return 0; }
int main(int, char **) { return 0; }
