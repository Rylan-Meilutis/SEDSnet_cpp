cmake_minimum_required(VERSION 3.22)
project(sedsnet_cpp VERSION 11.0.0 LANGUAGES C CXX)

# C++ port of SEDSnet (Rust crate `sedsnet`). The C ABI in C-Headers/sedsnet.h is
# the upstream header, byte for byte, and the wire format matches the upstream
# release named below. Option, target and variable names mirror the upstream
# CMakeLists.txt so this tree is a drop-in replacement for it.
set(SEDSNET_UPSTREAM_VERSION "11.0.0")
set(SEDSNET_UPSTREAM_COMMIT "6b8f12a")
set(SEDSNET_CPP_VERSION "${PROJECT_VERSION}" CACHE STRING "SEDSnet C++ port version")

if(NOT CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 20)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_C_STANDARD)
  set(CMAKE_C_STANDARD 11)
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(_SEDSNET_TOP_LEVEL ON)
else()
  set(_SEDSNET_TOP_LEVEL OFF)
endif()
set(_SEDSNET_TESTS_DEFAULT ${_SEDSNET_TOP_LEVEL})
if(CMAKE_CROSSCOMPILING)
  # Cross builds (for example cmake/arm-none-eabi-cortex-m4f.cmake) build the
  # library only: the test programs need a host to run on.
  set(_SEDSNET_TESTS_DEFAULT OFF)
endif()
option(SEDSNET_ENABLE_TESTS "Build SEDSnet C++ tests" ${_SEDSNET_TESTS_DEFAULT})

# ------------------------------------------------------------------
# Options shared with the upstream CMakeLists.txt
# ------------------------------------------------------------------
set(SEDSNET_DIR "${CMAKE_CURRENT_LIST_DIR}/" CACHE PATH "Path to the sedsnet root")
set(SEDSNET_CRATE_TYPE "" CACHE STRING "Accepted for upstream compatibility (the C++ port always builds a static library)")
set(SEDSNET_DEVICE_IDENTIFIER "" CACHE STRING "Override DEVICE_IDENTIFIER (empty = default)")
set(SEDSNET_MAX_STACK_PAYLOAD "" CACHE STRING "Override MAX_STACK_PAYLOAD (empty = default)")
set(SEDSNET_MAX_QUEUE_BUDGET "" CACHE STRING "Override MAX_QUEUE_BUDGET in bytes (empty = default)")
set(SEDSNET_MAX_QUEUE_SIZE "" CACHE STRING "Legacy alias for SEDSNET_MAX_QUEUE_BUDGET")
set(SEDSNET_MAX_RECENT_RX_IDS "" CACHE STRING "Override MAX_RECENT_RX_IDS (empty = default)")
set(SEDSNET_SCHEMA_PATH "" CACHE STRING "Telemetry schema JSON seeded at startup (empty = none)")
set(SEDSNET_IPC_SCHEMA_PATH "" CACHE STRING "IPC/link-local overlay schema JSON seeded at startup (empty = none)")
option(SEDSNET_EMBEDDED_BUILD "Build sedsnet for embedded" OFF)
option(SEDSNET_PREFER_DYNAMIC "Accepted for upstream compatibility" ON)
option(SEDSNET_FORCE_RELEASE "Build sedsnet optimized even when the parent build is Debug" OFF)
option(SEDSNET_ENABLE_C_WRAPPER "Build the optional native C wrapper target sedsnet::c_wrapper" OFF)
option(SEDSNET_ENABLE_CPP_WRAPPER "Expose the optional header-only C++ convenience target sedsnet::cpp_wrapper" OFF)
option(SEDSNET_ENABLE_EXAMPLES "Build the C++ port's example programs" OFF)
option(SEDSNET_INGRESS_TARGET_FILTER "Avoid owning overheard frames addressed only behind ingress" OFF)
option(SEDSNET_LATEST_VALUE_EGRESS "Build opt-in canonical latest-value egress APIs" OFF)
option(SEDSNET_COMPACT_BUNDLE "Build negotiated compact-bundle radio framing" OFF)
option(SEDSNET_BATCH_DELTA "Router-owned delta batching per side (lz-lite outer codec)" OFF)
option(SEDSNET_BATCH_ZSTD "Delta batching with the zstd outer codec too (implies SEDSNET_BATCH_DELTA)" OFF)
option(SEDSNET_ZSTD_WORKSPACE "zstd contexts from SEDSnet's allocator, sized by seds_init_zstd_workspace" OFF)
option(SEDSNET_FEC "Embedded: build packet FEC (host builds always have it)" OFF)
option(SEDSNET_FEC_XOR "Build packet FEC limited to one XOR repair per block" OFF)
option(SEDSNET_FEC_DECODE_XOR "Embedded: receive-only packet FEC" OFF)
option(SEDSNET_FAIR_ADMISSION "Reclaim competing bulk traffic on embedded memory refusal" OFF)
option(SEDSNET_COMPACT_PACKET_STORE "Enable private compactable packet arena" OFF)
option(SEDSNET_COMPACT_PACKET_COMPRESSION "Enable indexed Zstd arena buffers" OFF)
option(SEDSNET_PATH_ESTIMATION "Embedded opt-in: measured path estimation (implied by host builds)" OFF)
option(SEDSNET_ZSTD_LEAN "Opt-in: omit zstd long-distance matching and target-block-size code SEDSnet never uses (frames unchanged)" OFF)
option(SEDSNET_ZSTD_LTO "Opt-in (embedded GCC): build zstd as fat LTO objects for an -flto firmware link" OFF)
option(SEDSNET_EMBEDDED_BUILD_STD "Accepted for upstream compatibility" OFF)

