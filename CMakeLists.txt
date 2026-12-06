cmake_minimum_required(VERSION 3.16)
project(quasar VERSION 2.4.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(QUASAR_BUILD_TESTS "Build unit tests and fuzz smoke tests" ON)
option(QUASAR_SANITIZE "Build everything with AddressSanitizer + UBSan" OFF)
option(QUASAR_FUZZ "Also build libFuzzer targets (Clang only)" OFF)
option(QUASAR_WERROR "Treat warnings as errors" OFF)

if(QUASAR_FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "QUASAR_FUZZ requires Clang (libFuzzer)")
  endif()
  # Coverage instrumentation everywhere; only fuzz executables link the libFuzzer main
  add_compile_options(-fsanitize=fuzzer-no-link)
  set(QUASAR_SANITIZE ON)
endif()

if(QUASAR_SANITIZE)
  if(MSVC)
    add_compile_options(/fsanitize=address)
  else()
    add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

# --- Library ---------------------------------------------------------------
add_library(quasar_core STATIC
  src/aead.cpp
  src/archive.cpp
  src/chacha.cpp
  src/codec.cpp
  src/fec.cpp
  src/quasar_format.cpp
  src/udp_link.cpp
  src/wavelet.cpp
)
target_include_directories(quasar_core PUBLIC src)
target_compile_features(quasar_core PUBLIC cxx_std_20)

if(MSVC)
  target_compile_options(quasar_core PUBLIC /W4 /permissive-)
  if(QUASAR_WERROR)
    target_compile_options(quasar_core PUBLIC /WX)
  endif()
else()
  target_compile_options(quasar_core PUBLIC -Wall -Wextra -Wpedantic)
  if(QUASAR_WERROR)
    target_compile_options(quasar_core PUBLIC -Werror)
  endif()
endif()

if(WIN32)
  target_compile_definitions(quasar_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(quasar_core PUBLIC ws2_32 bcrypt)
endif()

# --- CLI -------------------------------------------------------------------
add_executable(quasar src/main.cpp)
target_link_libraries(quasar PRIVATE quasar_core)

# --- Tests -----------------------------------------------------------------
if(QUASAR_BUILD_TESTS)
  enable_testing()
  foreach(t aead archive chacha codec protocol wavelet)
    add_executable(test_${t} tests/test_${t}.cpp)
    target_link_libraries(test_${t} PRIVATE quasar_core)
    target_include_directories(test_${t} PRIVATE tests)
    add_test(NAME ${t} COMMAND test_${t})
  endforeach()

  # Fuzz targets driven by the portable mutation driver: runs under any compiler
  foreach(f archive codec udp)
    add_executable(fuzz_${f}_smoke fuzz/fuzz_${f}.cpp fuzz/standalone_driver.cpp)
    target_link_libraries(fuzz_${f}_smoke PRIVATE quasar_core)
    target_include_directories(fuzz_${f}_smoke PRIVATE fuzz)
    add_test(NAME fuzz_${f}_smoke COMMAND fuzz_${f}_smoke)
    set_tests_properties(fuzz_${f}_smoke PROPERTIES ENVIRONMENT "QUASAR_FUZZ_ITERS=5000")
  endforeach()
endif()

# --- libFuzzer targets -----------------------------------------------------
if(QUASAR_FUZZ)
  foreach(f archive codec udp)
    add_executable(fuzz_${f} fuzz/fuzz_${f}.cpp)
    target_link_libraries(fuzz_${f} PRIVATE quasar_core)
    target_include_directories(fuzz_${f} PRIVATE fuzz)
    target_link_options(fuzz_${f} PRIVATE -fsanitize=fuzzer)
  endforeach()
endif()
