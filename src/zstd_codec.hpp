// Port of src/zstd_codec.rs: the one place SEDSnet calls zstd (system
// libzstd here). The static-context workspace is built with
// SEDSNET_FEATURE_ZSTD_WORKSPACE.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "error.hpp"

namespace sedsnet::zstd_codec {

/// `compress`: `nullopt` when zstd fails, the output does not fit, or this
/// node has no encoder.
std::optional<size_t> compress(std::span<const uint8_t> input, std::span<uint8_t> out, int level);
/// `decompress`: `nullopt` on any error or when this node has no decoder.
std::optional<size_t> decompress(std::span<const uint8_t> input, std::span<uint8_t> out);
/// `zstd_encode_capable`.
bool zstd_encode_capable();

#if SEDSNET_FEATURE_ZSTD_WORKSPACE
/// `ZstdWorkspaceConfig`.
struct ZstdWorkspaceConfig {
    bool decode = true;
    bool encode = false;
    uint32_t window_log = 11;
    uint32_t hash_log = 0;
    int32_t level = 1;
    friend bool operator==(const ZstdWorkspaceConfig&, const ZstdWorkspaceConfig&) = default;
};

/// `ZstdWorkspaceSizes`.
struct ZstdWorkspaceSizes {
    size_t decoder_bytes = 0;
    size_t encoder_bytes = 0;
    size_t total() const { return decoder_bytes + encoder_bytes; }
    friend bool operator==(const ZstdWorkspaceSizes&, const ZstdWorkspaceSizes&) = default;
};

Result<ZstdWorkspaceSizes> zstd_workspace_sizes(const ZstdWorkspaceConfig& cfg);
Result<ZstdWorkspaceSizes> init_zstd_workspace(const ZstdWorkspaceConfig& cfg);
void release_zstd_workspace();
ZstdWorkspaceSizes zstd_workspace_reserved();
#endif

}  // namespace sedsnet::zstd_codec