if(NOT SEDSNET_EMBEDDED_BUILD)
  if(CMAKE_C_COMPILER MATCHES "arm-none-eabi"
     OR CMAKE_TOOLCHAIN_FILE MATCHES "stm32"
     OR CMAKE_TOOLCHAIN_FILE MATCHES "gcc-arm-none-eabi"
     OR DEFINED ENV{STM32CUBEIDE_DIR})
    set(SEDSNET_EMBEDDED_BUILD ON CACHE BOOL "Build sedsnet for embedded" FORCE)
  endif()
endif()

# Upstream's `cfg(all(not(feature = "std"), target_os = "none"))` build: an
# embedded build for a bare-metal target (CMAKE_SYSTEM_NAME Generic, as
# bare-metal toolchain files set it).
set(_SEDSNET_BARE_METAL OFF)
if(SEDSNET_EMBEDDED_BUILD AND CMAKE_SYSTEM_NAME STREQUAL "Generic")
  set(_SEDSNET_BARE_METAL ON)
endif()
# Position-independent code only where a shared object may link the library:
# on bare metal it costs GOT loads in every function (several percent of
# flash) and buys nothing, as upstream's thumbv7em staticlib is not PIC.
set(_SEDSNET_PIC ON)
if(CMAKE_SYSTEM_NAME STREQUAL "Generic")
  set(_SEDSNET_PIC OFF)
endif()
# Upstream's bare-metal build routes every allocation through the
# application's telemetryMalloc / telemetryFree (src/embedded_alloc.rs). The
# C++ equivalent replaces the global operator new / delete, which applies to
# the whole program the library is linked into, not only to SEDSnet.
option(SEDSNET_EMBEDDED_ALLOCATOR
  "Replace global operator new/delete with telemetryMalloc/telemetryFree (process-wide; default ON for bare-metal embedded builds)"
  ${_SEDSNET_BARE_METAL})

