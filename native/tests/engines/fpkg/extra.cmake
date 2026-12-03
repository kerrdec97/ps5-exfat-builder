# FPKG test helpers (included by native/tests/CMakeLists.txt; here
# CMAKE_CURRENT_LIST_DIR is native/tests/engines/fpkg).
#
# fw_fake_pubcmd: a stand-in for prospero-pub-cmd.exe / prospero-dds2png.exe
# (plain C++17, no Qt, so a copy runs from any folder). The tests copy it into
# a fake toolkit layout under their temporary folder.

add_executable(fw_fake_pubcmd ${CMAKE_CURRENT_LIST_DIR}/fake_pubcmd.cpp)
fw_configure_target(fw_fake_pubcmd)
if(WIN32)
    target_link_libraries(fw_fake_pubcmd PRIVATE shell32)
endif()

# fw_fake_wine: a stand-in for wine / wineserver (Linux and macOS runs of
# Sony's publisher through Wine). Built everywhere; it runs programs only off
# Windows.
add_executable(fw_fake_wine ${CMAKE_CURRENT_LIST_DIR}/fake_wine.cpp)
fw_configure_target(fw_fake_wine)

file(GLOB _fw_fpkg_tests CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/tst_*.cpp)
foreach(_src ${_fw_fpkg_tests})
    get_filename_component(_name ${_src} NAME_WE)
    if(TARGET ${_name})
        target_compile_definitions(${_name} PRIVATE
            FW_FAKE_PUBCMD="$<TARGET_FILE:fw_fake_pubcmd>"
            FW_FAKE_WINE="$<TARGET_FILE:fw_fake_wine>"
            FW_FPKG_TEST_DATA="${CMAKE_CURRENT_LIST_DIR}/../../data/fpkg")
        add_dependencies(${_name} fw_fake_pubcmd fw_fake_wine)
    endif()
endforeach()

# tst_backport_update makes a 7z backport (GitHub #102) with libarchive's
# writer, which is never linked into the application.
if(TARGET tst_backport_update)
    target_link_libraries(tst_backport_update PRIVATE fw_libarchive_write)
endif()
# tst_wine_download makes the 7z it serves as the Mac's Wine download (a fake
# wine/bin/wine with its links) with the same writer.
if(TARGET tst_wine_download)
    target_link_libraries(tst_wine_download PRIVATE fw_libarchive_write)
endif()
