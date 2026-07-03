/*
 * veh_cow.cpp — Vectored Exception Handler for Copy-On-Write snapshots.
 *
 * The critical ordering invariant:
 *   1. Copy the page while it is still PAGE_READONLY (clean data).
 *   2. Store the shadow pointer (CAS to avoid double-copy).
 *   3. VirtualProtect PAGE_READWRITE so the faulting write can proceed.
 *
 * Violating this order corrupts the snapshot — the page may be
 * modified between unprotect and copy.
 */

#include "veh_cow.h"
#include "arena.h"

#include <cstring>
#include <iostream>

#include <windows.h>

/* ── Globals ────────────────────────────────────────────── */

ShadowPageTable   g_shadow       = {};
std::atomic<bool> g_bgsave_active{false};
static PVOID      g_veh_handle   = nullptr;

/* ── VEH handler ────────────────────────────────────────── */

static LONG WINAPI veh_handler(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;

    /* ExceptionInformation[0]:  0 = read,  1 = write,  8 = DEP */
    ULONG_PTR rw         = info->ExceptionRecord->ExceptionInformation[0];
    ULONG_PTR fault_addr = info->ExceptionRecord->ExceptionInformation[1];

    if (rw != 1 || !g_arena)
        return EXCEPTION_CONTINUE_SEARCH;

    auto arena_start = reinterpret_cast<uintptr_t>(g_arena->base());
    auto arena_end   = arena_start + g_arena->size();

    if (fault_addr < arena_start || fault_addr >= arena_end)
        return EXCEPTION_CONTINUE_SEARCH;

    /* ── This fault is ours. ───────────────────────────── */

    uintptr_t page_addr  = fault_addr & ~(VEYR_PAGE_SIZE - 1);
    size_t    page_index  = (page_addr - arena_start) / VEYR_PAGE_SIZE;

    /*
     * Step 1: Allocate a shadow buffer.
     * Use VirtualAlloc (not malloc/new) to avoid CRT heap
     * deadlocks — we are inside an exception handler.
     */
    void* shadow = VirtualAlloc(nullptr, VEYR_PAGE_SIZE,
                                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!shadow)
        return EXCEPTION_CONTINUE_SEARCH;

    /*
     * Step 2: Copy the page WHILE IT IS STILL READ-ONLY.
     * The faulting thread is suspended at the write instruction;
     * no other thread can modify this page because it is still
     * protected. This guarantees a clean, point-in-time copy.
     */
    std::memcpy(shadow, reinterpret_cast<void*>(page_addr), VEYR_PAGE_SIZE);

    /*
     * Step 3: Store the shadow pointer with CAS.
     * If another thread already shadowed this page (two threads
     * faulted on the same page simultaneously), discard ours —
     * both copies are identical (both copied while the page was
     * still read-only).
     */
    void* expected = nullptr;
    if (!g_shadow.entries[page_index].compare_exchange_strong(
            expected, shadow, std::memory_order_acq_rel)) {
        VirtualFree(shadow, 0, MEM_RELEASE);
    }

    /*
     * Step 4: Make the page writable LAST.
     * Only after the clean shadow is safely stored do we allow
     * the faulting instruction to proceed and mutate the page.
     */
    DWORD old_protect;
    VirtualProtect(reinterpret_cast<LPVOID>(page_addr),
                   VEYR_PAGE_SIZE, PAGE_READWRITE, &old_protect);

    return EXCEPTION_CONTINUE_EXECUTION;
}

/* ── Public interface ───────────────────────────────────── */

void veh_init() {
    /* Allocate shadow page table (one pointer per arena page). */
    size_t page_count = g_arena->size() / VEYR_PAGE_SIZE;
    size_t table_bytes = page_count * sizeof(std::atomic<void*>);

    auto* mem = static_cast<std::atomic<void*>*>(
        VirtualAlloc(nullptr, table_bytes,
                     MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!mem) {
        std::cerr << "[veyr] failed to allocate shadow page table\n";
        return;
    }

    g_shadow.entries = mem;
    g_shadow.count   = page_count;

    /* Zero-initialize all entries to nullptr. */
    std::memset(mem, 0, table_bytes);

    /* Register VEH as the first handler in the chain. */
    g_veh_handle = AddVectoredExceptionHandler(1, veh_handler);
    if (!g_veh_handle)
        std::cerr << "[veyr] failed to register VEH\n";
}

void veh_shutdown() {
    if (g_veh_handle) {
        RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = nullptr;
    }

    if (g_shadow.entries) {
        VirtualFree(g_shadow.entries, 0, MEM_RELEASE);
        g_shadow.entries = nullptr;
    }
}

void snapshot_protect() {
    DWORD old;
    VirtualProtect(g_arena->base(), g_arena->size(), PAGE_READONLY, &old);
}

void snapshot_unprotect() {
    DWORD old;
    VirtualProtect(g_arena->base(), g_arena->size(), PAGE_READWRITE, &old);
}

void shadow_reset() {
    for (size_t i = 0; i < g_shadow.count; ++i) {
        void* page = g_shadow.entries[i].exchange(nullptr,
                                                   std::memory_order_relaxed);
        if (page)
            VirtualFree(page, 0, MEM_RELEASE);
    }
}
