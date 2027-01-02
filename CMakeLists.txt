cmake_minimum_required(VERSION 3.28)
project(elispp VERSION 0.1.0 LANGUAGES CXX)

# elispp is an Emacs Lisp engine library. Editors consume it with
#   add_subdirectory(elispp)  (or FetchContent)
#   target_link_libraries(my-emacs PRIVATE elispp::lisp)
# Top-level builds also produce the `elispp` batch CLI.

set(ELISPP_TOP_LEVEL OFF)
if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  set(ELISPP_TOP_LEVEL ON)
endif()

option(ELISPP_BUILD_CLI "Build the elispp batch command" ${ELISPP_TOP_LEVEL})
option(ELISPP_LTO "Whole-program optimization (cross-TU inlining of the hot paths)" ${ELISPP_TOP_LEVEL})
option(ELISPP_NATIVE "Tune for the build machine (-march=native)" OFF)

if(ELISPP_TOP_LEVEL)
  set(CMAKE_CXX_STANDARD 26)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS ON)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
  # No C++20 modules here: skip clang-scan-deps + dyndep on every edit.
  set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
  if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
  endif()
  find_program(CCACHE ccache)
  if(CCACHE)
    # The sloppiness settings let ccache cache TUs compiled with the PCH.
    set(CMAKE_CXX_COMPILER_LAUNCHER ${CMAKE_COMMAND} -E env
        CCACHE_SLOPPINESS=pch_defines,time_macros,include_file_mtime,include_file_ctime
        ${CCACHE})
  endif()
  find_program(MOLD mold)
  if(MOLD)
    add_link_options(-fuse-ld=mold)
  endif()
  set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
  set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O2 -g -DNDEBUG")
endif()

