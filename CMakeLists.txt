cmake_minimum_required(VERSION 3.28)
project(elispp CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_program(CCACHE ccache)
if(CCACHE)
  set(CMAKE_CXX_COMPILER_LAUNCHER ${CCACHE})
endif()
find_program(MOLD mold)
if(MOLD)
  add_link_options(-fuse-ld=mold)
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
                    -fno-plt -fno-semantic-interposition)
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O2 -g -DNDEBUG")

option(ELISPP_LTO "Whole-program optimization (cross-TU inlining of the hot paths)" ON)
option(ELISPP_NATIVE "Tune for the build machine (-march=native)" OFF)
if(ELISPP_LTO AND CMAKE_BUILD_TYPE STREQUAL "Release")
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    add_compile_options(-flto=thin)
    add_link_options(-flto=thin)
  else()
    add_compile_options(-flto=auto)
    add_link_options(-flto=auto)
  endif()
endif()
if(ELISPP_NATIVE)
  add_compile_options(-march=native)
endif()

file(GLOB_RECURSE CORE_SRC CONFIGURE_DEPENDS src/*.cpp)
list(REMOVE_ITEM CORE_SRC ${CMAKE_SOURCE_DIR}/src/main.cpp)

# OBJECT library: modules self-register via static initializers, so every
# object must be linked even if nothing references it by name.
add_library(elcore OBJECT ${CORE_SRC})
target_include_directories(elcore PUBLIC src)
target_link_libraries(elcore PUBLIC gmp z)

add_executable(elispp src/main.cpp)
target_link_libraries(elispp PRIVATE elcore)
target_compile_definitions(elispp PRIVATE ELISPP_LISP_DIR="${CMAKE_SOURCE_DIR}/lisp")
