# Downloads a package of LLVM to OUTPUT and keeps what Alloy and its tests use.
set(name LLVM-${VERSION}-Linux-${PACKAGE}.tar.zst)
set(archive ${OUTPUT}/../${name})
find_program(ZSTD zstd REQUIRED)
find_program(TAR tar REQUIRED)
if(EXISTS ${archive})
  file(SHA256 ${archive} found)
endif()
if(NOT "${found}" STREQUAL "${HASH}")
  file(DOWNLOAD
    https://github.com/llvm/llvm-project/releases/download/llvmorg-${VERSION}/${name}
    ${archive} EXPECTED_HASH SHA256=${HASH} SHOW_PROGRESS)
endif()
set(programs clang clang-[0-9]* lld ld.lld lli llvm-ar llvm-dwarfdump llvm-nm
  llvm-objcopy llvm-objdump)
list(TRANSFORM programs PREPEND "*/bin/")
file(REMOVE_RECURSE ${OUTPUT})
file(MAKE_DIRECTORY ${OUTPUT})
# The package needs a larger window than CMake and tar allow by default.
execute_process(
  COMMAND ${TAR} -I "${ZSTD} --long=30" -xf ${archive} -C ${OUTPUT}
    --strip-components=1 --wildcards --no-wildcards-match-slash ${programs}
    --wildcards-match-slash "*/include/llvm/*" "*/include/llvm-c/*"
    "*/include/clang-c/*" "*/lib/cmake/llvm/*" "*/lib/libLLVM*"
    "*/lib/libclang.so*" "*/lib/clang/*/include/*"
  COMMAND_ERROR_IS_FATAL ANY)
# CMake would otherwise insist on the programs that are left out.
file(GLOB exports ${OUTPUT}/lib/cmake/llvm/LLVMExports-*.cmake)
foreach(file ${exports})
  file(READ ${file} text)
  string(REGEX REPLACE "list\\(APPEND _cmake_import_check_[^)]*\\)" "" text
    "${text}")
  file(WRITE ${file} "${text}")
endforeach()
file(REMOVE ${archive})
