cmake_minimum_required(VERSION 3.22)
project(Alloy LANGUAGES C CXX)
# Use a build directory of its own, see docs/testing.md.
option(ALLOY_FUZZ "Build the fuzz targets with sanitizers" OFF)
# An unoptimized compiler is several times slower. Fuzzing keeps assertions.
get_property(multi GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT multi AND NOT CMAKE_BUILD_TYPE AND NOT ALLOY_FUZZ)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
# Reuses objects of earlier builds, also between build directories. Any launcher
# that is given explicitly, even an empty one, takes priority.
option(ALLOY_CCACHE "Compile through ccache if it is installed" ON)
if(ALLOY_CCACHE AND NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER
   AND NOT DEFINED ENV{CMAKE_CXX_COMPILER_LAUNCHER})
  find_program(ALLOY_CCACHE_PROGRAM ccache)
  mark_as_advanced(ALLOY_CCACHE_PROGRAM)
  if(ALLOY_CCACHE_PROGRAM)
    message(STATUS "Using ${ALLOY_CCACHE_PROGRAM}")
    set(CMAKE_CXX_COMPILER_LAUNCHER ${ALLOY_CCACHE_PROGRAM})
  endif()
endif()
option(ALLOY_FETCH "Download LLVM and build the other libraries" OFF)
# The LLVM package for Windows has the C runtime linked in, and the libraries
# built for it have to do the same.
if(ALLOY_FETCH AND WIN32)
  set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
endif()
if(ALLOY_FETCH)
  include(cmake/Dependencies.cmake)
endif()
find_package(LLVM CONFIG)
if(NOT LLVM_FOUND)
  message(FATAL_ERROR "LLVM was not found. Add "
    "-DLLVM_DIR=\"$(llvm-config --cmakedir)\" for an installed one, or use "
    "cmake --preset fetch to download it.")
endif()
find_package(LibXml2 REQUIRED)
message(STATUS "LLVM ${LLVM_PACKAGE_VERSION}")
add_executable(alloyc src/main.cpp src/Diagnostics.cpp src/Packages.cpp src/Lsp.cpp src/Names.cpp src/Size.cpp src/Format.cpp src/Files.cpp src/Lint.cpp src/Doc.cpp src/Cache.cpp src/Stack.cpp src/Project.cpp src/Imports.cpp src/Expand.cpp src/Generator.cpp src/Lexer.cpp src/Parser.cpp src/Sema.cpp src/Ownership.cpp src/Borrow.cpp src/Calls.cpp src/Comptime.cpp src/Backend.cpp src/Tune.cpp src/Run.cpp src/Runtime.cpp src/Board.cpp src/Platform.cpp)
if(WIN32)
  target_link_libraries(alloyc PRIVATE ws2_32)
endif()
if(ALLOY_FETCH AND WIN32)
  set(ALLOY_CLANG ${ALLOY_LLVM_ROOT}/lib/libclang.lib)
  # Found next to the program, also by the tests.
  add_custom_command(TARGET alloyc POST_BUILD COMMAND ${CMAKE_COMMAND} -E
    copy_if_different ${ALLOY_LLVM_ROOT}/bin/libclang.dll
    $<TARGET_FILE_DIR:alloyc>)
elseif(ALLOY_FETCH)
  set(ALLOY_CLANG ${ALLOY_LLVM_ROOT}/lib/libclang.so)
else()
  find_library(ALLOY_CLANG NAMES clang HINTS ${LLVM_LIBRARY_DIRS} REQUIRED)
endif()
if(ALLOY_FETCH)
  # Programs that belong to the same version of LLVM.
  set_property(SOURCE src/Run.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    ALLOY_TOOLS="${ALLOY_LLVM_ROOT}/bin")
