// PARTIAL PORT: src/routing_config.rs — see routing_config.hpp.
#include "routing_config.hpp"

#include <atomic>

namespace sedsnet::routing_config {

#if SEDSNET_FEATURE_HONEST_CODEC_CAPS
namespace {
std::atomic<bool> ZSTD_DECODE_CAPABLE{
#if SEDSNET_FEATURE_STD
    true
#else
    false
#endif
};
}  // namespace

void set_zstd_decode_capable(bool capable) { ZSTD_DECODE_CAPABLE.store(capable, std::memory_order_relaxed); }
bool zstd_decode_capable() { return ZSTD_DECODE_CAPABLE.load(std::memory_order_relaxed); }
#endif

}  // namespace sedsnet::routing_config
