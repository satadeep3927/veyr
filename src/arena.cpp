/*
 * arena.cpp — Lock-free bump allocator and flat hash map.
 */

#include "arena.h"

#include <cstring>
#include <stdexcept>

#include <windows.h>

/* ── Globals ────────────────────────────────────────────── */

Arena* g_arena  = nullptr;
Slot*  g_slots  = nullptr;

/* ── Arena implementation ───────────────────────────────── */

Arena::Arena(size_t bytes) : size_(bytes), offset_(0) {
    base_ = VirtualAlloc(nullptr, bytes,
                         MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!base_)
        throw std::bad_alloc();
}

Arena::~Arena() {
    if (base_)
        VirtualFree(base_, 0, MEM_RELEASE);
}

void* Arena::allocate(size_t bytes, size_t alignment) {
    size_t cur = offset_.load(std::memory_order_relaxed);
    size_t aligned, next;

    do {
        aligned = (cur + alignment - 1) & ~(alignment - 1);
        next    = aligned + bytes;
        if (next > size_)
            throw std::bad_alloc();
    } while (!offset_.compare_exchange_weak(
                 cur, next, std::memory_order_relaxed));

    return static_cast<char*>(base_) + aligned;
}

/* ── FNV-1a hash ────────────────────────────────────────── */

static size_t fnv1a(const char* key, uint32_t len) {
    size_t h = 0xcbf29ce484222325ULL;
    for (uint32_t i = 0; i < len; ++i) {
        h ^= static_cast<unsigned char>(key[i]);
        h *= 0x100000001b3ULL;
    }
    return h;
}

/* ── Allocate an Entry in the arena ─────────────────────── */

static Entry* make_entry(const char* key, uint32_t key_len,
                         const char* val, uint32_t val_len) {
    size_t total = offsetof(Entry, data) + key_len + val_len;
    void*  mem   = g_arena->allocate(total, alignof(Entry));
    auto*  e     = static_cast<Entry*>(mem);

    e->key_len = key_len;
    e->val_len = val_len;
    std::memcpy(e->data,           key, key_len);
    std::memcpy(e->data + key_len, val, val_len);
    return e;
}

/* ── Hash map operations ────────────────────────────────── */

void map_init() {
    void* mem = g_arena->allocate(sizeof(Slot) * SLOT_COUNT, alignof(Slot));
    g_slots   = new (mem) Slot[SLOT_COUNT]();
}

bool map_set(const char* key, uint32_t key_len,
             const char* val, uint32_t val_len) {
    size_t idx = fnv1a(key, key_len) % SLOT_COUNT;

    for (size_t i = 0; i < MAX_PROBE_DISTANCE; ++i) {
        Slot&  slot     = g_slots[idx];
        Entry* existing = slot.entry.load(std::memory_order_acquire);

        if (existing == nullptr) {
            /*
             * Empty slot — allocate a combined key+val Entry
             * and try to claim the slot with a single CAS.
             * Because key and value live in the same Entry,
             * there is no window where a reader can see
             * the key but not the value.
             */
            Entry* e        = make_entry(key, key_len, val, val_len);
            Entry* expected = nullptr;

            if (slot.entry.compare_exchange_strong(
                    expected, e, std::memory_order_acq_rel))
                return true;

            /*
             * Lost the CAS — another thread claimed this slot.
             * The wasted allocation is harmless (bump allocator).
             * Fall through and check if the winner has our key.
             */
            existing = slot.entry.load(std::memory_order_acquire);
        }

        if (existing->key_len == key_len &&
            std::memcmp(existing->key_data(), key, key_len) == 0) {
            /*
             * Key match — build a new Entry and atomically
             * swap the pointer. Readers always see a fully
             * formed Entry, never a half-written one.
             */
            Entry* e = make_entry(key, key_len, val, val_len);
            slot.entry.store(e, std::memory_order_release);
            return true;
        }

        idx = (idx + 1) % SLOT_COUNT;
    }
    return false; /* probe limit reached */
}

bool map_get(const char* key, uint32_t key_len,
             const char** out_val, uint32_t* out_val_len) {
    size_t idx = fnv1a(key, key_len) % SLOT_COUNT;

    for (size_t i = 0; i < MAX_PROBE_DISTANCE; ++i) {
        Entry* e = g_slots[idx].entry.load(std::memory_order_acquire);

        if (!e)
            return false;

        if (e->key_len == key_len &&
            std::memcmp(e->key_data(), key, key_len) == 0) {
            *out_val     = e->val_data();
            *out_val_len = e->val_len;
            return true;
        }

        idx = (idx + 1) % SLOT_COUNT;
    }
    return false;
}
