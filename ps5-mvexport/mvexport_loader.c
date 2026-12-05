/* mvexport_loader.c - Full cold-boot + hot-attach loader for ps5-mvexport.elf.
 *
 * 1. If GTA VI (PPSA38500) is not yet running: waits up to 120 s for launch, staggers cleanly past
 *    resident vi-patch.elf (40 FPS marker + 200 ms settle), applies GPU memory -1 GiB (10 sites,
 *    giving base PS5 ~914 MiB free direct memory) + 1984x1116 (profile-perf, 0x62eadc0), then waits
 *    until active_upscaler (0xb3d2138) is initialised and in-world rendering settles (~20 s after
 *    upscaler init, or immediate on hot-attach).
 * 2. Skips m2inj/reghook completely (zero extra 4K display buffers, zero 3877 B reghook cave).
 * 3. Places ONLY threadblob (2068 B) into the free gap in 0x8f69300..0x8f6c000 alongside vi-patch.elf.
 */
#include <sys/types.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>
#include <ps5/mdbg.h>

#include "../ps5-mvfg/native/one/cave_layout.h"
#include "../ps5-mvfg/native/one/game_patches.h"

#define LOADER_LOG "/data/ps5-framegen-logs/ps5-mvexport-loader.txt"
#define LOADER_PREV "/data/ps5-framegen-logs/ps5-mvexport-loader-prev.txt"
#define GP_BASE_VA 0x400000u
#define GP_TAA2U_RES_RVA 0x62eadc0u
#define GP_PSSR_RES_RVA  0x62e6bc5u
#define SCALE_1116P_BITS 0x3f044674u /* (31 + 0.002)/60 -> 1984x1116 */
#define MV_APPLY_SLOT_FB_RVA   (0xa34c4e0u + 13u * 8u)
#define MV_APPLY_ORIG_FB_RVA   0x62eae60u
#define MV_APPLY_SLOT_PSSR_RVA (0xa34c440u + 13u * 8u)
#define MV_APPLY_ORIG_PSSR_RVA 0x62e6c60u

static void mvexport_log(const char *line) {
    (void)mkdir("/data/ps5-framegen-logs", 0777);
    fputs(line, stdout);
    fflush(stdout);
    klog_printf("mvexport: %s", line);
    int fd = open(LOADER_LOG, O_WRONLY | O_CREAT | O_APPEND, 0777);
    if (fd >= 0) {
        (void)!write(fd, line, strlen(line));
        close(fd);
    }
}

static void logf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    mvexport_log(buf);
}

static uintptr_t mvexport_find_cave(int pid, uintptr_t base);

#define M3B3C_LOG mvexport_log
#define M3B3C_CAVE mvexport_find_cave
#define M3B3C_EMBED_DLL 0
#define M3B3C_SF_POOL_BYTES 0ULL
#define main m3b3c_main
#include "../ps5-mvfg/native/m3b3/m3b3c.c"
#undef main

static void dump_cave_map(const uint8_t *area, uint8_t pad, const struct cl_range *extra, int nk, const char **who) {
    const uint32_t n = CL_HI - CL_LO;
    uint32_t non_pad = 0;
    for (uint32_t i = 0; i < n; i++)
        non_pad += (area[i] != pad);
    logf("cave: map pad=0x%02x total=%u non_pad=%u known=%d\n", pad, n, non_pad, nk);
    for (int k = 0; k < nk; k++)
        logf("cave:   known 0x%x..0x%x = %s\n", extra[k].va, extra[k].va + extra[k].len, who[k]);
    uint32_t i = 0;
    while (i < n) {
        if (area[i] == pad) {
            uint32_t j = i;
            while (j < n && area[j] == pad)
                j++;
            logf("cave:   FREE 0x%x..0x%x (%u bytes)\n", CL_LO + i, CL_LO + j, j - i);
            i = j;
        } else {
            uint32_t j = i + 1, pads = 0;
            for (uint32_t k = i; k < n && pads < 16; k++) {
                pads = (area[k] != pad) ? 0 : (pads + 1);
                if (area[k] != pad)
                    j = k + 1;
            }
            const uint8_t h0 = area[i];
            const uint8_t h1 = (i + 1 < n) ? area[i + 1] : 0;
            const uint8_t h2 = (i + 2 < n) ? area[i + 2] : 0;
            const uint8_t h3 = (i + 3 < n) ? area[i + 3] : 0;
            logf("cave:   USED 0x%x..0x%x (%u bytes) head=%02x%02x%02x%02x\n",
                 CL_LO + i, CL_LO + j, j - i, h0, h1, h2, h3);
            i = j;
        }
    }
}

