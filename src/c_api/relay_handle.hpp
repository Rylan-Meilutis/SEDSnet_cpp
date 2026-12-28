// The opaque `SedsRelay` handle of the C ABI (upstream src/c_api/types.rs:
// `pub struct SedsRelay { inner: Arc<Relay> }`).
//
// TODO(capi-merge): types.rs belongs to the shared C API helpers
// (src/c_api.hpp / src/c_api/types.*); move this definition there and make
// this header include it.
#pragma once

#include <memory>

#include "sedsnet.h"
#include "../relay.hpp"

/// Opaque relay handle exposed to C. `seds_relay_new*` allocate it with
/// `new` and `seds_relay_free` deletes it. `Relay` is built in place and is
/// not movable, so the handle holds it through a shared pointer, as
/// upstream's `Arc<Relay>`.
struct SedsRelay {
    std::shared_ptr<sedsnet::relay::Relay> inner;
};
