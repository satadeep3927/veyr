# Veyr: VEH Copy-On-Write Database Prototype

Veyr is an experimental, insanely fast in-memory key-value store prototype that demonstrates **Zero-Pause Background Snapshots** on Windows using **Vectored Exception Handling (VEH)**. 

It implements a lock-free flat hash map with a custom bump allocator, parsing the Redis Serialization Protocol (RESP) over a multi-threaded asynchronous TCP server (Boost.Asio).

## The Core Concept: VEH COW

Traditional in-memory databases (like Redis) fork a child process to create a point-in-time snapshot of memory (BGSAVE) without pausing writers. However, Windows does not have `fork()`. 

To solve this on Windows, Veyr implements **Copy-On-Write (COW)** entirely in user-space:
1. **The Arena**: All database state is allocated inside a single massive `VirtualAlloc` block.
2. **Snapshotting**: When a `BGSAVE` is triggered, the entire arena is marked as `PAGE_READONLY`.
3. **Vectored Exception Handler**: Any thread attempting to write to the database will trigger an Access Violation (`0xC0000005`). The custom VEH intercepts this hardware fault, copies the 4KB page into a lock-free shadow page table, restores `PAGE_READWRITE` to the original page, and resumes the thread's execution seamlessly.
4. **Zero Deadlocks**: Because the shadow pages are allocated directly via `VirtualAlloc`, the VEH handler completely bypasses the CRT heap, avoiding the deadlocks that plague Rust implementations using global allocators.

## Lock-Free Architecture

To achieve massive throughput (millions of RPS), Veyr avoids `std::mutex` and `std::shared_mutex` entirely on the hot path:
- **Lock-Free Map**: A pre-allocated flat array of `Slot`s (`std::atomic<Entry*>`).
- **Immutable Entries**: Every `SET` command allocates a new `Entry` containing both the variable-length key and value. This entry is published to the hash map using a single atomic `compare_exchange_strong`, completely eliminating TOCTOU (Time-Of-Check to Time-Of-Use) data races.
- **Lock-Free Shadow Table**: The shadow page table used by the VEH is a pre-allocated array of atomic pointers. Multiple threads faulting on the same page will gracefully resolve via atomic CAS.

## Building

Requires MSVC (Visual Studio) and CMake.

```powershell
# Install boost-asio via vcpkg, then compile:
cmake -B build -S . -DCMAKE_TOOLCHAIN_FILE="path/to/vcpkg.cmake"
cmake --build build --config Release
```

Run the server:
```powershell
.\build\Release\veyr.exe
# Server listening on port 6380 (Redis Benchmark Compatible).
```

## Benchmarks

Veyr is built to be tested directly against `redis-benchmark`. 

### Command
```bash
redis-benchmark.exe -h 127.0.0.1 -p 6380 -c 100 -P 200 -t get,set -n 1000000
```

### Results (100 parallel clients, 200 pipeline)

**SET (Writes): ~3.3 Million Requests per Second**
```text
====== SET ======
  1000000 requests completed in 0.30 seconds
  100 parallel clients
  3 bytes payload
  keep alive: 1

0.00% <= 2 milliseconds
49.42% <= 3 milliseconds
95.90% <= 4 milliseconds
99.30% <= 5 milliseconds
100.00% <= 6 milliseconds
3311258.50 requests per second
```

**GET (Reads): ~4.1 Million Requests per Second**
```text
====== GET ======
  1000000 requests completed in 0.24 seconds
  100 parallel clients
  3 bytes payload
  keep alive: 1

0.00% <= 1 milliseconds
3.04% <= 2 milliseconds
95.28% <= 3 milliseconds
99.10% <= 4 milliseconds
100.00% <= 4 milliseconds
4132231.50 requests per second
```

These speeds are achieved dynamically allocating variable-length strings over a TCP loopback connection, all while supporting instant background snapshotting with zero application pauses.
