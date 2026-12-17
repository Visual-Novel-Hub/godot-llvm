#pragma once

#include <cstdint>

namespace shader_worker {
// A local socket connects binaries built for the same host architecture.
constexpr uint32_t version = 1;
constexpr uint32_t max_payload = 64 * 1024 * 1024;
constexpr uint32_t max_flags = 64 * 1024;
} // namespace shader_worker
