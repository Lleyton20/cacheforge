# CacheForge Walkthrough — Interview Defense

How to explain this project, decision by decision, grounded in the code. If you can't say it in your own words, don't claim it — re-read the file named next to each answer.

## The 30-second pitch

"CacheForge is an in-memory cache engine in C++17 with no dependencies. It does LRU eviction and per-key TTL, it's thread-safe by sharding keys across 16 independently-locked shards, it persists to a versioned binary snapshot, and it serves a Redis-like text protocol over TCP. I built it to learn the systems problems behind Redis/Memcached — eviction, expiry, lock contention, wire protocols, crash recovery — and I benchmarked it and tested it under ASan/UBSan, including a concurrent stress test."

## Core data structure (`include/cacheforge/cache.hpp`, `src/cache.cpp`)

**Q: How do you get O(1) LRU?**
Each shard has a `std::list<Entry>` (front = most recently used, back = eviction victim) and an `unordered_map<string, list::iterator>`. Lookup is the hash map; on a hit, `list::splice` moves the node to the front in O(1) without invalidating iterators — that's the key property that makes this design work. Eviction pops the back and erases its key from the map. The map stores iterators, not values, so there's exactly one copy of each entry.

**Q: Why not `std::map` / a vector / timestamps + heap?**
`std::map` is O(log n) for no benefit. A vector makes move-to-front O(n). A min-heap of last-access times gives approximate LRU with lazy deletion, but then eviction may need to skip stale heap entries and you lose exact ordering. List+map is the textbook exact-LRU structure; its weakness is pointer-chasing and per-node allocation, which I'd fix with an intrusive list over a flat arena if throughput were the goal.

**Q: What happens on `set` for an existing key?**
Value and TTL are replaced and the node splices to the front — updating counts as use. If the existing entry had already expired, it's removed and counted as an expiration first, then inserted fresh.

## Sharding and concurrency

**Q: Why 16 shards? Why not one lock, or a lock-free design?**
One global mutex serializes everything — simple, exact global LRU, but throughput caps at one core. Sharding by `hash(key) % 16` means unrelated keys almost never contend, and every operation takes exactly one lock, so there's no lock-ordering/deadlock question at all. 16 is a reasonable default for a handful of cores; it's a constructor parameter. Lock-free (CAS-based) hash tables exist but exact LRU ordering under lock-free concurrency is genuinely hard — most real caches either shard (Memcached-style) or go single-threaded with an event loop (Redis). I chose the design I could make correct and explain.

**Q: What's the downside of sharding here?**
Eviction is approximate. Capacity is split across shards, so a hot shard evicts while a cold shard has free slots, and "LRU" is per-shard, not global. Hash skew makes it worse. That's the explicit trade for parallelism. Also, if requested capacity < shard count, each shard still gets ≥1 slot, so effective capacity can exceed the request — documented in the header.

**Q: How are stats kept without a lock?**
`std::atomic<uint64_t>` counters with relaxed ordering. They're statistics, not synchronization — no other data's visibility depends on them, so relaxed is correct and cheapest. Size is computed by locking each shard in turn and summing; it's exact at the moment each shard is read, though not a single atomic snapshot across shards. In the stress test I assert `hits + misses == total get calls` after joining all threads — that only holds because every `get` increments exactly one counter on every path, including the expired-entry path.

**Q: How do you know it's thread-safe?**
Three layers: the design argument (one lock per op, no shared state outside shards except atomics), the stress test (8 threads × 20k mixed ops over an overlapping key space, plus 8 threads hammering one hot key, asserting size ≤ capacity and stats consistency), and ASan/UBSan runs in CI. ThreadSanitizer would be the next tool — I haven't run TSan on it, and I'd say so if asked rather than bluff.

## TTL expiry

**Q: Lazy vs. active expiry — why both?**
Lazy (check deadline on get/set/erase) is free for untouched keys but leaves dead entries holding capacity. Active sweep reclaims promptly but scanning everything is O(size). So: lazy checks always, `sweep_expired()` for explicit reclamation, and the server runs a sweep thread every second. Deadlines use `steady_clock` (monotonic) — wall-clock changes can't resurrect or prematurely kill entries. At scale I'd replace the full scan with a timing wheel or Redis-style random sampling.

**Q: Does an expired entry count as an eviction?**
No — expirations and evictions are separate counters, including when the eviction victim at the back of the LRU turns out to be expired. That distinction matters if you're tuning TTLs vs. capacity from stats.

## Snapshot persistence (`src/snapshot.cpp`)

