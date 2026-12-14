#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "cacheforge/cache.hpp"

namespace cacheforge {

// Line-based text protocol (one command per line, verbs case-insensitive,
// keys/values are single whitespace-free tokens):
//
//   PING                      -> PONG
//   SET <key> <value>         -> OK
//   SET <key> <value> TTL <seconds> -> OK
//   GET <key>                 -> VALUE <value> | NOT_FOUND
//   DEL <key>                 -> DELETED 1 | DELETED 0
//   STATS                     -> STATS hits=N misses=N evictions=N
//                                expirations=N size=N capacity=N
//   QUIT                      -> BYE
//   anything else             -> ERROR <message>

enum class CommandType { Ping, Get, Set, Del, Stats, Quit, Empty, Invalid };

struct Command {
  CommandType type = CommandType::Invalid;
  std::string key;
  std::string value;
  std::optional<std::int64_t> ttl_seconds;
  std::string error;  // set when type == Invalid
};

Command parse_command(const std::string& line);

// Executes a parsed command against the cache and returns the response line
// (without trailing newline). Empty commands return an empty string.
std::string execute_command(Cache& cache, const Command& cmd);

}  // namespace cacheforge
