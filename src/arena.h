#pragma once
/*
 * arena.h — Lock-free bump allocator and flat hash map.
 *
 * All database memory lives in a single VirtualAlloc block.
 * This is the block we mark PAGE_READONLY during BGSAVE so
 * the VEH handler can intercept writes and snapshot pages.
 */

#include <atomic>
#include <cstdint>
#include <cstddef>

/* ── Core constants ─────────────────────────────────────── */

constexpr size_t   VEYR_PAGE_SIZE      = 4096;
constexpr size_t   ARENA_SIZE          = 512ULL * 1024 * 1024;  /* 512 MB */
constexpr size_t   SLOT_COUNT          = 4'000'000;
constexpr size_t   MAX_PROBE_DISTANCE  = 1000;
constexpr uint16_t LISTEN_PORT         = 6380;
constexpr size_t   READ_BUFFER_SIZE    = 8192;

/* ── Arena allocator ────────────────────────────────────── */

/*
 * Lock-free bump allocator backed by VirtualAlloc.
 *
 * Allocation is a single atomic CAS on the offset counter.
 * Deallocation is a no-op — memory is reclaimed only when
 * the entire arena is reset (not implemented in prototype).
 */
class Arena {
public:
    explicit Arena(size_t bytes);
    ~Arena();

    Arena(const Arena&)            = delete;
    Arena& operator=(const Arena&) = delete;

    void*  allocate(size_t bytes, size_t alignment);
    void*  base()  const { return base_; }
    size_t size()  const { return size_; }
    size_t used()  const { return offset_.load(std::memory_order_relaxed); }

private:
    void*              base_;
    size_t             size_;
    std::atomic<size_t> offset_;
};

/* ── Hash map entry ─────────────────────────────────────── */

/*
 * Immutable key-value pair stored in the arena.
 *
 * Layout:  [key_len | val_len | key bytes... | val bytes...]
 *
 * Once published, an Entry is never modified — updates
 * allocate a new Entry and atomically swap the slot pointer.
 * This eliminates the TOCTOU window between key and value.
 */
struct Entry {
    uint32_t key_len;
    uint32_t val_len;
    char     data[1]; /* key_data[key_len] followed by val_data[val_len] */

    const char* key_data() const { return data; }
    const char* val_data() const { return data + key_len; }
};

/*
 * One slot in the pre-allocated flat hash map.
 * A null pointer means the slot is empty.
 */
struct Slot {
    std::atomic<Entry*> entry{nullptr};
};

/* ── Global state ───────────────────────────────────────── */

extern Arena* g_arena;
extern Slot*  g_slots;

void map_init();
bool map_set(const char* key, uint32_t key_len,
             const char* val, uint32_t val_len);
bool map_get(const char* key, uint32_t key_len,
             const char** out_val, uint32_t* out_val_len);
