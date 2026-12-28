// The opaque `SedsRouter` handle of the C ABI (upstream src/c_api/types.rs:
// `pub struct SedsRouter { inner: Arc<Router> }`).
//
// TODO(capi-merge): types.rs belongs to the shared C API helpers
// (src/c_api.hpp / src/c_api/types.*); move this definition there and make
// this header include it.
#pragma once

#include <memory>

#include "sedsnet.h"
#include "../router.hpp"

/// Opaque router handle exposed to C. `seds_router_new*` allocate it with
/// `new` and `seds_router_free` deletes it; the router itself is shared, as
/// upstream's `Arc<Router>`.
struct SedsRouter {
    std::shared_ptr<sedsnet::router::Router> inner;
};