static uintptr_t mvexport_find_cave(int pid, uintptr_t base) {
    static uint8_t area[CL_HI - CL_LO];
    if (mdbg_copyout((pid_t)pid, (intptr_t)(base + CL_LO), area, sizeof(area)) != 0) {
        logf("cave: failed to read 0x%x..0x%x\n", CL_LO, CL_HI);
        return 0;
    }
    const uint8_t pad = cl_pad_byte(area);
    struct cl_range extra[CL_NKNOWN];
    const char *who[CL_NKNOWN];
    const int nk = cl_known_present(area, pad, extra, (int)CL_NKNOWN, who);

    /* Reuse our own leftover threadblob from an earlier launch in the same PS5 boot
     * (written past .text p_memsz=0x8f692dc into the shared vnode page). Only bytes
     * [19..26] (A_PLACEHOLDER) are patched by m3b3c; all other 2,060 bytes are invariant. */
    const uint32_t ph_off = 19u;
    if (threadblob_blob_len > ph_off + 8u) {
        uint64_t expected_ph = 0;
        memcpy(&expected_ph, threadblob_blob + ph_off, 8);
        if (expected_ph == A_PLACEHOLDER) {
            for (uint32_t off = 0; off + threadblob_blob_len <= sizeof(area); off++) {
                if (area[off] != threadblob_blob[0])
                    continue;
                if (memcmp(area + off, threadblob_blob, ph_off) != 0)
                    continue;
                if (memcmp(area + off + ph_off + 8u, threadblob_blob + ph_off + 8u,
                           threadblob_blob_len - (ph_off + 8u)) != 0)
                    continue;
                uint64_t ptr = 0;
                memcpy(&ptr, area + off + ph_off, 8);
                const int ptr_ok = (ptr == (uint64_t)(base + VA_DATA) || ptr == A_PLACEHOLDER ||
                                    (ptr >= 0x10000ull && (ptr & 7ull) == 0 && ptr < 0x0000800000000000ull));
                if (!ptr_ok)
                    continue;
                const uint32_t cand_lo = CL_LO + off;
                const uint32_t cand_hi = cand_lo + threadblob_blob_len;
                int overlap = 0;
                for (int k = 0; k < nk; k++) {
                    if (cand_lo < extra[k].va + extra[k].len && extra[k].va < cand_hi) {
                        overlap = 1;
                        break;
                    }
                }
                if (overlap)
                    continue;
                logf("cave: reusing existing threadblob (%u bytes) at 0x%x..0x%x (slot=%#llx)\n",
                     threadblob_blob_len, cand_lo, cand_hi, (unsigned long long)ptr);
                return base + cand_lo;
            }
        }
    }

    struct cl_piece piece = {"threadblob", 0x8f6b000u, threadblob_blob_len, 0};
    const int bad = cl_place(area, pad, extra, nk, &piece, 1);
    if (bad >= 0 || !piece.va) {
        logf("cave: NO ROOM for threadblob (%u bytes)\n", threadblob_blob_len);
        dump_cave_map(area, pad, extra, nk, who);
        return 0;
    }
    logf("cave: placed threadblob (%u bytes) at 0x%x..0x%x (clean alongside vi-patch)\n",
         threadblob_blob_len, piece.va, piece.va + threadblob_blob_len);
    return base + piece.va;
}

