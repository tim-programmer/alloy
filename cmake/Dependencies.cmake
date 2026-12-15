# Downloads LLVM and builds the small libraries that it and alloyc need. Used
# with ALLOY_FETCH. The versions belong together and are checked by hash.
if(CMAKE_VERSION VERSION_LESS 3.28)
  message(FATAL_ERROR "ALLOY_FETCH requires CMake 3.28")
endif()
include(FetchContent)

set(ALLOY_LLVM_VERSION 23.1.7)
set(system "${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}")
if(system STREQUAL "Linux-x86_64")
  set(package X64)
  set(hash bfee2ae6c504a25959214f4af7bfaa7e29b4aaef54f98f59daa3385449c5baf0)
elseif(system STREQUAL "Linux-aarch64")
  set(package ARM64)
  set(hash c857d14fc85529a275f37299592886b6e15054200c33694527a07f34fc216260)
elseif(system STREQUAL "Windows-AMD64")
  set(package x86_64-pc-windows-msvc)
  set(hash 3e54d03209f260e806a303304766ce1c8451b931f846fbfb94938416c632eac0)
elseif(system STREQUAL "Windows-ARM64")
  set(package aarch64-pc-windows-msvc)
  set(hash 68c706884a3f12f1946affcb70f1b35563324a35c0a1c4b8daf1d50f2cb8fd9c)
else()
  message(FATAL_ERROR "There is no LLVM package for ${system}. Install LLVM "
    "${ALLOY_LLVM_VERSION} with clang, lld and libclang, and configure without "
    "ALLOY_FETCH.")
endif()

# Nothing but the results below should change settings of Alloy.
block(PROPAGATE LLVM_DIR ALLOY_LLVM_ROOT zlib_SOURCE_DIR zstd_SOURCE_DIR
  libxml2_SOURCE_DIR)
# Static libraries without programs, tests or install rules of their own.
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(BUILD_SHARED_LIBS OFF)
set(BUILD_TESTING OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(ZLIB_BUILD_TESTING OFF)
set(ZLIB_BUILD_SHARED OFF)
set(ZLIB_BUILD_EXAMPLES OFF)
set(ZSTD_BUILD_PROGRAMS OFF)
set(ZSTD_BUILD_TESTS OFF)
set(ZSTD_BUILD_SHARED OFF)
foreach(feature CATALOG DEBUG HTML HTTP ICONV ICU LZMA MODULES PROGRAMS PYTHON
        READLINE TESTS ZLIB)
  set(LIBXML2_WITH_${feature} OFF)
endforeach()
# Find the libraries below wherever find_package asks for them.
FetchContent_Declare(ZLIB
  URL https://github.com/madler/zlib/releases/download/v1.4/zlib-1.4.tar.xz
  URL_HASH SHA256=4f11c512053d7bab8d9e9b89bde3575add3e4c50a383b42ef6cb837035fc5a7c
  DOWNLOAD_EXTRACT_TIMESTAMP ON OVERRIDE_FIND_PACKAGE EXCLUDE_FROM_ALL SYSTEM)
FetchContent_Declare(zstd
  URL https://github.com/facebook/zstd/releases/download/v1.6.0/zstd-1.6.0.tar.gz
  URL_HASH SHA256=2ba599ae2a257976278e7e71e998433a387bfd18aa7b78678229fd5d84f5e9b8
  SOURCE_SUBDIR build/cmake
  DOWNLOAD_EXTRACT_TIMESTAMP ON OVERRIDE_FIND_PACKAGE EXCLUDE_FROM_ALL SYSTEM)
FetchContent_Declare(LibXml2
  URL https://download.gnome.org/sources/libxml2/2.15/libxml2-2.15.4.tar.xz
  URL_HASH SHA256=98087fd181d9070724f3fbc65c7377db03038eb92bd882374daff44940138821
  DOWNLOAD_EXTRACT_TIMESTAMP ON OVERRIDE_FIND_PACKAGE EXCLUDE_FROM_ALL SYSTEM)
# Most of the package are programs that Alloy never runs, so only a part of it
# is unpacked.
FetchContent_Declare(LLVM
  DOWNLOAD_COMMAND ${CMAKE_COMMAND} -DVERSION=${ALLOY_LLVM_VERSION}
    -DPACKAGE=${package} -DHASH=${hash} -DOUTPUT=<SOURCE_DIR>
    -P ${CMAKE_CURRENT_LIST_DIR}/UnpackLLVM.cmake)
message(STATUS "Fetching zlib, zstd, libxml2 and LLVM (1.1 GB)")
FetchContent_MakeAvailable(ZLIB zstd LibXml2 LLVM)

# The names that LLVM uses.
foreach(pair ZLIB::ZLIB=zlibstatic zstd::libzstd_static=libzstd_static
        LibXml2::LibXml2Static=LibXml2)
  string(REGEX MATCH "(.*)=(.*)" pair "${pair}")
  if(NOT TARGET ${CMAKE_MATCH_1})
    add_library(${CMAKE_MATCH_1} ALIAS ${CMAKE_MATCH_2})
  endif()
endforeach()
set(LLVM_DIR ${llvm_SOURCE_DIR}/lib/cmake/llvm)
set(ALLOY_LLVM_ROOT ${llvm_SOURCE_DIR})
endblock()
