#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace cacheforge {

// Runs the TCP server (blocking) bound to 127.0.0.1:`port` with a cache of
// `capacity` entries. Thread-per-connection; a background thread sweeps
// expired entries once a second. Returns non-zero and sets `error` if the
// socket cannot be set up. There is no auth or TLS: localhost only by
// design (see README limitations).
int run_server(std::uint16_t port, std::size_t capacity, std::string& error);

}  // namespace cacheforge