static int already_active_in_pid(pid_t pid) {
    const uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
    if (!base)
        return 0;
    uint64_t slot_fb = 0, slot_pssr = 0;
    const int ok_fb = (mdbg_copyout(pid, (intptr_t)(base + MV_APPLY_SLOT_FB_RVA), &slot_fb, 8) == 0);
    const int ok_pssr = (mdbg_copyout(pid, (intptr_t)(base + MV_APPLY_SLOT_PSSR_RVA), &slot_pssr, 8) == 0);
    struct alloc_shared sh;
    memset(&sh, 0, sizeof(sh));
    const int ok_sh = (mdbg_copyout(pid, (intptr_t)(base + VA_DATA), &sh, sizeof(sh)) == 0);
    const int fb_hooked = (ok_fb && slot_fb && slot_fb != (uint64_t)(base + MV_APPLY_ORIG_FB_RVA));
    const int pssr_hooked = (ok_pssr && slot_pssr && slot_pssr != (uint64_t)(base + MV_APPLY_ORIG_PSSR_RVA));
    const int loader_active = (ok_sh && sh.magic == A_MAGIC && sh.run != 0);
    if (fb_hooked || pssr_hooked || loader_active) {
        logf("ABORT: mvexport already active or loading in pid %d (fb=%d pssr=%d sh_run=%llu); refusing double-load\n",
             (int)pid, fb_hooked, pssr_hooked, (unsigned long long)(ok_sh ? sh.run : 0));
        return 1;
    }
    return 0;
}

static int apply_gpumem_patch(pid_t pid, uintptr_t base) {
    const struct gp_patch *gp = NULL;
    for (size_t i = 0; i < GP_COUNT; i++) {
        if (strcmp(GP_PATCHES[i].id, "gpumem") == 0) {
            gp = &GP_PATCHES[i];
            break;
        }
    }
    if (!gp) {
        logf("patch: gpumem table entry not found\n");
        return 0;
    }
    int applied = 0, already = 0, skipped = 0;
    for (uint32_t i = 0; i < gp->nlines; i++) {
        const struct gp_line *st = &gp->lines[i];
        const uintptr_t addr = base + (st->addr - GP_BASE_VA);
        uint8_t cur[32];
        if (st->len > sizeof(cur) || mdbg_copyout(pid, (intptr_t)addr, cur, st->len) != 0) {
            skipped++;
            continue;
        }
        if (memcmp(cur, st->patch, st->len) == 0) {
            already++;
            continue;
        }
        if (memcmp(cur, st->orig, st->len) != 0) {
            skipped++;
            continue;
        }
        if (wr(pid, addr, st->patch, st->len, NULL) == 0)
            applied++;
        else
            skipped++;
    }
    logf("patch: gpumem -1 GiB -> %d applied, %d already, %d skipped (of %u)\n",
         applied, already, skipped, gp->nlines);
    return applied + already;
}

static void apply_1116p_patch(pid_t pid, uintptr_t base) {
    static const uint8_t orig[18] = {0xc4, 0xe2, 0x79, 0x18, 0x05, 0x23, 0x0c, 0x99, 0x03,
                                     0xc5, 0xf8, 0x13, 0x87, 0x90, 0x00, 0x00, 0x00, 0xc3};
    static const uint8_t tail[13] = {0x89, 0x87, 0x90, 0x00, 0x00, 0x00, 0x89, 0x87, 0x94, 0x00, 0x00, 0x00, 0xc3};
    uint8_t cur[18], pat[18];
    pat[0] = 0xb8;
    pat[1] = (uint8_t)(SCALE_1116P_BITS & 0xffu);
    pat[2] = (uint8_t)((SCALE_1116P_BITS >> 8) & 0xffu);
    pat[3] = (uint8_t)((SCALE_1116P_BITS >> 16) & 0xffu);
    pat[4] = (uint8_t)((SCALE_1116P_BITS >> 24) & 0xffu);
    memcpy(pat + 5, tail, 13);

    const uintptr_t addr = base + GP_TAA2U_RES_RVA;
    if (mdbg_copyout(pid, (intptr_t)addr, cur, 18) != 0) {
        logf("patch: 1984x1116 unreadable\n");
        return;
    }
    if (memcmp(cur, pat, 18) == 0) {
        logf("patch: 1984x1116 already in place\n");
        return;
    }
    const int is_orig = (memcmp(cur, orig, 18) == 0);
    const int is_b8 = (cur[0] == 0xb8 && memcmp(cur + 5, tail, 13) == 0);
    if (!is_orig && !is_b8) {
        logf("patch: 1984x1116 SKIPPED (bytes %02x %02x %02x %02x)\n", cur[0], cur[1], cur[2], cur[3]);
        return;
    }
    if (wr(pid, addr, pat, 18, NULL) == 0)
        logf("patch: 1984x1116 (0x62eadc0) applied\n");
    else
        logf("patch: 1984x1116 write failed\n");
}

