// The opaque `SedsRouter` handle of the C ABI (upstream src/c_api/types.rs:
// `pub struct SedsRouter { inner: Arc<Router> }`), defined with the other
// shared C API types in src/c_api.hpp. `seds_router_new*` allocate it with
// `new` and `seds_router_free` deletes it; the router itself is shared, as
// upstream's `Arc<Router>`.
#pragma once

#include "../c_api.hpp"
