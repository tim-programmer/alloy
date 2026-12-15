include(GNUInstallDirs)
set(doc ${CMAKE_INSTALL_DATADIR}/doc/alloy)
set(share ${CMAKE_INSTALL_DATADIR}/alloy)
install(TARGETS alloyc RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY std DESTINATION ${share} FILES_MATCHING PATTERN "*.alloy")
# Helpers such as __aeabi_uidiv, which alloyc compiles for each target.
install(DIRECTORY runtime/compiler-rt DESTINATION ${share}/runtime)
install(DIRECTORY editors/nvim DESTINATION ${share}/editors)
install(FILES editors/neovim.lua DESTINATION ${share}/editors)
install(FILES LICENSE README.md DESTINATION ${doc})
# An LLVM outside the usual directories is found again after the installation.
set_target_properties(alloyc PROPERTIES INSTALL_RPATH_USE_LINK_PATH ON)
if(ALLOY_FETCH)
  # The compiler looks for these before it searches PATH.
  set(llvm lib/alloy/llvm)
  set_target_properties(alloyc PROPERTIES INSTALL_RPATH_USE_LINK_PATH OFF
    INSTALL_RPATH "$ORIGIN/../${llvm}/lib")
  install(DIRECTORY ${ALLOY_LLVM_ROOT}/bin DESTINATION ${llvm}
    USE_SOURCE_PERMISSIONS PATTERN "llvm-*" EXCLUDE)
  install(PROGRAMS ${ALLOY_LLVM_ROOT}/bin/llvm-objcopy${CMAKE_EXECUTABLE_SUFFIX}
    DESTINATION ${llvm}/bin)
  install(DIRECTORY ${ALLOY_LLVM_ROOT}/lib/clang DESTINATION ${llvm}/lib)
  if(WIN32)
    # Windows looks for libraries next to the program.
    install(FILES ${ALLOY_LLVM_ROOT}/bin/libclang.dll
      DESTINATION ${CMAKE_INSTALL_BINDIR})
  else()
    install(DIRECTORY ${ALLOY_LLVM_ROOT}/lib/ DESTINATION ${llvm}/lib
      FILES_MATCHING PATTERN "libclang.so*" PATTERN "cmake" EXCLUDE
      PATTERN "clang" EXCLUDE)
  endif()
  # LLVM has the same license as Alloy.
  install(FILES ${zlib_SOURCE_DIR}/LICENSE DESTINATION ${doc} RENAME LICENSE.zlib)
  install(FILES ${zstd_SOURCE_DIR}/LICENSE DESTINATION ${doc} RENAME LICENSE.zstd)
  install(FILES ${libxml2_SOURCE_DIR}/Copyright DESTINATION ${doc}
    RENAME LICENSE.libxml2)
endif()
