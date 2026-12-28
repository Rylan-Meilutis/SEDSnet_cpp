// Port of src/c_api.rs (module glue only upstream): ABI layout checks for
// the structs the C API shares with the library's own types. The helpers
// of src/c_api/{types,util,runtime,identity,json}.rs live in the matching
// src/c_api/*.cpp files and are declared in c_api.hpp.
#include "c_api.hpp"

#include <cstddef>

static_assert(sizeof(SedsReliablePendingRow) == sizeof(sedsnet::diagnostics::ReliablePendingRow),
              "SedsReliablePendingRow is diagnostics::ReliablePendingRow (#[repr(C)] upstream)");
static_assert(alignof(SedsReliablePendingRow) == alignof(sedsnet::diagnostics::ReliablePendingRow));
static_assert(offsetof(SedsReliablePendingRow, packet_id) == offsetof(sedsnet::diagnostics::ReliablePendingRow, packet_id));
static_assert(offsetof(SedsReliablePendingRow, last_send_ms) ==
              offsetof(sedsnet::diagnostics::ReliablePendingRow, last_send_ms));
static_assert(offsetof(SedsReliablePendingRow, data_type) == offsetof(sedsnet::diagnostics::ReliablePendingRow, data_type));
static_assert(offsetof(SedsReliablePendingRow, pending_count) ==
              offsetof(sedsnet::diagnostics::ReliablePendingRow, pending_count));
static_assert(offsetof(SedsReliablePendingRow, retries) == offsetof(sedsnet::diagnostics::ReliablePendingRow, retries));
static_assert(offsetof(SedsReliablePendingRow, flags) == offsetof(sedsnet::diagnostics::ReliablePendingRow, flags));
static_assert(offsetof(SedsReliablePendingRow, pending_owners) ==
              offsetof(sedsnet::diagnostics::ReliablePendingRow, pending_owners));
