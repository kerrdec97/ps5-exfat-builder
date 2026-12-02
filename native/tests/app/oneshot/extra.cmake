# One Shot test extras (included by native/tests/CMakeLists.txt; here
# CMAKE_CURRENT_LIST_DIR is native/tests/app/oneshot).
#
# fw_fake_backport_engine: a stand-in PS5 Backport engine worker (MOCK) that
# speaks BackportHost's protocol and writes a made-up backport ZIP.
# tst_oneshot_app also builds FPKG packages with the stand-in prospero-pub-cmd
# of the FPKG tests (fw_fake_pubcmd, tests/engines/fpkg).
if(TARGET tst_oneshot_app)
    add_executable(fw_fake_backport_engine ${CMAKE_CURRENT_LIST_DIR}/fake_backport_engine.cpp)
    target_link_libraries(fw_fake_backport_engine PRIVATE fw_core)
    fw_configure_target(fw_fake_backport_engine)
    target_compile_definitions(tst_oneshot_app PRIVATE
        FW_FAKE_BACKPORT_ENGINE="$<TARGET_FILE:fw_fake_backport_engine>"
        FW_FAKE_PUBCMD="$<TARGET_FILE:fw_fake_pubcmd>")
    add_dependencies(tst_oneshot_app fw_fake_backport_engine fw_fake_pubcmd)
    # It runs engine workers and must not see the stand-in named like the
    # PS5 Backport program that tst_backport_engine starts.
    set_tests_properties(tst_oneshot_app PROPERTIES RESOURCE_LOCK fw_backport_process_name)
endif()