int main(void) {
    (void)mkdir("/data/ps5-framegen-logs", 0777);
    {
        struct stat st;
        if (stat(LOADER_LOG, &st) == 0 && st.st_size > 0) {
            if (rename(LOADER_LOG, LOADER_PREV) != 0)
                (void)unlink(LOADER_LOG);
        } else {
            (void)unlink(LOADER_LOG);
        }
    }
    raise_rights();
    logf("ps5-mvexport-loader: starting (Variant T pure export, no reghook, no Lossless.dll)\n");

    pid_t pid = find_game();
    int cold = 0;
    if (pid <= 0) {
        cold = 1;
        logf("waiting up to 120 s for GTA VI (PPSA38500) to launch...\n");
        for (int i = 0; i < 4000; i++) {
            pid = find_game();
            if (pid > 0)
                break;
            sleep_ms(30);
            if (i > 0 && i % 333 == 0)
                logf("...still waiting (%d s)\n", i * 30 / 1000);
        }
        if (pid <= 0) {
            logf("timeout: game did not launch\n");
            return 1;
        }
        logf("detected fresh launch pid %d; staggering past vi-patch.elf...\n", (int)pid);
        /* Wait for vi-patch.elf 40 FPS marker + 200 ms settle (or max 1200 ms) */
        int seen_ms = -1;
        for (int ms = 0; ms < 1200; ms += 30) {
            uintptr_t b = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
            if (b && seen_ms < 0) {
                uint32_t fstep = 0;
                if (mdbg_copyout(pid, (intptr_t)(b + (0x0afab4a0u - GP_BASE_VA)), &fstep, 4) == 0 &&
                    fstep == 0x39aec33eu) {
                    seen_ms = ms;
                    logf("stagger: vi-patch 40 FPS marker seen at +%d ms, settling 200 ms\n", ms);
                }
            }
            if (seen_ms >= 0 && ms - seen_ms >= 200)
                break;
            sleep_ms(30);
        }
        uintptr_t base = (uintptr_t)kernel_dynlib_mapbase_addr(pid, 0);
        if (!base) {
            logf("ABORT: image base 0\n");
            return 1;
        }
        (void)apply_gpumem_patch(pid, base);
        apply_1116p_patch(pid, base);

        /* Wait until game sets active_upscaler (0xb3d2138) and SetFlip GOT is resolved */
        logf("waiting for game upscaler + VideoOut init (load your save into the world)...\n");
        int up_seen_s = -1;
        for (int sec = 0; sec < 180; sec++) {
            if (proc_stopped(pid) < 0) {
                logf("ABORT: game exited during boot\n");
                return 1;
            }
            uint64_t up = 0, sf = 0;
            (void)mdbg_copyout(pid, (intptr_t)(base + 0xb3d2138u), &up, 8);
            (void)mdbg_copyout(pid, (intptr_t)(base + VA_SF_GOT), &sf, 8);
            const int sf_ok = (sf != 0 && (sf < base || sf >= base + VA_EBOOT_END));
            const int up_ok = (up == base + 0xb3d2db0u || up == base + 0xb3d2b70u);
            if (sf_ok && up_ok) {
                if (up_seen_s < 0) {
                    up_seen_s = sec;
                    logf("game ready at +%d s (upscaler=%#lx setflip=%#lx), settling 8 s before inject...\n",
                         sec, (unsigned long)up, (unsigned long)sf);
                }
                if (sec - up_seen_s >= 8)
                    break;
            }
            sleep_ms(1000);
        }
    } else {
        logf("hot-attaching to already-running GTA VI pid %d\n", (int)pid);
    }

    if (already_active_in_pid(pid)) {
        logf("ps5-mvexport-loader: m3b3c returned 1 (cold=%d)\n", cold);
        return 1;
    }

    int rc = m3b3c_main();
    logf("ps5-mvexport-loader: m3b3c returned %d (cold=%d)\n", rc, cold);
    return rc;
}
