#include "cacheforge/snapshot.hpp"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <vector>

namespace cacheforge {
namespace {

constexpr char kMagic[8] = {'C', 'F', 'O', 'R', 'G', 'E', '0', '1'};
constexpr std::uint32_t kVersion = 1;
// Sanity caps so a corrupt length field cannot trigger a huge allocation.
constexpr std::uint32_t kMaxFieldBytes = 64u * 1024u * 1024u;
constexpr std::uint64_t kMaxEntries = 100'000'000;

void put_u32(std::string& buf, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) buf.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}
void put_u64(std::string& buf, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) buf.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
}

struct Reader {
  const std::string& buf;
  std::size_t pos = 0;
  bool take(std::size_t n, const char*& ptr) {
    if (buf.size() - pos < n) return false;
    ptr = buf.data() + pos;
    pos += n;
    return true;
  }
  bool u32(std::uint32_t& v) {
    const char* p = nullptr;
    if (!take(4, p)) return false;
    v = 0;
    for (int i = 0; i < 4; ++i)
      v |= static_cast<std::uint32_t>(static_cast<unsigned char>(p[i])) << (8 * i);
    return true;
  }
  bool u64(std::uint64_t& v) {
    const char* p = nullptr;
    if (!take(8, p)) return false;
    v = 0;
    for (int i = 0; i < 8; ++i)
      v |= static_cast<std::uint64_t>(static_cast<unsigned char>(p[i])) << (8 * i);
    return true;
  }
};

}  // namespace

bool save_snapshot(Cache& cache, const std::string& path, std::string& error) {
  const auto entries = cache.export_entries();

  std::string buf;
  buf.append(kMagic, sizeof(kMagic));
  put_u32(buf, kVersion);
  put_u64(buf, static_cast<std::uint64_t>(entries.size()));
  for (const auto& e : entries) {
    put_u32(buf, static_cast<std::uint32_t>(e.key.size()));
    put_u32(buf, static_cast<std::uint32_t>(e.value.size()));
    put_u64(buf, static_cast<std::uint64_t>(e.ttl_remaining_ms));
    buf.append(e.key);
    buf.append(e.value);
  }

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    error = "cannot open snapshot for writing: " + path;
    return false;
  }
  out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
  out.flush();
  if (!out) {
    error = "failed writing snapshot: " + path;
    return false;
  }
  return true;
}

bool load_snapshot(Cache& cache, const std::string& path, std::string& error) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    error = "cannot open snapshot: " + path;
    return false;
  }
  std::string buf((std::istreambuf_iterator<char>(in)),
                  std::istreambuf_iterator<char>());
  if (in.bad()) {
    error = "failed reading snapshot: " + path;
    return false;
  }

  Reader r{buf, 0};
  const char* magic = nullptr;
  if (!r.take(sizeof(kMagic), magic) ||
      std::memcmp(magic, kMagic, sizeof(kMagic)) != 0) {
    error = "not a CacheForge snapshot (bad magic): " + path;
    return false;
  }
  std::uint32_t version = 0;
  if (!r.u32(version)) {
    error = "truncated snapshot header: " + path;
    return false;
  }
  if (version != kVersion) {
    error = "unsupported snapshot version " + std::to_string(version) +
            " (expected " + std::to_string(kVersion) + "): " + path;
    return false;
  }
  std::uint64_t count = 0;
  if (!r.u64(count) || count > kMaxEntries) {
    error = "corrupt snapshot entry count: " + path;
    return false;
  }

  // Parse everything before touching the cache: a bad file must not leave
  // a half-loaded cache behind.
  std::vector<SnapshotEntry> entries;
  entries.reserve(static_cast<std::size_t>(count));
  for (std::uint64_t i = 0; i < count; ++i) {
    std::uint32_t key_len = 0, val_len = 0;
    std::uint64_t ttl_bits = 0;
    if (!r.u32(key_len) || !r.u32(val_len) || !r.u64(ttl_bits) ||
        key_len > kMaxFieldBytes || val_len > kMaxFieldBytes) {
      error = "corrupt or truncated snapshot record " + std::to_string(i) +
              ": " + path;
      return false;
    }
    const char* key_ptr = nullptr;
    const char* val_ptr = nullptr;
    if (!r.take(key_len, key_ptr) || !r.take(val_len, val_ptr)) {
      error = "truncated snapshot record " + std::to_string(i) + ": " + path;
      return false;
    }
    SnapshotEntry e;
    e.key.assign(key_ptr, key_len);
    e.value.assign(val_ptr, val_len);
    std::int64_t ttl = 0;
    std::memcpy(&ttl, &ttl_bits, sizeof(ttl));
    e.ttl_remaining_ms = ttl < -1 ? -1 : ttl;
    entries.push_back(std::move(e));
  }
  if (r.pos != buf.size()) {
    error = "trailing bytes after snapshot records: " + path;
    return false;
  }

  cache.import_entries(entries);
  return true;
}

}  // namespace cacheforge
