// The opaque `SedsRelay` handle of the C ABI (upstream src/c_api/types.rs:
// `pub struct SedsRelay { inner: Arc<Relay> }`) is defined once, in
// src/c_api.hpp, next to the other handle types.
#pragma once

#include "../c_api.hpp"
