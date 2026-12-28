// Member-template bodies of src/router/ingress.rs (`Router::decode_required_schema`),
// included at the end of router.hpp so every caller sees them.
#pragma once

namespace sedsnet::router {

template <class T>
Result<T> Router::decode_required_schema(DynFnMut<Result<T>()> decode) const {
    for (;;) {
        Result<T> result = decode();
        if (result.is_err() && result.error().is(TelemetryError::Kind::Io, "memory pressure")) {
            if (!this->state.lock()->reclaim_codec_metadata()) {
                return result;
            }
            continue;
        }
        return result;
    }
}

}  // namespace sedsnet::router
