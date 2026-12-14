# CacheForge

A high-performance in-memory cache engine in C++17 — LRU eviction, per-key TTL, hash-sharded thread safety, snapshot persistence, and a TCP server — with zero external dependencies.

Built to understand, from first principles, the systems problems behind tools like Redis and Memcached: eviction policy, expiry, lock contention, wire protocols, and crash recovery, without hiding behind a framework.

## Features

- **LRU eviction** — `unordered_map<key, list::iterator>` + `std::list`, O(1) get/set/evict via `splice`
- **Per-key TTL** — lazy expiry on access plus an active sweep (the server sweeps every second)
- **Thread-safe via sharding** — 16 shards by key hash, each with its own mutex, index, and LRU list
- **Stats** — hits, misses, evictions, expirations, size, capacity (atomic counters, no lock on the read path)
- **Snapshot persistence** — versioned, length-prefixed binary format; corrupt/truncated files are rejected without touching the live cache
- **TCP server + CLI client** — POSIX sockets, thread-per-connection, simple text protocol
- **Benchmark binary** — mixed GET/SET workload with real throughput and p50/p95/p99 latency
- **Tests** — hand-rolled assert harness (zero deps), including a multi-threaded stress test; CI runs build + tests and an ASan/UBSan job

## Demo

In-process demo (no server needed):

```console
$ ./cacheforge demo
> SET user:42 Lleyton
OK
> SET session:abc token-xyz TTL 1
OK
> GET user:42
VALUE Lleyton
> GET missing
NOT_FOUND
(waiting 1.1s for session:abc to expire)
> GET session:abc
NOT_FOUND
> STATS
STATS hits=1 misses=2 evictions=0 expirations=1 size=1 capacity=1000
snapshot round-trip: GET user:42 -> Lleyton
```

Server + client session (real captured output):

```console
$ ./cacheforge server 7379 100000 &
cacheforge listening on 127.0.0.1:7379 capacity=100000 shards=16

$ printf 'PING\nSET user:42 Lleyton\nSET session:abc token-xyz TTL 60\nGET user:42\nGET missing\nSTATS\nDEL session:abc\nQUIT\n' \
    | ./cacheforge client 127.0.0.1 7379
PONG
OK
OK
VALUE Lleyton
NOT_FOUND
STATS hits=1 misses=1 evictions=0 expirations=0 size=2 capacity=100000
DELETED 1
BYE

$ ./cacheforge client 127.0.0.1 7379 GET user:42
VALUE Lleyton
```

## Build and run

Requires a C++17 compiler and POSIX sockets (Linux/macOS). No dependencies to install.

```bash
make -j4            # cacheforge, cacheforge-bench, cacheforge-tests
make test           # 86 checks
./cacheforge demo
./cacheforge server 7379 100000     # port, capacity
./cacheforge client 127.0.0.1 7379  # interactive stdin client
./cacheforge-bench 4                # threads, [total_ops], [keys]
```

Or with CMake:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

Sanitizer build: `make clean && make SAN=1 cacheforge-tests && ./cacheforge-tests`

## Protocol

One command per line; verbs are case-insensitive; keys and values are single whitespace-free tokens.

| Command | Response |
|---|---|
| `PING` | `PONG` |
| `SET <key> <value>` | `OK` |
| `SET <key> <value> TTL <seconds>` | `OK` |
| `GET <key>` | `VALUE <value>` or `NOT_FOUND` |
| `DEL <key>` | `DELETED 1` or `DELETED 0` |
| `STATS` | `STATS hits=N misses=N evictions=N expirations=N size=N capacity=N` |
| `QUIT` | `BYE` |
| anything else | `ERROR <message>` |

## Benchmark

Real captured run on the development machine (shared 4-vCPU VM, `nproc` = 4, g++ 13.3.0, `-O2`): 80% GET / 20% SET over 100,000 pre-populated keys, uniform random, 32-byte values.

```console
$ ./cacheforge-bench 1 1000000
threads=1 ops=1000000 keys=100000 workload=80% GET / 20% SET
elapsed=3.15016s
throughput=317443 ops/sec
latency p50=0.991us p95=1.402us p99=1.733us
hits=799953 misses=0 evictions=0 size=100000

$ ./cacheforge-bench 4 1000000
threads=4 ops=1000000 keys=100000 workload=80% GET / 20% SET
elapsed=1.29711s
throughput=770946 ops/sec
latency p50=1.031us p95=3.826us p99=17.506us
hits=799881 misses=0 evictions=0 size=100000
```

