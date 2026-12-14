#include "cacheforge/cache.hpp"

#include <algorithm>
#include <functional>

namespace cacheforge {
namespace {

using Clock = std::chrono::steady_clock;

bool expired(const std::optional<Clock::time_point>& deadline,
             Clock::time_point now) {
  return deadline.has_value() && now >= *deadline;
}

}  // namespace

Cache::Cache(std::size_t capacity, std::size_t num_shards)
    : capacity_(0), shards_(num_shards == 0 ? 1 : num_shards) {
  if (capacity == 0) capacity = 1;
  const std::size_t base = capacity / shards_.size();
  const std::size_t rem = capacity % shards_.size();
  for (std::size_t i = 0; i < shards_.size(); ++i) {
    // At least 1 slot per shard, so effective capacity can exceed the
    // requested capacity when capacity < num_shards.
    shards_[i].capacity = std::max<std::size_t>(1, base + (i < rem ? 1 : 0));
    capacity_ += shards_[i].capacity;
    // Pre-size the index so steady-state inserts don't rehash.
    shards_[i].index.reserve(shards_[i].capacity);
    shards_[i].index.max_load_factor(0.7);
  }
}

Cache::Shard& Cache::shard_for(const std::string& key) {
  return shards_[std::hash<std::string>{}(key) % shards_.size()];
}

const Cache::Shard& Cache::shard_for(const std::string& key) const {
  return shards_[std::hash<std::string>{}(key) % shards_.size()];
}

bool Cache::get(const std::string& key, std::string& out) {
  Shard& s = shard_for(key);
  std::lock_guard<std::mutex> lock(s.mu);
  auto it = s.index.find(key);
  if (it == s.index.end()) {
    misses_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  if (expired(it->second->expires_at, Clock::now())) {
    s.lru.erase(it->second);
    s.index.erase(it);
    expirations_.fetch_add(1, std::memory_order_relaxed);
    misses_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  // splice is O(1) and keeps iterators valid: this is why the LRU is a
  // std::list indexed by unordered_map<key, iterator>.
  s.lru.splice(s.lru.begin(), s.lru, it->second);
  out = it->second->value;
  hits_.fetch_add(1, std::memory_order_relaxed);
  return true;
}

void Cache::set(const std::string& key, const std::string& value,
                std::optional<std::int64_t> ttl_ms) {
  std::optional<Clock::time_point> deadline;
  if (ttl_ms.has_value() && *ttl_ms > 0) {
    deadline = Clock::now() + std::chrono::milliseconds(*ttl_ms);
  }

  Shard& s = shard_for(key);
  std::lock_guard<std::mutex> lock(s.mu);
  auto it = s.index.find(key);
  if (it != s.index.end() && expired(it->second->expires_at, Clock::now())) {
    s.lru.erase(it->second);
    s.index.erase(it);
    expirations_.fetch_add(1, std::memory_order_relaxed);
    it = s.index.end();
  }
  if (it != s.index.end()) {
    it->second->value = value;
    it->second->expires_at = deadline;
    s.lru.splice(s.lru.begin(), s.lru, it->second);
    return;
  }

  s.lru.push_front(Entry{key, value, deadline});
  s.index[key] = s.lru.begin();

  while (s.lru.size() > s.capacity) {
    Entry& victim = s.lru.back();
    if (expired(victim.expires_at, Clock::now())) {
      expirations_.fetch_add(1, std::memory_order_relaxed);
    } else {
      evictions_.fetch_add(1, std::memory_order_relaxed);
    }
    s.index.erase(victim.key);
    s.lru.pop_back();
  }
}

bool Cache::erase(const std::string& key) {
  Shard& s = shard_for(key);
  std::lock_guard<std::mutex> lock(s.mu);
  auto it = s.index.find(key);
  if (it == s.index.end()) return false;
  const bool was_expired = expired(it->second->expires_at, Clock::now());
  s.lru.erase(it->second);
  s.index.erase(it);
  if (was_expired) {
    expirations_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  return true;
}

void Cache::clear() {
  for (auto& s : shards_) {
    std::lock_guard<std::mutex> lock(s.mu);
    s.lru.clear();
    s.index.clear();
  }
}

std::size_t Cache::sweep_expired() {
  const auto now = Clock::now();
  std::size_t removed = 0;
  for (auto& s : shards_) {
    std::lock_guard<std::mutex> lock(s.mu);
    for (auto it = s.lru.begin(); it != s.lru.end();) {
      if (expired(it->expires_at, now)) {
        s.index.erase(it->key);
        it = s.lru.erase(it);
        ++removed;
      } else {
        ++it;
      }
    }
  }
  expirations_.fetch_add(removed, std::memory_order_relaxed);
  return removed;
}

std::size_t Cache::size() const {
  std::size_t n = 0;
  for (const auto& s : shards_) {
    std::lock_guard<std::mutex> lock(s.mu);
    n += s.lru.size();
  }
  return n;
}

Stats Cache::stats() const {
  Stats st;
  st.hits = hits_.load(std::memory_order_relaxed);
  st.misses = misses_.load(std::memory_order_relaxed);
  st.evictions = evictions_.load(std::memory_order_relaxed);
  st.expirations = expirations_.load(std::memory_order_relaxed);
  st.size = size();
  st.capacity = capacity_;
  return st;
}

std::vector<SnapshotEntry> Cache::export_entries() {
  const auto now = Clock::now();
  std::vector<SnapshotEntry> out;
  for (auto& s : shards_) {
    std::lock_guard<std::mutex> lock(s.mu);
    for (auto it = s.lru.begin(); it != s.lru.end();) {
      if (expired(it->expires_at, now)) {
        s.index.erase(it->key);
        it = s.lru.erase(it);
        expirations_.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      SnapshotEntry e;
      e.key = it->key;
      e.value = it->value;
      e.ttl_remaining_ms =
          it->expires_at.has_value()
              ? std::chrono::duration_cast<std::chrono::milliseconds>(
                    *it->expires_at - now)
                    .count()
              : -1;
      out.push_back(std::move(e));
      ++it;
    }
  }
  return out;
}

void Cache::import_entries(const std::vector<SnapshotEntry>& entries) {
  clear();
  // Entries arrive MRU-first per shard; inserting in reverse restores the
  // original recency order because set() puts each key at the front.
  for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
    if (it->ttl_remaining_ms == 0) continue;  // expired in transit
    std::optional<std::int64_t> ttl;
    if (it->ttl_remaining_ms > 0) ttl = it->ttl_remaining_ms;
    set(it->key, it->value, ttl);
  }
}

}  // namespace cacheforge
