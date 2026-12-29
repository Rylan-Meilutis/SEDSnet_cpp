# Embedded compile-time schema catalog (port of upstream build.rs
# `generate_embedded_schema`).
#
# Embedded builds (SEDSNET_EMBEDDED_BUILD=ON, no `std`) have no runtime JSON
# seeding: their application schema is compiled into flash. Upstream's
# build.rs reads SEDSNET_EMBEDDED_SCHEMA_PATH (environment) or the crate-root
# telemetry_config.json and writes EMBEDDED_SCHEMA_ENDPOINTS / _TYPES; here
# scripts/gen_embedded_schema.py writes the same tables as a C++ header that
# src/config/embedded_register.cpp includes through
# SEDSNET_EMBEDDED_SCHEMA_HEADER.
#
# Schema selection (first match wins):
#   1. SEDSNET_EMBEDDED_SCHEMA_PATH cache variable, else the environment
#      variable of that name (as build.rs reads it);
#   2. SEDSNET_SCHEMA_PATH (port convenience: upstream's CMake only forwards
#      it to the std runtime seeding);
#   3. telemetry_config.json in this source directory, if it exists;
#   4. none: the catalog is empty, as upstream without a schema file.
# Hosted builds are unaffected: they keep runtime seeding.
#
# Included at the end of the top-level CMakeLists.txt, after the sedsnet,
# sedsnet_testhooks and sedsnet_unit_tests targets exist.

set(SEDSNET_EMBEDDED_SCHEMA_PATH "" CACHE STRING
  "Embedded builds: telemetry schema JSON compiled into the flash catalog (empty = SEDSNET_SCHEMA_PATH, then ./telemetry_config.json)")

if(NOT SEDSNET_EMBEDDED_BUILD)
  return()
endif()

set(_seds_emb_schema "")
if(NOT SEDSNET_EMBEDDED_SCHEMA_PATH STREQUAL "")
  set(_seds_emb_schema "${SEDSNET_EMBEDDED_SCHEMA_PATH}")
  set(_seds_emb_source "SEDSNET_EMBEDDED_SCHEMA_PATH")
elseif(DEFINED ENV{SEDSNET_EMBEDDED_SCHEMA_PATH} AND NOT "$ENV{SEDSNET_EMBEDDED_SCHEMA_PATH}" STREQUAL "")
  set(_seds_emb_schema "$ENV{SEDSNET_EMBEDDED_SCHEMA_PATH}")
  set(_seds_emb_source "environment SEDSNET_EMBEDDED_SCHEMA_PATH")
elseif(NOT SEDSNET_SCHEMA_PATH STREQUAL "")
  set(_seds_emb_schema "${SEDSNET_SCHEMA_PATH}")
  set(_seds_emb_source "SEDSNET_SCHEMA_PATH")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/telemetry_config.json")
  set(_seds_emb_schema "${CMAKE_CURRENT_SOURCE_DIR}/telemetry_config.json")
  set(_seds_emb_source "telemetry_config.json")
endif()

if(NOT _seds_emb_schema STREQUAL "")
  get_filename_component(_seds_emb_schema "${_seds_emb_schema}" ABSOLUTE)
endif()

# build.rs treats a path that is not a file as "no schema" (empty catalog).
if(_seds_emb_schema STREQUAL "" OR NOT EXISTS "${_seds_emb_schema}" OR IS_DIRECTORY "${_seds_emb_schema}")
  if(NOT _seds_emb_schema STREQUAL "")
    message(STATUS "sedsnet: embedded schema ${_seds_emb_schema} (${_seds_emb_source}) is not a file; catalog is empty")
  else()
    message(STATUS "sedsnet: no embedded schema; catalog is empty")
  endif()
  return()
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(_seds_emb_script "${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_embedded_schema.py")
set(SEDSNET_EMBEDDED_SCHEMA_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/sedsnet_embedded_schema.hpp")
message(STATUS "sedsnet: embedded schema catalog from ${_seds_emb_schema} (${_seds_emb_source})")

add_custom_command(
  OUTPUT "${SEDSNET_EMBEDDED_SCHEMA_HEADER}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
  COMMAND "${Python3_EXECUTABLE}" "${_seds_emb_script}" "${_seds_emb_schema}" "${SEDSNET_EMBEDDED_SCHEMA_HEADER}"
  DEPENDS "${_seds_emb_schema}" "${_seds_emb_script}"
  COMMENT "Generating embedded schema catalog from ${_seds_emb_schema}"
  VERBATIM)
add_custom_target(sedsnet_embedded_schema DEPENDS "${SEDSNET_EMBEDDED_SCHEMA_HEADER}")

foreach(_seds_target sedsnet sedsnet_testhooks sedsnet_unit_tests)
  if(TARGET ${_seds_target})
    add_dependencies(${_seds_target} sedsnet_embedded_schema)
    target_compile_definitions(${_seds_target} PRIVATE
      SEDSNET_EMBEDDED_SCHEMA_HEADER="${SEDSNET_EMBEDDED_SCHEMA_HEADER}")
  endif()
endforeach()
if(TARGET sedsnet_unit_tests)
  # tests/unit/embedded_schema_catalog_test.cpp compares the catalog with the
  # runtime parser's reading of the same file.
  target_compile_definitions(sedsnet_unit_tests PRIVATE SEDSNET_EMBEDDED_SCHEMA_JSON="${_seds_emb_schema}")
endif()
