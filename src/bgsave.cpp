/*
 * bgsave.cpp — Background snapshot thread.
 *
 * 1. Mark the arena PAGE_READONLY.
 * 2. Walk every page: if the VEH handler shadowed a page
 *    (meaning a writer touched it), write the shadow copy;
 *    otherwise write the live page.
 * 3. Unprotect the arena and free shadow pages.
 *
 * The reentrancy guard (g_bgsave_active) prevents two
 * concurrent snapshots from corrupting each other.
 */

#include "bgsave.h"
#include "arena.h"
#include "veh_cow.h"

#include <chrono>
#include <fstream>
#include <iostream>

#include <windows.h>

void bgsave_run() {
    /* ── Reentrancy guard ───────────────────────────────── */
    bool expected = false;
    if (!g_bgsave_active.compare_exchange_strong(expected, true)) {
        std::cerr << "[bgsave] snapshot already in progress\n";
        return;
    }

    auto t0 = std::chrono::steady_clock::now();
    std::cout << "[bgsave] starting background save...\n";

    snapshot_protect();

    auto   arena_start = reinterpret_cast<uintptr_t>(g_arena->base());
    size_t arena_bytes = g_arena->size();

    std::ofstream out("snapshot.bin", std::ios::binary);

    for (size_t i = 0; i < g_shadow.count; ++i) {
        void* shadow = g_shadow.entries[i].load(std::memory_order_acquire);
        const void* src = shadow
            ? shadow
            : reinterpret_cast<const void*>(arena_start + i * VEYR_PAGE_SIZE);

        out.write(static_cast<const char*>(src), VEYR_PAGE_SIZE);
    }

    out.close();
    snapshot_unprotect();
    shadow_reset();

    auto t1 = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();

    std::cout << "[bgsave] complete. " << arena_bytes
              << " bytes written in " << ms << " ms.\n";

    g_bgsave_active.store(false, std::memory_order_release);
}
