# tst_backport_engine runs the Linux / macOS engine unpack step
# (cmake/BackportEngineUnpack.cmake) on a made-up release archive.
if(TARGET tst_backport_engine)
    target_compile_definitions(tst_backport_engine PRIVATE
        FW_TEST_CMAKE="${CMAKE_COMMAND}"
        FW_BACKPORT_UNPACK_SCRIPT="${PROJECT_SOURCE_DIR}/cmake/BackportEngineUnpack.cmake")
endif()