endif()
# For #import "@std/..." and the runtime, when the compiler runs from its build
# directory.
set_property(SOURCE src/Run.cpp APPEND PROPERTY COMPILE_DEFINITIONS
  ALLOY_SOURCE="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(alloyc PRIVATE ${ALLOY_CLANG} LibXml2::LibXml2)
target_compile_features(alloyc PRIVATE cxx_std_23)
target_include_directories(alloyc SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
if(TARGET LLVM)
  target_link_libraries(alloyc PRIVATE LLVM)
else()
  llvm_map_components_to_libnames(alloy_llvm core support analysis irreader bitwriter native object objcopy transformutils ARM RISCV)
  target_link_libraries(alloyc PRIVATE ${alloy_llvm})
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(alloyc PRIVATE -Wall -Wextra -Wpedantic)
endif()
# The backend has more sections than an object normally may, and the sources
# are UTF-8.
if(MSVC)
  target_compile_options(alloyc PRIVATE /bigobj /utf-8)
  # The 8 MB that Linux gives, for the nesting that the parser allows. Windows
  # gives 1 MB.
  target_link_options(alloyc PRIVATE /STACK:8388608)
endif()
# Some versions of GCC, such as that of Ubuntu, lose track of the width of an
# inlined llvm::APInt when optimizing and warn of freeing a small value. Alloy
# frees nothing by hand.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_compile_options(alloyc PRIVATE -Wno-free-nonheap-object)
endif()
# Classes derived from LLVM need the same setting.
if(NOT LLVM_ENABLE_RTTI)
  target_compile_options(alloyc PRIVATE $<IF:$<BOOL:${MSVC}>,/GR-,-fno-rtti>)
endif()
include(cmake/Install.cmake)
include(CTest)
if(ALLOY_FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "ALLOY_FUZZ requires -DCMAKE_CXX_COMPILER=clang++")
  endif()
  set(ALLOY_FUZZ_FLAGS -fsanitize=fuzzer-no-link,address,undefined
    -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g -O1)
  # Run.cpp, Board.cpp, Project.cpp and Imports.cpp are left out on purpose. Without them
  # the targets can neither start programs nor import files.
  add_library(alloy_fuzz STATIC src/Diagnostics.cpp src/Lexer.cpp src/Parser.cpp
    src/Files.cpp src/Format.cpp src/Lint.cpp src/Expand.cpp src/Generator.cpp
    src/Names.cpp src/Sema.cpp src/Ownership.cpp src/Borrow.cpp src/Calls.cpp
    src/Comptime.cpp src/Backend.cpp)
  target_compile_features(alloy_fuzz PUBLIC cxx_std_23)
  target_compile_options(alloy_fuzz PUBLIC ${ALLOY_FUZZ_FLAGS})
  if(NOT LLVM_ENABLE_RTTI)
    target_compile_options(alloy_fuzz PUBLIC -fno-rtti -fno-sanitize=vptr)
  endif()
  target_include_directories(alloy_fuzz SYSTEM PUBLIC ${LLVM_INCLUDE_DIRS})
  target_link_libraries(alloy_fuzz PUBLIC LibXml2::LibXml2)
  if(TARGET LLVM)
    target_link_libraries(alloy_fuzz PUBLIC LLVM)
  else()
    target_link_libraries(alloy_fuzz PUBLIC ${alloy_llvm})
  endif()
  foreach(stage Lexing Parsing Generating Documents Checking Lowering)
    string(TOLOWER fuzz-${stage} name)
    add_executable(${name} fuzz/fuzz.cpp)
    target_link_libraries(${name} PRIVATE alloy_fuzz)
    target_link_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined)
    target_compile_definitions(${name} PRIVATE FUZZ_STAGE=${stage}
      FUZZ_SVD_LIBRARY="${CMAKE_CURRENT_SOURCE_DIR}/std/svd.alloy")
  endforeach()
endif()
if(BUILD_TESTING)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_test(NAME frontend COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/frontend.py $<TARGET_FILE:alloyc>)
  add_test(NAME semantics COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/semantics.py $<TARGET_FILE:alloyc>)
  add_test(NAME backend COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/backend.py $<TARGET_FILE:alloyc>)
  add_test(NAME drop COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/drop.py $<TARGET_FILE:alloyc>)
  add_test(NAME memory COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/memory.py $<TARGET_FILE:alloyc>)
  add_test(NAME modules COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/modules.py $<TARGET_FILE:alloyc>)
  add_test(NAME cvalues COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/cvalues.py $<TARGET_FILE:alloyc>)
  add_test(NAME heap COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/heap.py $<TARGET_FILE:alloyc>)
  add_test(NAME lists COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/lists.py $<TARGET_FILE:alloyc>)
  add_test(NAME maps COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/maps.py $<TARGET_FILE:alloyc>)
  add_test(NAME tune COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/tune.py $<TARGET_FILE:alloyc>)
  add_test(NAME ownership COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/ownership.py $<TARGET_FILE:alloyc>)
  add_test(NAME embedded COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/embedded.py $<TARGET_FILE:alloyc>)
  add_test(NAME targets COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/targets.py $<TARGET_FILE:alloyc>)
  add_test(NAME layout COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/layout.py $<TARGET_FILE:alloyc>)
  add_test(NAME conditional COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/conditional.py $<TARGET_FILE:alloyc>)
  add_test(NAME imports COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/imports.py $<TARGET_FILE:alloyc>)
  add_test(NAME guide COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/guide.py $<TARGET_FILE:alloyc>)
  add_test(NAME variants COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/variants.py $<TARGET_FILE:alloyc>)
  add_test(NAME packages COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/packages.py $<TARGET_FILE:alloyc>)
  add_test(NAME lsp COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/lsp.py $<TARGET_FILE:alloyc>)
  set_tests_properties(lsp PROPERTIES TIMEOUT 15)
  # The tests run the programs of the downloaded LLVM, such as llvm-nm.
  if(ALLOY_FETCH)
    get_property(tests DIRECTORY PROPERTY TESTS)
    set_property(TEST ${tests} PROPERTY ENVIRONMENT_MODIFICATION
      PATH=path_list_prepend:${ALLOY_LLVM_ROOT}/bin)
  endif()
  add_test(NAME size COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/size.py $<TARGET_FILE:alloyc>)
  add_test(NAME flash COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/flash.py $<TARGET_FILE:alloyc>)
  add_test(NAME board COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/board.py $<TARGET_FILE:alloyc>)
  add_test(NAME debug COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/debug.py $<TARGET_FILE:alloyc>)
  add_test(NAME project COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/project.py $<TARGET_FILE:alloyc>)
  add_test(NAME reflection COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/reflection.py $<TARGET_FILE:alloyc>)
  add_test(NAME generators COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/generators.py $<TARGET_FILE:alloyc>)
  add_test(NAME svd COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/svd.py $<TARGET_FILE:alloyc>)
  add_test(NAME hal COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/hal.py $<TARGET_FILE:alloyc>)
  add_test(NAME critical COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/critical.py $<TARGET_FILE:alloyc>)
  add_test(NAME async COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/async.py $<TARGET_FILE:alloyc>)
  add_test(NAME stack COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/stack.py $<TARGET_FILE:alloyc>)
  add_test(NAME loops COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/loops.py $<TARGET_FILE:alloyc>)
  add_test(NAME containers COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/containers.py $<TARGET_FILE:alloyc>)
  add_test(NAME syntax COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/syntax.py $<TARGET_FILE:alloyc>)
  add_test(NAME parts COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/parts.py $<TARGET_FILE:alloyc>)
  add_test(NAME statics COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/statics.py $<TARGET_FILE:alloyc>)
  add_test(NAME streams COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/streams.py $<TARGET_FILE:alloyc>)
  add_test(NAME seeds COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/seeds.py $<TARGET_FILE:alloyc>)
  if(ALLOY_FUZZ)
    add_test(NAME fuzz COMMAND Python3::Interpreter
      ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/run.py ${CMAKE_BINARY_DIR} --seconds=15)
    set_tests_properties(fuzz PROPERTIES TIMEOUT 200)
  endif()
  add_test(NAME tools COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools.py $<TARGET_FILE:alloyc>)
  add_test(NAME cache COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/cache.py $<TARGET_FILE:alloyc>)
  add_test(NAME traits COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/traits.py $<TARGET_FILE:alloyc>)
  add_test(NAME generics COMMAND Python3::Interpreter
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/generics.py $<TARGET_FILE:alloyc>)
endif()
