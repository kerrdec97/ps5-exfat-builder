# tst_backport_engine runs the Linux / macOS engine unpack step
# (cmake/BackportEngineUnpack.cmake) on a made-up release archive.
if(TARGET tst_backport_engine)
    target_compile_definitions(tst_backport_engine PRIVATE
        FW_TEST_CMAKE="${CMAKE_COMMAND}"
        FW_BACKPORT_UNPACK_SCRIPT="${PROJECT_SOURCE_DIR}/cmake/BackportEngineUnpack.cmake")
endif()
# tst_wine_download_ui serves a 7z it makes with libarchive's writer (never
# linked into the application) as the Mac's Wine download.
if(TARGET tst_wine_download_ui)
    target_link_libraries(tst_wine_download_ui PRIVATE fw_libarchive_write)
endif()
# tst_app_command_line starts the application itself, as a script does.
if(TARGET tst_app_command_line)
    target_compile_definitions(tst_app_command_line PRIVATE FW_APP_EXE="$<TARGET_FILE:fw_app>")
    add_dependencies(tst_app_command_line fw_app)
endif()
