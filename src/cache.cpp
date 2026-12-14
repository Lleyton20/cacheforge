#include "cacheforge/cache.hpp"
#include <algorithm>
#include <functional>

namespace cacheforge {
Cache::Cache(std::size_t capacity, std::size_t num_shards)
    : capacity_(capacity == 0 ? 1 : capacity),
      shards_(num_shards == 0 ? 1 : num_shards) {
  std::size_t base = capacity_ / shards_.size();
  std::size_t rem = capacity_ % shards_.size();
  for (std::size_t i = 0; i < shards_.size(); ++i)
    shards_[i].capacity = std::max<std::size_t>(1, base + (i < rem ? 1 : 0));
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
  if (it == s.index.end()) return false;
  s.lru.splice(s.lru.begin(), s.lru, it->second);
  out = it->second->value;
  return true;
}
void Cache::set(const std::string& key, const std::string& value) {
  Shard& s = shard_for(key);
  std::lock_guard<std::mutex> lock(s.mu);
  auto it = s.index.find(key);
  if (it != s.index.end()) {
    it->second->value = value;
    s.lru.splice(s.lru.begin(), s.lru, it->second);
    return;
  }
  s.lru.push_front(Entry{key, value});
  s.index[key] = s.lru.begin();
  while (s.lru.size() > s.capacity) {
    s.index.erase(s.lru.back().key);
    s.lru.pop_back();
  }
}
bool Cache::erase(const std::string& key) {
  Shard& s = shard_for(key);
  std::lock_guard<std::mutex> lock(s.mu);
  auto it = s.index.find(key);
  if (it == s.index.end()) return false;
  s.lru.erase(it->second);
  s.index.erase(it);
  return true;
}
std::size_t Cache::size() const {
  std::size_t n = 0;
  for (const auto& s : shards_) {
    std::lock_guard<std::mutex> lock(s.mu);
    n += s.lru.size();
  }
  return n;
}
}  // namespace cacheforge