**Q: Describe the format and why.**
Magic `CFORGE01`, version, entry count, then length-prefixed records (key len, value len, TTL-remaining-ms, key bytes, value bytes), all little-endian encoded byte-by-byte so the format doesn't depend on host struct layout or endianness. Length-prefixing means keys/values can contain spaces or arbitrary bytes. TTL is stored as *remaining* time, so a snapshot doesn't extend or shorten lifetimes beyond the save/load gap.

**Q: What if the file is corrupt or truncated?**
Load parses and validates everything into a temporary vector first — magic, version, count and per-field length sanity caps (so a corrupt length can't trigger a giant allocation), truncation, trailing bytes — and only imports on full success. A bad file leaves the live cache untouched. Tests cover garbage, truncated, and missing files. What it does *not* do: checksum the payload, so silent bit-flips inside a value would load as-is. Adding a CRC32 per record or per file is the obvious next step, and I can say exactly where it would go.

**Q: Why not a WAL?**
Scope. A snapshot is simple and loads fast; a write-ahead log gives per-write durability at the cost of write amplification, fsync policy decisions, and replay. For a cache — where losing data means cache misses, not data loss — snapshot-only is defensible, and the README says writes since the last snapshot are lost.

**Q: Is the snapshot a consistent point-in-time view?**
Per-shard, yes (each shard is copied under its lock); across shards, no — shard 0 is captured slightly before shard 15. For a cache that's acceptable; a database would need a global lock or copy-on-write fork like Redis's BGSAVE.

## TCP server and protocol (`src/server.cpp`, `src/protocol.cpp`)

**Q: Why thread-per-connection instead of epoll?**
At this scale it's simpler and correct: blocking `recv`, line buffering, detached thread per client, shared cache. It breaks down with tens of thousands of mostly-idle connections (thread stacks, scheduler pressure) — that's when an epoll/kqueue event loop earns its complexity. I know where the ceiling is and what the next design is.

**Q: Details that show care?**
`SIGPIPE` ignored so a vanished client can't kill the server; `SO_REUSEADDR` for fast restarts; `TCP_NODELAY` since request/response ping-pong shouldn't wait on Nagle; 64 KiB max line so a client can't grow server memory unboundedly; partial reads handled by buffering until `\n`; `\r\n` tolerated. The server binds `127.0.0.1` only because there's no auth or TLS — exposing it would be a vulnerability, and the README says so.

**Q: Why is protocol parsing factored out of the server?**
So it's unit-testable without sockets: `parse_command` and `execute_command` are pure functions over a `Cache`, and the tests cover grammar edge cases (bad TTLs, wrong arity, unknown verbs, case-insensitivity) directly. The server is then just I/O plumbing.

## Benchmark (`src/bench.cpp`)

**Q: What did you measure and what are the caveats?**
80/20 GET/SET, 100k pre-populated keys, uniform random, per-op `steady_clock` timing for p50/p95/p99 plus wall-clock throughput. Caveats I'd volunteer: the dev VM is shared and CPU-throttled, so throughput varies run to run (README reports a real captured run and the variance, not a cherry-picked best); per-op timing adds overhead to the latency numbers; uniform-random keys flatter sharding compared to a skewed real workload; capacity had headroom so eviction wasn't measured. Reporting percentiles instead of averages, and stating the machine, is the point.

**Q: Why doesn't 4 threads give 4× single-thread?**
Lock contention on hot shards, atomic counter cache-line bouncing, pointer-chasing through list nodes that don't fit in cache, string hashing/copying per op, and a throttled shared VM. The p99 tail grows under threads even when median stays ~1µs — that's contention and scheduling, visible in the captured numbers.

## Testing

86 checks in a hand-rolled harness (no test framework dependency): LRU order (single-shard cache so order is exact, not hash-dependent), TTL lazy expiry and sweep with short real TTLs, stats accuracy, snapshot round-trip including space-containing keys and TTL survival, corrupt/truncated snapshot rejection with the live cache untouched, protocol parsing/execution, and the concurrency stress tests. CI runs Make build+test, CMake build+ctest, and an ASan/UBSan job on every push.

**Q: What would you test next?**
TSan run; a model-based test comparing against a simple reference LRU over random op sequences; snapshot load into a smaller-capacity cache (eviction during import); protocol fuzzing with random bytes.

## Likely "what next" questions

- **Scale it**: epoll event loop, intrusive list + arena allocation, CLOCK eviction approximation, timing wheel for TTL, CRC on snapshots, periodic snapshots in server mode.
- **Distribute it**: consistent hashing with virtual nodes across nodes, replication — and the honest note that this is where it stops being a weekend project.
- **Compare to Redis**: Redis is single-threaded with an event loop, sampled expiry, fork-based snapshots, and a binary-safe protocol (RESP). CacheForge shards across threads, sweeps actively, and uses a simpler text protocol. Knowing *why* Redis made opposite choices is the real interview answer.
