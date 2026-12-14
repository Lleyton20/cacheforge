#include "cacheforge/protocol.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <vector>

namespace cacheforge {
namespace {

std::string upper(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return std::toupper(c); });
  return s;
}

Command invalid(const std::string& msg) {
  Command c;
  c.type = CommandType::Invalid;
  c.error = msg;
  return c;
}

// Strict positive-integer parse: digits only, no sign, bounded.
bool parse_ttl_seconds(const std::string& s, std::int64_t& out) {
  if (s.empty() || s.size() > 10) return false;
  std::int64_t v = 0;
  for (char ch : s) {
    if (ch < '0' || ch > '9') return false;
    v = v * 10 + (ch - '0');
  }
  if (v <= 0 || v > 1'000'000'000) return false;
  out = v;
  return true;
}

}  // namespace

Command parse_command(const std::string& line) {
  std::istringstream iss(line);
  std::vector<std::string> tok;
  std::string t;
  while (iss >> t) tok.push_back(t);
  if (tok.empty()) {
    Command c;
    c.type = CommandType::Empty;
    return c;
  }

  const std::string verb = upper(tok[0]);
  Command c;
  if (verb == "PING" && tok.size() == 1) {
    c.type = CommandType::Ping;
  } else if (verb == "STATS" && tok.size() == 1) {
    c.type = CommandType::Stats;
  } else if (verb == "QUIT" && tok.size() == 1) {
    c.type = CommandType::Quit;
  } else if (verb == "GET" && tok.size() == 2) {
    c.type = CommandType::Get;
    c.key = tok[1];
  } else if (verb == "DEL" && tok.size() == 2) {
    c.type = CommandType::Del;
    c.key = tok[1];
  } else if (verb == "SET" && tok.size() == 3) {
    c.type = CommandType::Set;
    c.key = tok[1];
    c.value = tok[2];
  } else if (verb == "SET" && tok.size() == 5 && upper(tok[3]) == "TTL") {
    std::int64_t ttl = 0;
    if (!parse_ttl_seconds(tok[4], ttl)) {
      return invalid("TTL must be a positive integer number of seconds");
    }
    c.type = CommandType::Set;
    c.key = tok[1];
    c.value = tok[2];
    c.ttl_seconds = ttl;
  } else if (verb == "GET" || verb == "DEL" || verb == "SET" ||
             verb == "PING" || verb == "STATS" || verb == "QUIT") {
    return invalid("wrong number of arguments for " + verb);
  } else {
    return invalid("unknown command: " + tok[0]);
  }
  return c;
}

std::string execute_command(Cache& cache, const Command& cmd) {
  switch (cmd.type) {
    case CommandType::Empty:
      return "";
    case CommandType::Invalid:
      return "ERROR " + cmd.error;
    case CommandType::Ping:
      return "PONG";
    case CommandType::Quit:
      return "BYE";
    case CommandType::Get: {
      std::string value;
      if (cache.get(cmd.key, value)) return "VALUE " + value;
      return "NOT_FOUND";
    }
    case CommandType::Set: {
      std::optional<std::int64_t> ttl_ms;
      if (cmd.ttl_seconds.has_value()) ttl_ms = *cmd.ttl_seconds * 1000;
      cache.set(cmd.key, cmd.value, ttl_ms);
      return "OK";
    }
    case CommandType::Del:
      return cache.erase(cmd.key) ? "DELETED 1" : "DELETED 0";
    case CommandType::Stats: {
      const Stats st = cache.stats();
      std::ostringstream oss;
      oss << "STATS hits=" << st.hits << " misses=" << st.misses
          << " evictions=" << st.evictions
          << " expirations=" << st.expirations << " size=" << st.size
          << " capacity=" << st.capacity;
      return oss.str();
    }
  }
  return "ERROR internal";
}

}  // namespace cacheforge
