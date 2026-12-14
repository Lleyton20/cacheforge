#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace cacheforge {

struct Stats {
  std::uint64_t hits = 0;
  std::uint64_t misses = 0;
  std::uint64_t evictions = 0;
  std::uint64_t expirations = 0;
  std::size_t size = 0;
  std::size_t capacity = 0;
};

// One live entry, as exported for snapshotting. ttl_remaining_ms is -1 when
// the entry never expires, otherwise milliseconds left at export time.
struct SnapshotEntry {
  std::string key;
  std::string value;
  std::int64_t ttl_remaining_ms = -1;
};

// Thread-safe in-memory cache with LRU eviction and per-key TTL.
//
// Keys are sharded by hash (16 shards by default); each shard has its own
// mutex, hash index, and LRU list, so unrelated keys rarely contend.
// Capacity is split across shards, so eviction is per-shard: a hot shard can
// evict while another still has room. That is the deliberate trade for
// avoiding one global lock (see README "Design tradeoffs").
//
// TTL expiry is lazy on access (get/set/erase check the deadline) plus an
// explicit sweep_expired() for callers that want active reclamation.
class Cache {
 public:
  explicit Cache(std::size_t capacity, std::size_t num_shards = 16);

  Cache(const Cache&) = delete;
  Cache& operator=(const Cache&) = delete;

  // Returns true and copies the value to `out` on a live hit. An expired
  // entry is removed, counted as an expiration and a miss.
  bool get(const std::string& key, std::string& out);

  // Inserts or updates. ttl_ms <= 0 or std::nullopt means "no expiry".
  // Updating an existing key replaces its TTL and makes it most-recently-used.
  void set(const std::string& key, const std::string& value,
           std::optional<std::int64_t> ttl_ms = std::nullopt);

  // True if a live entry was removed.
  bool erase(const std::string& key);

  void clear();

  // Actively remove every expired entry. Returns how many were removed.
  std::size_t sweep_expired();

  Stats stats() const;
  std::size_t size() const;
  std::size_t capacity() const { return capacity_; }
  std::size_t num_shards() const { return shards_.size(); }

  // Live entries, most-recently-used first within each shard. Expired
  // entries encountered are removed and counted as expirations.
  std::vector<SnapshotEntry> export_entries();

  // Replaces current contents with `entries` (as produced by
  // export_entries / a snapshot load). Entries with ttl_remaining_ms == 0
  // are already expired and skipped; capacity eviction still applies.
  void import_entries(const std::vector<SnapshotEntry>& entries);

 private:
  struct Entry {
    std::string key;
    std::string value;
    std::optional<std::chrono::steady_clock::time_point> expires_at;
  };
  struct Shard {
    mutable std::mutex mu;
    std::list<Entry> lru;  // front = most recently used, back = evict next
    std::unordered_map<std::string, std::list<Entry>::iterator> index;
    std::size_t capacity = 0;
  };

  Shard& shard_for(const std::string& key);
  const Shard& shard_for(const std::string& key) const;

  std::size_t capacity_;  // effective capacity (sum of shard capacities)
  std::vector<Shard> shards_;

  std::atomic<std::uint64_t> hits_{0};
  std::atomic<std::uint64_t> misses_{0};
  std::atomic<std::uint64_t> evictions_{0};
  std::atomic<std::uint64_t> expirations_{0};
};

}  // namespace cacheforge