# Whole-library link-time optimisation for bare-metal GCC builds, the
# counterpart of upstream's release-embedded `lto = "fat"`: the sources are
# compiled to GCC IR, then a post-build step runs LTO over the whole archive
# as one relocatable link (`-r -flinker-output=nolto-rel`) and replaces the
# archive's members with that single machine-code object. The firmware link
# needs no -flto and no matching GCC, and --gc-sections still drops unused
# functions (the object keeps one section per function). -fwhole-program
# makes everything but the SEDSNET_EXPORT symbols (the C ABI and the global
# operator new/delete) local, so single-use helpers inline and the rest can
# be dropped, as in a Rust staticlib. The vendored zstd takes part too (as
# IR, still compiled with its own size flags): its internal symbols become
# local, unused paths and the per-file copies of its constant tables go, and
# nothing in the firmware can clash with it.
set(_SEDSNET_LTO_DEFAULT OFF)
if(_SEDSNET_BARE_METAL AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
  set(_SEDSNET_LTO_DEFAULT ON)
endif()
option(SEDSNET_EMBEDDED_LTO
  "Bare-metal GCC: prelink the library with whole-archive LTO into one object (smaller flash)"
  ${_SEDSNET_LTO_DEFAULT})
if(SEDSNET_MAX_QUEUE_BUDGET STREQUAL "" AND NOT SEDSNET_MAX_QUEUE_SIZE STREQUAL "")
  set(SEDSNET_MAX_QUEUE_BUDGET "${SEDSNET_MAX_QUEUE_SIZE}")
endif()

# ------------------------------------------------------------------
# Cargo feature set -> SEDSNET_FEATURE_* macros (private to the library)
#   host:     default = std, timesync, compact-bundle, fec (+ path-estimation)
#   embedded: embedded = timesync, plus the opt-in options
# ------------------------------------------------------------------
set(_SEDSNET_FEATURES "")
macro(_sedsnet_feature name)
  list(APPEND _SEDSNET_FEATURES "SEDSNET_FEATURE_${name}=1")
endmacro()
_sedsnet_feature(TIMESYNC)
if(NOT SEDSNET_EMBEDDED_BUILD)
  _sedsnet_feature(STD)
  _sedsnet_feature(COMPACT_BUNDLE)
  _sedsnet_feature(FEC)
  _sedsnet_feature(PATH_ESTIMATION)
else()
  _sedsnet_feature(EMBEDDED)
endif()
if(SEDSNET_COMPACT_BUNDLE)
  _sedsnet_feature(COMPACT_BUNDLE)
endif()
if(SEDSNET_BATCH_ZSTD)
  _sedsnet_feature(BATCH_ZSTD)
  set(SEDSNET_BATCH_DELTA ON)
endif()
if(SEDSNET_BATCH_DELTA)
  _sedsnet_feature(BATCH_DELTA)
  _sedsnet_feature(HONEST_CODEC_CAPS)
  _sedsnet_feature(COMPACT_BUNDLE)
endif()
if(SEDSNET_ZSTD_WORKSPACE)
  _sedsnet_feature(ZSTD_WORKSPACE)
  _sedsnet_feature(HONEST_CODEC_CAPS)
endif()
if(SEDSNET_FEC_XOR)
  _sedsnet_feature(FEC_XOR)
  _sedsnet_feature(FEC)
elseif(SEDSNET_FEC)
  _sedsnet_feature(FEC)
elseif(SEDSNET_FEC_DECODE_XOR)
  _sedsnet_feature(FEC_DECODE_XOR)
endif()
if(SEDSNET_FAIR_ADMISSION)
  _sedsnet_feature(FAIR_ADMISSION)
endif()
if(SEDSNET_COMPACT_PACKET_COMPRESSION)
  _sedsnet_feature(COMPACT_PACKET_COMPRESSION)
  _sedsnet_feature(COMPACT_PACKET_STORE)
elseif(SEDSNET_COMPACT_PACKET_STORE)
  _sedsnet_feature(COMPACT_PACKET_STORE)
endif()
if(SEDSNET_INGRESS_TARGET_FILTER)
  _sedsnet_feature(INGRESS_TARGET_FILTER)
endif()
if(SEDSNET_LATEST_VALUE_EGRESS)
  _sedsnet_feature(LATEST_VALUE_EGRESS)
endif()
if(SEDSNET_PATH_ESTIMATION)
  _sedsnet_feature(PATH_ESTIMATION)
endif()
if(SEDSNET_ZSTD_LEAN)
  _sedsnet_feature(ZSTD_LEAN)
endif()
if(SEDSNET_EMBEDDED_ALLOCATOR)
  list(APPEND _SEDSNET_FEATURES "SEDSNET_EMBEDDED_ALLOCATOR=1")
endif()
list(REMOVE_DUPLICATES _SEDSNET_FEATURES)

# ------------------------------------------------------------------
# Library
# ------------------------------------------------------------------
# zstd: upstream builds zstd from source (zstd-sys 2.2, zstd 1.6.0) into its
# static library, so the port builds the same vendored release into
# libsedsnet.a with the same flags. A system zstd can be used instead with
# SEDSNET_SYSTEM_ZSTD=ON.
option(SEDSNET_SYSTEM_ZSTD "Link a system zstd instead of the vendored zstd 1.6.0" OFF)
set(_SEDSNET_ZSTD_LINK "")
set(_SEDSNET_ZSTD_OBJECTS "")
if(SEDSNET_SYSTEM_ZSTD)
  find_path(ZSTD_INCLUDE_DIR zstd.h HINTS /opt/homebrew/include /usr/local/include /usr/include)
  find_library(ZSTD_LIBRARY NAMES zstd libzstd HINTS /opt/homebrew/lib /usr/local/lib /usr/lib)
  if(NOT ZSTD_INCLUDE_DIR OR NOT ZSTD_LIBRARY)
    message(FATAL_ERROR "SEDSNET_SYSTEM_ZSTD=ON but zstd (headers and library) was not found")
  endif()
  set(_SEDSNET_ZSTD_LINK "${ZSTD_LIBRARY}")
else()
  set(ZSTD_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib")
  file(GLOB _SEDSNET_ZSTD_SOURCES CONFIGURE_DEPENDS
    "${ZSTD_INCLUDE_DIR}/common/*.c"
    "${ZSTD_INCLUDE_DIR}/compress/*.c"
    "${ZSTD_INCLUDE_DIR}/decompress/*.c")
  if(SEDSNET_ZSTD_LEAN)
    # src/zstd_lean.c defines the entry points these two objects provide
    # (upstream src/zstd_lean.rs), so they are left out of the library.
    list(FILTER _SEDSNET_ZSTD_SOURCES EXCLUDE REGEX "/compress/(zstd_ldm|zstd_compress_superblock)\\.c$")
    list(APPEND _SEDSNET_ZSTD_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/zstd_lean.c")
  endif()
  add_library(sedsnet_zstd OBJECT ${_SEDSNET_ZSTD_SOURCES})
  target_include_directories(sedsnet_zstd PRIVATE "${ZSTD_INCLUDE_DIR}")
  # As zstd-sys builds it: no legacy formats and no multithreading.
  # The x86-64 decoder assembly only changes speed, never output, so it is off.
  target_compile_definitions(sedsnet_zstd PRIVATE
    ZSTD_LEGACY_SUPPORT=0 ZSTD_DISABLE_ASM=1)
  set_target_properties(sedsnet_zstd PROPERTIES POSITION_INDEPENDENT_CODE ${_SEDSNET_PIC} C_VISIBILITY_PRESET hidden)
  # zstd-sys 2.2 `stack_probe_flags`: probe large stack frames so they cannot
  # step over a thread's guard page. Not on Windows (always probed), Apple
  # or wasm; GCC on aarch64 also gets the 4 KiB guard size. Each flag is used
  # only if the compiler accepts it, and the second only with the first.
  if(NOT WIN32 AND NOT APPLE AND NOT EMSCRIPTEN AND NOT MSVC)
    include(CheckCCompilerFlag)
    check_c_compiler_flag(-fstack-clash-protection SEDSNET_HAVE_STACK_CLASH_PROTECTION)
    if(SEDSNET_HAVE_STACK_CLASH_PROTECTION)
      target_compile_options(sedsnet_zstd PRIVATE -fstack-clash-protection)
      if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        check_c_compiler_flag(--param=stack-clash-protection-guard-size=12 SEDSNET_HAVE_STACK_CLASH_GUARD_SIZE)
        if(SEDSNET_HAVE_STACK_CLASH_GUARD_SIZE)
          target_compile_options(sedsnet_zstd PRIVATE --param=stack-clash-protection-guard-size=12)
        endif()
      endif()
    endif()
  endif()
  if(SEDSNET_FORCE_RELEASE AND NOT MSVC)
    target_compile_options(sedsnet_zstd PRIVATE -O2)
  endif()
  # Upstream's build.py `apply_embedded_cflags_defaults`: embedded cross
  # builds compile zstd for size, with only the level-1 (`fast`) block
  # compressor, the single-symbol/short decoder paths and a 1 KiB decoder
  # literal buffer. Frames stay standard, but the decoder context (what
  # seds_zstd_workspace_sizes reports) shrinks, so the port matches it.
  # Opt out with SEDSNET_EMBEDDED_CFLAGS_AUTO=0 (cache or environment).
  set(_seds_cflags_auto ON)
  if(DEFINED SEDSNET_EMBEDDED_CFLAGS_AUTO)
    set(_seds_cflags_auto_val "${SEDSNET_EMBEDDED_CFLAGS_AUTO}")
  elseif(DEFINED ENV{SEDSNET_EMBEDDED_CFLAGS_AUTO})
    set(_seds_cflags_auto_val "$ENV{SEDSNET_EMBEDDED_CFLAGS_AUTO}")
  else()
    set(_seds_cflags_auto_val "1")
  endif()
  if(_seds_cflags_auto_val MATCHES "^(0|false|False)$")
    set(_seds_cflags_auto OFF)
  endif()
  if(SEDSNET_EMBEDDED_BUILD AND CMAKE_CROSSCOMPILING AND _seds_cflags_auto AND NOT MSVC)
    include(CheckCCompilerFlag)
    check_c_compiler_flag(-Oz _SEDSNET_CC_HAS_OZ)
    if(_SEDSNET_CC_HAS_OZ)
      target_compile_options(sedsnet_zstd PRIVATE -Oz)
    else()
      target_compile_options(sedsnet_zstd PRIVATE -Os)
    endif()
    target_compile_options(sedsnet_zstd PRIVATE -ffunction-sections -fdata-sections
      -fomit-frame-pointer -fno-unwind-tables -fno-asynchronous-unwind-tables)
    target_compile_definitions(sedsnet_zstd PRIVATE
      ZSTD_EXCLUDE_DFAST_BLOCK_COMPRESSOR ZSTD_EXCLUDE_GREEDY_BLOCK_COMPRESSOR
      ZSTD_EXCLUDE_LAZY_BLOCK_COMPRESSOR ZSTD_EXCLUDE_LAZY2_BLOCK_COMPRESSOR
      ZSTD_EXCLUDE_BTLAZY2_BLOCK_COMPRESSOR ZSTD_EXCLUDE_BTOPT_BLOCK_COMPRESSOR
      ZSTD_EXCLUDE_BTULTRA_BLOCK_COMPRESSOR
      HUF_FORCE_DECOMPRESS_X1=1 ZSTD_FORCE_DECOMPRESS_SEQUENCES_SHORT=1
      ZSTD_DECODER_INTERNAL_BUFFER=1024 ZSTD_NO_INLINE=1 ZSTD_STRIP_ERROR_STRINGS=1
      DYNAMIC_BMI2=0)
    if(SEDSNET_ZSTD_LTO)
      target_compile_options(sedsnet_zstd PRIVATE -flto -ffat-lto-objects)
    endif()
  endif()
  if(SEDSNET_EMBEDDED_LTO AND NOT SEDSNET_ZSTD_LTO)
    target_compile_options(sedsnet_zstd PRIVATE -flto)
  endif()
  set(_SEDSNET_ZSTD_OBJECTS "$<TARGET_OBJECTS:sedsnet_zstd>")
endif()

file(GLOB_RECURSE SEDSNET_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
add_library(sedsnet STATIC ${SEDSNET_SOURCES} ${_SEDSNET_ZSTD_OBJECTS})
add_library(sedsnet::sedsnet ALIAS sedsnet)
target_include_directories(sedsnet
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/C-Headers"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${ZSTD_INCLUDE_DIR}")
if(_SEDSNET_ZSTD_LINK)
  target_link_libraries(sedsnet PUBLIC "${_SEDSNET_ZSTD_LINK}")
endif()
target_compile_definitions(sedsnet PRIVATE ${_SEDSNET_FEATURES}
  SEDSNET_UPSTREAM_VERSION_STR="${SEDSNET_UPSTREAM_VERSION}")
set_target_properties(sedsnet PROPERTIES LINKER_LANGUAGE CXX POSITION_INDEPENDENT_CODE ${_SEDSNET_PIC})
if(NOT MSVC)
  target_compile_options(sedsnet PRIVATE -Wall -Wextra -Wno-unused-parameter)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC notes ABI changes from before GCC 7.1 on ARM; nothing here mixes those.
    target_compile_options(sedsnet PRIVATE -Wno-psabi)
  endif()
endif()
if(SEDSNET_FORCE_RELEASE AND NOT MSVC)
  target_compile_options(sedsnet PRIVATE -O2)
endif()
# Embedded cross builds are built for size, as upstream's release-embedded
# profile is (opt-level "z"), whatever flags the firmware's toolchain file
# sets: -Os (after the configuration flags, so it wins) unless this is a
# Debug build without SEDSNET_FORCE_RELEASE, one section per function and
# object for --gc-sections, and no exceptions, RTTI, unwind tables or
# thread-safe static guards (library code never needs them).
if(SEDSNET_EMBEDDED_BUILD AND CMAKE_CROSSCOMPILING AND NOT MSVC)
  target_compile_options(sedsnet PRIVATE
    -ffunction-sections -fdata-sections
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti -fno-threadsafe-statics>
    -fno-asynchronous-unwind-tables -fno-unwind-tables)
  if(SEDSNET_FORCE_RELEASE OR NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(sedsnet PRIVATE -Os)
  endif()
endif()

if(SEDSNET_EMBEDDED_LTO)
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "SEDSNET_EMBEDDED_LTO needs GCC (relocatable LTO link)")
  endif()
  target_compile_options(sedsnet PRIVATE -flto)
  separate_arguments(_seds_lto_flags NATIVE_COMMAND "${CMAKE_CXX_FLAGS}")
  set(_seds_lto_obj "${CMAKE_CURRENT_BINARY_DIR}/sedsnet_lto.o")
  add_custom_command(TARGET sedsnet POST_BUILD
    COMMAND "${CMAKE_CXX_COMPILER}" ${_seds_lto_flags} -Os -flto -flto-partition=one -fwhole-program
      -ffunction-sections -fdata-sections -fno-exceptions -fno-rtti -nostdlib
      -r -flinker-output=nolto-rel
      -Wl,--whole-archive "$<TARGET_FILE:sedsnet>" -Wl,--no-whole-archive
      -o "${_seds_lto_obj}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "$<TARGET_FILE:sedsnet>"
    COMMAND "${CMAKE_AR}" rcs "$<TARGET_FILE:sedsnet>" "${_seds_lto_obj}"
    COMMENT "Prelinking libsedsnet with whole-archive LTO"
    VERBATIM COMMAND_EXPAND_LISTS)
endif()
# Upstream's static library carries its own runtime, so C-only consumers (for
# example a project(... C) that links sedsnet) link it with the C linker. Name
# the C++ runtime explicitly so those links still succeed.
if(NOT MSVC)
  if(APPLE OR CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_CXX_FLAGS MATCHES "-stdlib=libc\\+\\+")
    target_link_libraries(sedsnet INTERFACE "$<$<LINK_LANGUAGE:C>:c++>")
  else()
    target_link_libraries(sedsnet INTERFACE "$<$<LINK_LANGUAGE:C>:stdc++>" m)
  endif()
endif()
if(NOT SEDSNET_EMBEDDED_BUILD)
  find_package(Threads)
endif()
if(Threads_FOUND AND NOT SEDSNET_EMBEDDED_BUILD)
  target_link_libraries(sedsnet PUBLIC Threads::Threads)
endif()

set(_SEDSNET_CFG_DEFS "")
foreach(_cfg DEVICE_IDENTIFIER MAX_STACK_PAYLOAD MAX_QUEUE_BUDGET MAX_RECENT_RX_IDS)
  if(NOT SEDSNET_${_cfg} STREQUAL "")
    if(_cfg STREQUAL "DEVICE_IDENTIFIER")
      list(APPEND _SEDSNET_CFG_DEFS SEDSNET_CFG_${_cfg}="${SEDSNET_${_cfg}}")
    else()
      list(APPEND _SEDSNET_CFG_DEFS SEDSNET_CFG_${_cfg}=${SEDSNET_${_cfg}})
    endif()
  endif()
endforeach()
# Build-time tuning keys that upstream reads with option_env!: from
# SEDSNET_ENV_<KEY> cache variables (as upstream's CMake forwards them to
# build.py) or, failing that, from the environment at configure time. The
# dedicated SEDSNET_* variables above take precedence. Values are parsed as
# upstream's const parsers do: decimal digits (QUEUE_GROW_STEP may have a
# fraction), DEVICE_IDENTIFIER as a string.
set(_SEDSNET_CFG_KEYS
  BATCH_BYPASS_PRIORITY BATCH_MAX_BYTES BATCH_MAX_DELAY_MS BATCH_ZSTD_MIN_ITEMS
  DEVICE_IDENTIFIER MAX_HANDLER_RETRIES MAX_QUEUE_BUDGET MAX_QUEUE_SIZE
  MAX_RECENT_RX_IDS MAX_STACK_PAYLOAD ORDERED_RX_STREAMS PAYLOAD_COMPRESS_THRESHOLD
  QUEUE_GROW_STEP RELIABLE_MAX_END_TO_END_ACK_CACHE RELIABLE_MAX_END_TO_END_PENDING
  RELIABLE_MAX_PENDING RELIABLE_MAX_RETRIES RELIABLE_MAX_RETURN_ROUTES
  RELIABLE_RETRANSMIT_MS RX_REPLAY_IDLE_MS RX_REPLAY_PEERS RX_REPLAY_WINDOW
  SCHEMA_JSON_CHUNK_BYTES STARTING_QUEUE_SIZE STATIC_HEX_LENGTH
  STATIC_STRING_LENGTH STRING_PRECISION)
foreach(_key IN LISTS _SEDSNET_CFG_KEYS)
  if(_key MATCHES "^(DEVICE_IDENTIFIER|MAX_STACK_PAYLOAD|MAX_QUEUE_BUDGET|MAX_RECENT_RX_IDS)$"
     AND NOT SEDSNET_${_key} STREQUAL "")
    continue()
  endif()
  set(_val "")
  if(DEFINED SEDSNET_ENV_${_key} AND NOT "${SEDSNET_ENV_${_key}}" STREQUAL "")
    set(_val "${SEDSNET_ENV_${_key}}")
  elseif(DEFINED ENV{${_key}} AND NOT "$ENV{${_key}}" STREQUAL "")
    set(_val "$ENV{${_key}}")
  endif()
  if(_val STREQUAL "")
    continue()
  endif()
  if(_key STREQUAL "DEVICE_IDENTIFIER")
    list(APPEND _SEDSNET_CFG_DEFS SEDSNET_CFG_${_key}="${_val}")
  elseif(_key STREQUAL "QUEUE_GROW_STEP")
    if(NOT _val MATCHES "^[0-9]+(\\.[0-9]+)?$")
      message(FATAL_ERROR "${_key}=${_val}: expected a decimal number")
    endif()
    list(APPEND _SEDSNET_CFG_DEFS SEDSNET_CFG_${_key}=${_val})
  else()
    if(NOT _val MATCHES "^[0-9]+$")
      message(FATAL_ERROR "${_key}=${_val}: expected decimal digits")
    endif()
    list(APPEND _SEDSNET_CFG_DEFS SEDSNET_CFG_${_key}=${_val})
  endif()
endforeach()

if(NOT SEDSNET_SCHEMA_PATH STREQUAL "")
  get_filename_component(_seds_schema "${SEDSNET_SCHEMA_PATH}" ABSOLUTE)
  list(APPEND _SEDSNET_CFG_DEFS SEDSNET_CFG_SCHEMA_PATH="${_seds_schema}")
endif()
if(NOT SEDSNET_IPC_SCHEMA_PATH STREQUAL "")
  get_filename_component(_seds_ipc "${SEDSNET_IPC_SCHEMA_PATH}" ABSOLUTE)
  list(APPEND _SEDSNET_CFG_DEFS SEDSNET_CFG_IPC_SCHEMA_PATH="${_seds_ipc}")
endif()

target_compile_definitions(sedsnet PRIVATE ${_SEDSNET_CFG_DEFS})

# Interface definitions: identical to upstream, they select what sedsnet.h declares.
if(SEDSNET_COMPACT_PACKET_STORE OR SEDSNET_COMPACT_PACKET_COMPRESSION)
  target_compile_definitions(sedsnet INTERFACE SEDS_ENABLE_COMPACT_PACKET_STORE=1)
endif()
if(SEDSNET_LATEST_VALUE_EGRESS)
  target_compile_definitions(sedsnet INTERFACE SEDS_ENABLE_LATEST_VALUE_EGRESS=1)
endif()
if(SEDSNET_COMPACT_BUNDLE)
  target_compile_definitions(sedsnet INTERFACE SEDS_ENABLE_COMPACT_BUNDLE=1)
endif()
if(SEDSNET_BATCH_DELTA OR SEDSNET_BATCH_ZSTD)
  target_compile_definitions(sedsnet INTERFACE SEDS_ENABLE_BATCH_DELTA=1)
endif()
if(SEDSNET_ZSTD_WORKSPACE)
  target_compile_definitions(sedsnet INTERFACE SEDS_ENABLE_ZSTD_WORKSPACE=1)
endif()
if(SEDSNET_FEC OR SEDSNET_FEC_XOR OR NOT SEDSNET_EMBEDDED_BUILD)
  target_compile_definitions(sedsnet INTERFACE SEDS_ENABLE_FEC=1 SEDS_ENABLE_FEC_DECODE=1)
elseif(SEDSNET_FEC_DECODE_XOR)
  target_compile_definitions(sedsnet INTERFACE SEDS_ENABLE_FEC_DECODE=1)
endif()

set(SEDSNET_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/C-Headers")
set(SEDSNET_HEADER "${SEDSNET_INCLUDE_DIR}/sedsnet.h")
if(NOT _SEDSNET_TOP_LEVEL)
  set(SEDSNET_INCLUDE_DIR "${SEDSNET_INCLUDE_DIR}" PARENT_SCOPE)
  set(SEDSNET_HEADER "${SEDSNET_HEADER}" PARENT_SCOPE)
endif()

if(SEDSNET_ENABLE_C_WRAPPER)
  add_library(sedsnet_c_wrapper STATIC c-wrapper/sedsnet_c_wrapper.c)
  target_include_directories(sedsnet_c_wrapper PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/c-wrapper")
  target_link_libraries(sedsnet_c_wrapper PUBLIC sedsnet)
  add_library(sedsnet::c_wrapper ALIAS sedsnet_c_wrapper)
  if(NOT _SEDSNET_TOP_LEVEL)
    set(SEDSNET_C_WRAPPER_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/c-wrapper" PARENT_SCOPE)
  endif()
endif()
if(SEDSNET_ENABLE_CPP_WRAPPER)
  add_library(sedsnet_cpp_wrapper INTERFACE)
  target_include_directories(sedsnet_cpp_wrapper INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/c-wrapper")
  target_link_libraries(sedsnet_cpp_wrapper INTERFACE sedsnet)
  add_library(sedsnet::cpp_wrapper ALIAS sedsnet_cpp_wrapper)
endif()

# ------------------------------------------------------------------
# Tests
# ------------------------------------------------------------------
if(SEDSNET_ENABLE_TESTS)
  enable_testing()
  find_package(GTest REQUIRED)
  include(GoogleTest)
  file(GLOB_RECURSE SEDSNET_UNIT_TESTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/*.cpp")
  if(SEDSNET_UNIT_TESTS)
    add_executable(sedsnet_unit_tests ${SEDSNET_UNIT_TESTS})
    target_include_directories(sedsnet_unit_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${ZSTD_INCLUDE_DIR}")
    target_compile_definitions(sedsnet_unit_tests PRIVATE ${_SEDSNET_FEATURES}
      SEDSNET_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    target_link_libraries(sedsnet_unit_tests PRIVATE sedsnet GTest::gtest_main)
    gtest_discover_tests(sedsnet_unit_tests DISCOVERY_TIMEOUT 60)
  endif()

  # Upstream's tests/*.rs integration tests: they see only the public crate,
  # so they link the shipped library, in every configuration (each file
  # gates itself on the SEDSNET_FEATURE_* macros as upstream's #![cfg] does).
  # The ones that install a #[global_allocator] each get their own
  # executable from tests/alloc/, which replaces operator new/delete the way
  # that upstream file replaces the allocator.
  file(GLOB SEDSNET_INTEGRATION_TESTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/*.cpp")
  file(GLOB SEDSNET_ALLOC_TESTS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/alloc/*.cpp")
  set(_SEDSNET_PUBLIC_TEST_TARGETS "")
  if(SEDSNET_INTEGRATION_TESTS)
    add_executable(sedsnet_integration_tests ${SEDSNET_INTEGRATION_TESTS})
    list(APPEND _SEDSNET_PUBLIC_TEST_TARGETS sedsnet_integration_tests)
  endif()
  foreach(_alloc_source IN LISTS SEDSNET_ALLOC_TESTS)
    get_filename_component(_alloc_name "${_alloc_source}" NAME_WE)
    add_executable(sedsnet_alloc_${_alloc_name} "${_alloc_source}")
    list(APPEND _SEDSNET_PUBLIC_TEST_TARGETS sedsnet_alloc_${_alloc_name})
  endforeach()
  # A directory tests/alloc/<name>/ is one executable too (an upstream test
  # crate split into submodules, such as tests/memory_pressure/).
  file(GLOB _alloc_entries "${CMAKE_CURRENT_SOURCE_DIR}/tests/alloc/*")
  foreach(_alloc_dir IN LISTS _alloc_entries)
    if(IS_DIRECTORY "${_alloc_dir}")
      get_filename_component(_alloc_name "${_alloc_dir}" NAME)
      file(GLOB _alloc_dir_sources CONFIGURE_DEPENDS "${_alloc_dir}/*.cpp")
      if(_alloc_dir_sources)
        add_executable(sedsnet_alloc_${_alloc_name} ${_alloc_dir_sources})
        target_include_directories(sedsnet_alloc_${_alloc_name} PRIVATE "${_alloc_dir}")
        list(APPEND _SEDSNET_PUBLIC_TEST_TARGETS sedsnet_alloc_${_alloc_name})
      endif()
    endif()
  endforeach()
  foreach(_target IN LISTS _SEDSNET_PUBLIC_TEST_TARGETS)
    target_include_directories(${_target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration" "${ZSTD_INCLUDE_DIR}")
    target_compile_definitions(${_target} PRIVATE ${_SEDSNET_FEATURES}
      SEDSNET_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
      SEDSNET_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(${_target} PRIVATE sedsnet GTest::gtest_main)
    if(Threads_FOUND AND NOT SEDSNET_EMBEDDED_BUILD)
      target_link_libraries(${_target} PRIVATE Threads::Threads)
    endif()
    gtest_discover_tests(${_target} DISCOVERY_TIMEOUT 120 PROPERTIES TIMEOUT 300)
  endforeach()

  # Upstream tests/test_c_identity_abi.py: the header's identity types keep
  # their 32-bit ABI with and without -fshort-enums.
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    foreach(_abi_variant normal short)
      add_executable(sedsnet_identity_abi_${_abi_variant} "${CMAKE_CURRENT_SOURCE_DIR}/tests/abi/identity_abi.c")
      target_include_directories(sedsnet_identity_abi_${_abi_variant} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/C-Headers")
      set_target_properties(sedsnet_identity_abi_${_abi_variant} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
      target_compile_options(sedsnet_identity_abi_${_abi_variant} PRIVATE -Wall -Wextra -Werror)
      if(_abi_variant STREQUAL "short")
        target_compile_options(sedsnet_identity_abi_${_abi_variant} PRIVATE -fshort-enums)
      endif()
      add_test(NAME IdentityAbi.RegistryIdsRemainU32WithShortEnums_${_abi_variant}
        COMMAND sedsnet_identity_abi_${_abi_variant})
    endforeach()
  endif()

  # Router and C API suites, ported from upstream's router and c_api tests.
  # They use upstream's #[cfg(test)] hooks, so they link a second build of
  # the library with SEDSNET_TEST_HOOKS=1; the shipped library never has them.
  add_library(sedsnet_testhooks STATIC EXCLUDE_FROM_ALL ${SEDSNET_SOURCES} ${_SEDSNET_ZSTD_OBJECTS})
  target_include_directories(sedsnet_testhooks
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/C-Headers" "${CMAKE_CURRENT_SOURCE_DIR}/src" "${ZSTD_INCLUDE_DIR}")
  target_compile_definitions(sedsnet_testhooks PUBLIC ${_SEDSNET_FEATURES} ${_SEDSNET_CFG_DEFS} SEDSNET_TEST_HOOKS=1
    SEDSNET_UPSTREAM_VERSION_STR="${SEDSNET_UPSTREAM_VERSION}")
  if(_SEDSNET_ZSTD_LINK)
    target_link_libraries(sedsnet_testhooks PUBLIC "${_SEDSNET_ZSTD_LINK}")
  endif()
  if(Threads_FOUND AND NOT SEDSNET_EMBEDDED_BUILD)
    target_link_libraries(sedsnet_testhooks PUBLIC Threads::Threads)
  endif()
  # Upstream's router and C API tests need std, as here.
  set(_SEDSNET_STD_SUITES router capi)
  if(SEDSNET_EMBEDDED_BUILD)
    set(_SEDSNET_STD_SUITES "")
  endif()
  foreach(_suite IN LISTS _SEDSNET_STD_SUITES)
    file(GLOB _suite_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/${_suite}/*.cpp")
    if(_suite_sources)
      add_executable(sedsnet_${_suite}_tests ${_suite_sources} "${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/test_support.cpp")
      target_include_directories(sedsnet_${_suite}_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/${_suite}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/unit")
      target_compile_definitions(sedsnet_${_suite}_tests PRIVATE
        SEDSNET_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
        SEDSNET_ROUTER_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/router/data")
      target_link_libraries(sedsnet_${_suite}_tests PRIVATE sedsnet_testhooks GTest::gtest_main)
      if(_suite STREQUAL "router")
        # The multipath link simulations step two routers through tens of
        # simulated seconds one millisecond at a time. Upstream's own debug
        # build takes 70-85 s for the longest; an unoptimised C++ build takes
        # 300-380 s (about 10 s at -O2), so they get a longer limit.
        gtest_discover_tests(sedsnet_${_suite}_tests DISCOVERY_TIMEOUT 120
          TEST_FILTER "-RoutingMultipathSim*" TEST_LIST sedsnet_${_suite}_quick_tests PROPERTIES TIMEOUT 300)
        gtest_discover_tests(sedsnet_${_suite}_tests DISCOVERY_TIMEOUT 120
          TEST_FILTER "RoutingMultipathSim*" TEST_LIST sedsnet_${_suite}_sim_tests PROPERTIES TIMEOUT 1200)
      else()
        gtest_discover_tests(sedsnet_${_suite}_tests DISCOVERY_TIMEOUT 120 PROPERTIES TIMEOUT 300)
      endif()
    endif()
  endforeach()
endif()

# ------------------------------------------------------------------
# Live Rust <-> C++ interoperability test (tests/interop; needs Cargo)
# ------------------------------------------------------------------
option(SEDSNET_ENABLE_RUST_INTEROP "Build the interop node and register the live Rust interop ctest" OFF)
if(SEDSNET_ENABLE_RUST_INTEROP)
  enable_testing()
  add_subdirectory(tests/interop)
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbeddedSchema.cmake")
