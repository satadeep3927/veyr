#pragma once
/*
 * veh_cow.h — Vectored Exception Handler and shadow page table.
 *
 * When BGSAVE marks the arena PAGE_READONLY, any write attempt
 * triggers a hardware page fault (0xC0000005). The VEH handler
 * copies the original page into a shadow buffer, then makes
 * the page writable again so the writer can proceed.
 *
 * The shadow page table is a pre-allocated array of atomic
 * pointers — one per arena page. No locks, no CRT allocations
 * on the fault path (shadow pages are allocated with VirtualAlloc).
 */

#include <atomic>
#include <cstddef>

/* ── Shadow page table ──────────────────────────────────── */

/*
 * Pre-allocated outside the arena (this is bookkeeping, not
 * database memory). Indexed by page number within the arena.
 */
struct ShadowPageTable {
    std::atomic<void*>* entries; /* one per arena page       */
    size_t              count;   /* total number of pages    */
};

extern ShadowPageTable      g_shadow;
extern std::atomic<bool>    g_bgsave_active;

/* ── Public interface ───────────────────────────────────── */

void veh_init();
void veh_shutdown();

void snapshot_protect();
void snapshot_unprotect();
void shadow_reset();
