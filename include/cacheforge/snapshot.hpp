#pragma once

#include <string>

#include "cacheforge/cache.hpp"

namespace cacheforge {

// Snapshot file format (version 1), all integers little-endian:
//
//   offset  size  field
//   0       8     magic: ASCII "CFORGE01"
//   8       4     format version (uint32, currently 1)
//   12      8     entry count (uint64)
//   then, per entry:
//           4     key length   (uint32)
//           4     value length (uint32)
//           8     ttl_remaining_ms (int64, -1 = no expiry)
//           n     key bytes
//           m     value bytes
//
// Length-prefixed records mean keys/values may contain spaces or arbitrary
// bytes. This is a point-in-time snapshot, not a write-ahead log: writes
// after the snapshot are lost on crash (see README limitations).

// Writes all live entries to `path`. Returns false and sets `error` on
// failure (unwritable path, short write, ...).
bool save_snapshot(Cache& cache, const std::string& path, std::string& error);

// Replaces the cache contents with the snapshot at `path`. The file is fully
// validated before anything is imported, so a corrupt or truncated file
// leaves the existing cache untouched. Returns false and sets `error`.
bool load_snapshot(Cache& cache, const std::string& path, std::string& error);

}  // namespace cacheforge
