## Upstream Python tests

Upstream's `tests/*.py` mostly test the Python bindings, the build and
release tooling, or source-tree conventions; none of those exist in this
port. Library behaviour they reach through the bindings is covered by the
Rust and C API tests above.

| upstream file (tests) | C++ port |
| --- | --- |
| `test_c_identity_abi.py` (1) | `tests/abi/identity_abi.c` (ctest `IdentityAbi.RegistryIdsRemainU32WithShortEnums_{normal,short}`) |
| `test_cross_binding_vectors.py` (1) | not ported: the Python leg of the cross-binding vectors; the Rust leg (`tests/cross_binding_vectors.rs`) and the C leg (`c-system-test/src/cross_binding_test.c`, run unmodified against this library) check the same fixture file |
| `test_payload_codec_process.py` (1), `test_runtime_schema_process.py` (1) | not ported: they build and run the Rust integration tests `payload_codec_process` / `runtime_schema_process` with cargo; those tests are ported (see `tests/payload_codec_process.rs` and `tests/runtime_schema_process.rs` above) |
| `test_fec.py` (7), `test_python_crypto_api.py` (6), `test_python_current_api.py` (5), `test_python_parity_api.py` (6), `test_python_topology_export.py` (4), `test_python_callback_reentry.py` (1), `test_python_system_suite.py` (1), `test_binding_parity.py` (3) | not ported: Python binding API (the same library paths are exercised through the C API tests in `tests/capi/`) |
| `test_router_api_parity.py` (2) | not ported: greps upstream's Rust, Python and C-wrapper sources for removed router modes; the port ships upstream's `sedsnet.h` unmodified |
| `test_build_cli.py` (19), `test_cargo_output_directory.py` (2), `test_cmake_inputs.py` (4), `test_embedded_path_remaps.py` (7), `test_windows_docker_linker.py` (2), `test_python_campaign_loader.py` (9) | not ported: upstream's cargo/CMake build tooling |
| `test_ci_publish_guards.py` (4), `test_ci_release_contracts.py` (8), `test_publish_crates.py` (4), `test_publisher_token_handling.py` (1), `test_publisher_verification.py` (13), `test_release_credential_store.py` (20), `test_release_redaction.py` (9) | not ported: upstream's CI and release tooling |
| `test_perf_smoke.py` (10) | not ported: gate logic of upstream's performance smoke script |
| `test_schema_identity.py` (3), `test_telemetry_config_editor.py` (6) | not ported: upstream's Python schema-identity mirror and config editor tools |
| `test_script_layout.py` (4), `test_source_file_size.py` (2) | not ported: upstream source-tree conventions |
