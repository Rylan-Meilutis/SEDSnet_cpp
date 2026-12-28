# Live Rust <-> C++ interoperability harness (see README.md here).
#
# Builds node.c against the C++ port (target `sedsnet`) and registers the
# ctest `sedsnet_rust_interop`, which builds the upstream Rust library with
# Cargo and runs every scenario with C++ / mixed nodes plus the byte-equality
# check against all-Rust runs.

if(NOT SEDSNET_SOURCES)
  message(STATUS "sedsnet interop: the C++ library has no sources yet; skipping")
  return()
endif()

add_executable(sedsnet_interop_node node.c)
target_link_libraries(sedsnet_interop_node PRIVATE sedsnet)
set_target_properties(sedsnet_interop_node PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
  LINKER_LANGUAGE CXX)

find_package(Python3 COMPONENTS Interpreter)
find_program(SEDSNET_CARGO cargo)
if(NOT Python3_Interpreter_FOUND OR NOT SEDSNET_CARGO)
  message(STATUS "sedsnet interop: python3 or cargo not found; the interop ctest is not registered")
  return()
endif()

set(SEDSNET_UPSTREAM_SOURCE "/Users/rylan/Documents/GitKraken/SEDS/SEDSnet" CACHE PATH
  "Upstream SEDSnet git checkout used by the Rust interop test (read-only)")

set(_interop_nodes --node "cpp:default=$<TARGET_FILE:sedsnet_interop_node>")
if(SEDSNET_BATCH_DELTA OR SEDSNET_BATCH_ZSTD)
  list(APPEND _interop_nodes --node "cpp:batch=$<TARGET_FILE:sedsnet_interop_node>")
endif()

add_test(NAME sedsnet_rust_interop
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/interop.py"
          --matrix --no-cpp-build ${_interop_nodes}
          --upstream "${SEDSNET_UPSTREAM_SOURCE}"
          --work-dir "${CMAKE_CURRENT_BINARY_DIR}/work")
set_tests_properties(sedsnet_rust_interop PROPERTIES TIMEOUT 1800 LABELS "interop")