Honest notes: this VM is CPU-throttled and shared, so throughput varies a lot between runs (a single-threaded run earlier in the same session reached ~1.04M ops/sec; other runs were slower than the ones above). Per-operation latency is timed with `steady_clock` around each call, so percentiles include timer overhead. The p99 tail under 4 threads is lock contention on hot shards plus scheduler noise — exactly the tradeoff sharding reduces but does not eliminate. Re-run `./cacheforge-bench` on your own hardware for numbers that mean something there.

## Architecture

```
include/cacheforge/
  cache.hpp      sharded LRU+TTL cache, stats, snapshot entry export/import
  snapshot.hpp   versioned binary snapshot save/load
  protocol.hpp   text protocol parsing + execution (factored out, unit-tested)
  server.hpp     TCP server entry point
src/
  cache.cpp  snapshot.cpp  protocol.cpp  server.cpp  main.cpp  bench.cpp
tests/test_cache.cpp
```

A key hashes to one of 16 shards. Each shard independently owns a mutex, an `unordered_map` from key to LRU-list iterator, and the LRU list itself (front = most recently used). Every operation takes exactly one shard lock, so there is no lock ordering to get wrong and no global bottleneck. Stats are relaxed atomics. The server is thread-per-connection over a shared cache, with a background thread sweeping expired entries once a second.

### Snapshot format (v1)

All integers little-endian: 8-byte magic `CFORGE01`, `uint32` version, `uint64` entry count, then per entry `uint32` key length, `uint32` value length, `int64` TTL-remaining-ms (-1 = no expiry), key bytes, value bytes. Length-prefixed records allow spaces/arbitrary bytes in keys and values. Loading validates the whole file (magic, version, length sanity caps, truncation, trailing bytes) before importing anything, so a bad file leaves the live cache untouched.

## Design tradeoffs

**Sharding vs. one global lock.** A single mutex around one map+list is simpler and gives exact global LRU order, but every operation serializes — throughput caps at one core and tail latency suffers under contention. Sharding by hash lets unrelated keys proceed in parallel, at the cost of approximate eviction: capacity is split per shard, so a hot shard can evict while another has room, and "least recently used" is per-shard, not global. For a cache, that approximation is usually worth it; Redis sidesteps the question with a single-threaded event loop, which trades multi-core use for zero locking.

**Lazy vs. active TTL expiry.** Lazy expiry (check the deadline on access) costs nothing for keys nobody touches, but dead entries keep occupying capacity until accessed or evicted. Active expiry (a periodic sweep) reclaims promptly but burns CPU scanning live entries. CacheForge does both: lazy checks on get/set/erase, an explicit `sweep_expired()`, and a 1-second sweep thread in server mode. A production system would likely use a timing wheel or sampled expiry (Redis samples random keys) instead of a full scan.

**LRU data structure.** `std::list` + `unordered_map<key, iterator>` gives O(1) lookup, O(1) move-to-front via `splice` (iterators stay valid), and O(1) eviction from the back. The cost is pointer-chasing and a heap node per entry — cache-unfriendly compared to an intrusive list over a flat array or a CLOCK/second-chance approximation over a ring buffer, which is what I'd explore next for raw throughput.

**Snapshot vs. WAL.** A snapshot is simple and loads fast, but writes after the last snapshot are lost on crash. A write-ahead log would give durability per write at the cost of write amplification and replay time. CacheForge is a cache, not a database, so snapshot-only is the deliberate scope.

## What this maps to

C++ systems / infrastructure / quant-engineering internships ask for exactly these skills: hash tables and linked-list invariants, mutex granularity and contention, atomics, POSIX socket programming, binary file formats with corruption handling, latency percentiles instead of averages, and sanitizer-clean concurrent code. See [WALKTHROUGH.md](WALKTHROUGH.md) for the interview defense of every decision.

## Limitations (honest)

- **Single-node**: no replication, clustering, or consistent hashing across machines.
- **No auth/TLS**: the server binds `127.0.0.1` only, by design. Do not expose it.
- **Snapshot, not WAL**: writes since the last snapshot are lost on crash; snapshotting is manual via the API/demo, not periodic in server mode.
- **Approximate eviction**: per-shard LRU and per-shard capacity (see tradeoffs). Effective capacity can exceed the requested capacity when capacity < shard count.
- **Protocol values are single tokens**: no spaces or binary values over the wire (the C++ API and snapshot format handle arbitrary bytes).
- **Thread-per-connection**: fine at this scale; an epoll/event-loop design would be the next step for many idle connections.
- **Full-scan sweep**: `sweep_expired()` is O(size); a timing wheel would scale better.

## License

MIT — see [LICENSE](LICENSE).