set(ELISPP_WARNINGS -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
if(APPLE)   # Mach-O has no PLT / ELF interposition: the flags would only warn
  set(ELISPP_OPT)
else()
  set(ELISPP_OPT -fno-plt -fno-semantic-interposition)
endif()
if(ELISPP_LTO AND CMAKE_BUILD_TYPE STREQUAL "Release")
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    list(APPEND ELISPP_OPT -flto=thin)
    add_link_options(-flto=thin)
    # Incremental ThinLTO: only modules whose bitcode (or imports) changed
    # are re-optimized at link time (20 s -> ~3 s after a one-file edit).
    if(APPLE)   # ld64 / ld-prime spell it differently
      add_link_options(-Wl,-cache_path_lto,${CMAKE_BINARY_DIR}/thinlto-cache)
    else()
      add_link_options(-Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/thinlto-cache)
    endif()
  else()
    list(APPEND ELISPP_OPT -flto=auto)
    add_link_options(-flto=auto)
  endif()
endif()
if(ELISPP_NATIVE)
  list(APPEND ELISPP_OPT -march=native)
endif()
# The distributions' compilers put a stack canary in every function with an
# array (the evaluator's argument buffers, the readers): about 2 % of the
# engine's instructions. Off for whoever wants them back.
option(ELISPP_NO_STACK_PROTECTOR "Compile the engine without stack canaries (-fno-stack-protector)" OFF)
if(ELISPP_NO_STACK_PROTECTOR AND NOT MSVC)
  list(APPEND ELISPP_OPT -fno-stack-protector)
endif()

# ------------------------------------------------------------ the engine
file(GLOB_RECURSE ELISPP_SRC CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/src/*.cpp)

# OBJECT library: modules self-register via static initializers, so every
# object must be linked even if nothing references it by name. Linking an
# OBJECT library adds its objects directly to the consumer.
add_library(elispp_lisp OBJECT ${ELISPP_SRC})
add_library(elispp::lisp ALIAS elispp_lisp)
target_compile_features(elispp_lisp PUBLIC cxx_std_26)
target_include_directories(elispp_lisp
  PUBLIC ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/src)
target_compile_options(elispp_lisp PRIVATE ${ELISPP_WARNINGS} ${ELISPP_OPT})
target_compile_definitions(elispp_lisp PRIVATE ELISPP_LISP_DIR="${PROJECT_SOURCE_DIR}/lisp")
# Required libraries, found wherever the system keeps them (/usr on Linux,
# Homebrew / MacPorts prefixes on macOS).
find_path(ELISPP_GMP_INCLUDE gmp.h REQUIRED)
find_library(ELISPP_GMP gmp REQUIRED)
find_path(ELISPP_NETTLE_INCLUDE nettle/sha2.h REQUIRED)
find_library(ELISPP_NETTLE nettle REQUIRED)
find_package(ZLIB REQUIRED)
target_include_directories(elispp_lisp SYSTEM PUBLIC ${ELISPP_GMP_INCLUDE} ${ELISPP_NETTLE_INCLUDE})
target_link_libraries(elispp_lisp PUBLIC ${ELISPP_GMP} ${ELISPP_NETTLE} ZLIB::ZLIB)
# Headers dominate compile time (~1.3 s of a ~2 s frontend per TU); parse
# the common set once. Edits to these headers rebuild everything anyway.
option(ELISPP_PCH "Precompile the common headers" ON)
if(ELISPP_PCH)
  target_precompile_headers(elispp_lisp PRIVATE
    <algorithm> <cmath> <cstdint> <cstdio> <cstdlib> <cstring> <functional>
    <memory> <string> <string_view> <unordered_map> <utility> <vector>
    "${PROJECT_SOURCE_DIR}/src/gc/heap.hpp"
    "${PROJECT_SOURCE_DIR}/src/prims/defun.hpp")
  # Darwin's ucontext_t only holds the machine context when _XOPEN_SOURCE is
  # defined before <signal.h>; thread.cpp defines it, and the PCH would
  # include <signal.h> first (a 56-byte ucontext_t that getcontext overruns).
  if(APPLE)
    set_source_files_properties(${PROJECT_SOURCE_DIR}/src/runtime/thread.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
  endif()
endif()

# ------------------------------------------------------------ optional libraries
# Each is optional: ELISPP_WITH_<X> (default ON) links it when found and
# defines ELISPP_HAVE_<X>=1; otherwise the *-available-p predicate is nil.
find_package(PkgConfig)
foreach(lib SQLITE3:sqlite3 LIBXML2:libxml-2.0 GNUTLS:gnutls LCMS2:lcms2 DBUS:dbus-1)
  string(REPLACE ":" ";" parts ${lib})
  list(GET parts 0 var)
  list(GET parts 1 pkg)
  option(ELISPP_WITH_${var} "Link ${pkg}" ON)
  set(have 0)
  if(ELISPP_WITH_${var} AND PKG_CONFIG_FOUND)
    pkg_check_modules(ELPKG_${var} IMPORTED_TARGET ${pkg})
    if(ELPKG_${var}_FOUND)
      target_link_libraries(elispp_lisp PUBLIC PkgConfig::ELPKG_${var})
      set(have 1)
    endif()
  endif()
  target_compile_definitions(elispp_lisp PRIVATE ELISPP_HAVE_${var}=${have})
endforeach()
# tree-sitter is our own (vendor/tree-sitter, and how it differs: its README.md).
set(ELISPP_TREESIT_DEFAULT ON)
if(WIN32)
  set(ELISPP_TREESIT_DEFAULT OFF)
endif()
option(ELISPP_WITH_TREESIT "Build in tree-sitter" ${ELISPP_TREESIT_DEFAULT})
if(ELISPP_WITH_TREESIT)
  enable_language(C)
  add_library(elispp_treesitter STATIC ${PROJECT_SOURCE_DIR}/vendor/tree-sitter/src/lib.c)
  target_include_directories(elispp_treesitter SYSTEM PUBLIC ${PROJECT_SOURCE_DIR}/vendor/tree-sitter/include)
  target_include_directories(elispp_treesitter PRIVATE ${PROJECT_SOURCE_DIR}/vendor/tree-sitter/src)
  target_compile_definitions(elispp_treesitter PRIVATE _POSIX_C_SOURCE=200112L _DEFAULT_SOURCE _BSD_SOURCE _DARWIN_C_SOURCE)
  set_target_properties(elispp_treesitter PROPERTIES C_STANDARD 11 C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
  target_compile_options(elispp_treesitter PRIVATE -w $<$<CONFIG:Release>:-O3>)
  target_link_libraries(elispp_lisp PUBLIC elispp_treesitter)
  target_compile_definitions(elispp_lisp PRIVATE ELISPP_HAVE_TREESIT=1)
else()
  target_compile_definitions(elispp_lisp PRIVATE ELISPP_HAVE_TREESIT=0)
endif()
target_link_libraries(elispp_lisp PUBLIC ${CMAKE_DL_LIBS})

# ------------------------------------------------------------ batch CLI
if(ELISPP_BUILD_CLI)
  add_executable(elispp cli/main.cpp)
  target_compile_options(elispp PRIVATE ${ELISPP_WARNINGS} ${ELISPP_OPT})
  target_link_libraries(elispp PRIVATE elispp::lisp)
endif()

option(ELISPP_BUILD_EXAMPLES "Build embedding examples" ${ELISPP_TOP_LEVEL})
if(ELISPP_BUILD_EXAMPLES)
  # Not part of `all`: a second whole-program link per edit. Build it with
  # `ninja -C build elispp-embed-example`.
  add_executable(elispp-embed-example EXCLUDE_FROM_ALL examples/embed.cpp)
  target_link_libraries(elispp-embed-example PRIVATE elispp::lisp)
endif()
