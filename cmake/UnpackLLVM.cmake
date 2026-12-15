# Downloads a package of LLVM to OUTPUT and keeps what Alloy and its tests use.
if(PACKAGE MATCHES "windows")
  # The tar of Windows cannot read zstd, and CMake reads xz by itself.
  set(name clang+llvm-${VERSION}-${PACKAGE}.tar.xz)
else()
  set(name LLVM-${VERSION}-Linux-${PACKAGE}.tar.zst)
endif()
cmake_path(GET OUTPUT PARENT_PATH parent)
set(archive ${parent}/${name})
if(EXISTS ${archive})
  file(SHA256 ${archive} found)
endif()
if(NOT "${found}" STREQUAL "${HASH}")
  file(DOWNLOAD
    https://github.com/llvm/llvm-project/releases/download/llvmorg-${VERSION}/${name}
    ${archive} EXPECTED_HASH SHA256=${HASH} SHOW_PROGRESS)
endif()
file(REMOVE_RECURSE ${OUTPUT})
file(MAKE_DIRECTORY ${OUTPUT})
if(PACKAGE MATCHES "windows")
  # Static libraries instead of libLLVM, and libclang.dll next to the programs.
  string(REGEX REPLACE "\\.tar\\.xz$" "" top ${name})
  set(patterns)
  foreach(program clang clang-cl lld ld.lld lld-link lli llvm-ar llvm-dwarfdump
          llvm-nm llvm-objcopy llvm-objdump llvm-readelf)
    list(APPEND patterns ${top}/bin/${program}.exe)
  endforeach()
  list(APPEND patterns ${top}/bin/libclang.dll ${top}/include/llvm
    ${top}/include/llvm-c ${top}/include/clang-c ${top}/lib/cmake/llvm
    "${top}/lib/LLVM*.lib" ${top}/lib/libclang.lib ${top}/lib/clang)
  file(REMOVE_RECURSE ${parent}/${top})
  file(ARCHIVE_EXTRACT INPUT ${archive} DESTINATION ${parent}
    PATTERNS ${patterns})
  file(REMOVE_RECURSE ${OUTPUT})
  file(RENAME ${parent}/${top} ${OUTPUT})
else()
  find_program(ZSTD zstd REQUIRED)
  find_program(TAR tar REQUIRED)
  set(programs clang clang-[0-9]* lld ld.lld lli llvm-ar llvm-dwarfdump llvm-nm
    llvm-objcopy llvm-objdump)
  list(TRANSFORM programs PREPEND "*/bin/")
  # The package needs a larger window than CMake and tar allow by default.
  execute_process(
    COMMAND ${TAR} -I "${ZSTD} --long=30" -xf ${archive} -C ${OUTPUT}
      --strip-components=1 --wildcards --no-wildcards-match-slash ${programs}
      --wildcards-match-slash "*/include/llvm/*" "*/include/llvm-c/*"
      "*/include/clang-c/*" "*/lib/cmake/llvm/*" "*/lib/libLLVM*"
      "*/lib/libclang.so*" "*/lib/clang/*/include/*"
    COMMAND_ERROR_IS_FATAL ANY)
endif()
# CMake would otherwise insist on the programs that are left out.
file(GLOB exports ${OUTPUT}/lib/cmake/llvm/LLVMExports-*.cmake)
foreach(file ${exports})
  file(READ ${file} text)
  string(REGEX REPLACE "list\\(APPEND _cmake_import_check_[^)]*\\)" "" text
    "${text}")
  file(WRITE ${file} "${text}")
endforeach()
file(REMOVE ${archive})
