# CMake toolchain file: bare-metal ARM Cortex-M4F with the GNU Arm Embedded
# toolchain (arm-none-eabi-gcc), the equivalent of Rust's
# thumbv7em-none-eabihf target.
#
#   cmake -S . -B build/arm -G Ninja \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/arm-none-eabi-cortex-m4f.cmake
#
# The toolchain is looked up in ARM_TOOLCHAIN_DIR (cache variable or
# environment), then in STM32CubeCLT's default install location, then on
# PATH. Selecting it turns SEDSNET_EMBEDDED_BUILD on (CMakeLists.txt detects
# arm-none-eabi) and, because CMAKE_SYSTEM_NAME is Generic, defaults
# SEDSNET_EMBEDDED_ALLOCATOR on.
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR arm)

if(NOT ARM_TOOLCHAIN_DIR AND DEFINED ENV{ARM_TOOLCHAIN_DIR})
  set(ARM_TOOLCHAIN_DIR "$ENV{ARM_TOOLCHAIN_DIR}")
endif()
if(NOT ARM_TOOLCHAIN_DIR)
  file(GLOB _seds_cubeclt "/opt/ST/STM32CubeCLT*/GNU-tools-for-STM32/bin")
  if(_seds_cubeclt)
    list(SORT _seds_cubeclt)
    list(GET _seds_cubeclt -1 ARM_TOOLCHAIN_DIR)
  endif()
endif()
set(ARM_TOOLCHAIN_DIR "${ARM_TOOLCHAIN_DIR}" CACHE PATH "Directory holding arm-none-eabi-gcc (empty = PATH)")
# Try-compile projects re-read this file; pass the directory on.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES ARM_TOOLCHAIN_DIR)

if(ARM_TOOLCHAIN_DIR)
  set(_seds_prefix "${ARM_TOOLCHAIN_DIR}/arm-none-eabi-")
else()
  set(_seds_prefix "arm-none-eabi-")
endif()
set(CMAKE_C_COMPILER "${_seds_prefix}gcc")
set(CMAKE_CXX_COMPILER "${_seds_prefix}g++")
set(CMAKE_ASM_COMPILER "${_seds_prefix}gcc")
set(CMAKE_AR "${_seds_prefix}ar" CACHE FILEPATH "")
set(CMAKE_RANLIB "${_seds_prefix}ranlib" CACHE FILEPATH "")
set(CMAKE_SIZE "${_seds_prefix}size" CACHE FILEPATH "")
set(CMAKE_NM "${_seds_prefix}nm" CACHE FILEPATH "")
set(CMAKE_OBJDUMP "${_seds_prefix}objdump" CACHE FILEPATH "")

set(_seds_cpu "-mcpu=cortex-m4 -mthumb -mfloat-abi=hard -mfpu=fpv4-sp-d16")
set(CMAKE_C_FLAGS_INIT "${_seds_cpu} -ffunction-sections -fdata-sections")
set(CMAKE_CXX_FLAGS_INIT
  "${_seds_cpu} -ffunction-sections -fdata-sections -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit")
set(CMAKE_ASM_FLAGS_INIT "${_seds_cpu}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_seds_cpu} -Wl,--gc-sections --specs=nano.specs --specs=nosys.specs")
# Size-optimised release, like upstream's release-embedded profile.
set(CMAKE_C_FLAGS_MINSIZEREL_INIT "-Os -DNDEBUG")
set(CMAKE_CXX_FLAGS_MINSIZEREL_INIT "-Os -DNDEBUG")

# Executables cannot run on the build machine: try_compile builds libraries.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
