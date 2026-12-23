# The Backport tab runs the owner's PS5 Backport GUI in its worker mode
# (src/app/backport/BackportHost.h). The program is a separate, closed-source
# program by the same author (github.com/kerrdec97/PS5-Backport-GUI); it is
# bundled next to the app under engines/backport/ and pinned by SHA-256:
#
#   Windows  engines/backport/PS5BackportGUI.exe            (the release's exe, renamed)
#   Linux    engines/backport/Deckerr97BackportGuiBeta/Deckerr97BackportGuiBeta
#            (the release's .tar.gz unpacked: the PyInstaller program folder with
#            its _internal/, beside it BUILD_INFO.json, THIRD_PARTY_NOTICES.txt
#            and licenses/)
#   macOS    engines/backport/Deckerr97BackportGuiBeta.app  (the release's .zip
#            for this architecture unpacked with ditto: symbolic links, modes and
#            the ad-hoc signature kept; the mac packaging moves bin/engines into
#            Contents/Resources)
#   all      engines/backport/.fw-engine-sha256: the checked SHA-256 of the
#            release file, one line of lowercase hex (for the release scripts)
#
#   FW_BACKPORT_ENGINE_VERSION  which pinned release to bundle:
#                            0.3.6-test9 (default; the owner's TESTING build,
#                            testing-0.3.6-test9, published 22 Dec 2026:
#                            Windows, Linux x86_64, macOS arm64 and x86_64),
#                            0.3.5-test8 (testing-0.3.5-test8, 2 Dec 2026),
#                            0.3.5-test7 (testing-0.3.5-test7, 29 Nov 2026) or
#                            0.3.5-test5 (testing-0.3.5-test5, 27 Nov 2026), the
#                            same four platforms, or on Windows only
#                            0.3.5-test4 (v0.3.5-test4, 17 Nov 2026) or 0.3.4
#                            (early-testing-beta-0.3.4, the last regular release).
#                            Example:
#                            cmake -DFW_BACKPORT_ENGINE_VERSION=0.3.4
#                                  -DFW_BACKPORT_ENGINE_EXE=<PS5BackportGUI-0.3.4.exe> ...
#   FW_BACKPORT_ENGINE_EXE   a local copy of that release's file for this platform
#                            (preferred): the .exe on Windows, the
#                            -linux-x86_64.tar.gz on Linux, the
#                            -macos-<arch>.zip on macOS; or
#   FW_FETCH_BACKPORT_ENGINE ON: download it from the official release once
#                            (into the build tree) and check the hash.
# Without either (or on a platform the release has no build for) the app builds
# and shows "engine missing" on the Backport tab.
# The chosen version reaches the app as FW_BACKPORT_ENGINE_VERSION_STR (the
# one source of bp::kEngineVersion) and FW_BACKPORT_ENGINE_TESTING.
# packaging/make-release.ps1 compares the bundled file with the FIRST
# FW_BACKPORT_ENGINE_SHA256 line below, i.e. the default version's Windows exe.

set(FW_BACKPORT_ENGINE_VERSION "0.3.6-test9" CACHE STRING "PS5 Backport engine release to bundle (0.3.6-test9, 0.3.5-test8, 0.3.5-test7 or 0.3.5-test5; on Windows also 0.3.5-test4 or 0.3.4)")
set_property(CACHE FW_BACKPORT_ENGINE_VERSION PROPERTY STRINGS "0.3.6-test9" "0.3.5-test8" "0.3.5-test7" "0.3.5-test5" "0.3.5-test4" "0.3.4")

# This platform's release file: Windows, Linux or macOS, and the architecture.
if(WIN32)
    set(_engine_os "windows")
elseif(APPLE)
    set(_engine_os "macos")
    set(_engine_arch "${CMAKE_SYSTEM_PROCESSOR}")
    if(CMAKE_OSX_ARCHITECTURES)
        list(LENGTH CMAKE_OSX_ARCHITECTURES _n_arch)
        if(_n_arch EQUAL 1)
            set(_engine_arch "${CMAKE_OSX_ARCHITECTURES}")
        else()
            set(_engine_arch "universal")
        endif()
    endif()
    if(_engine_arch STREQUAL "aarch64")
        set(_engine_arch "arm64")
    elseif(_engine_arch STREQUAL "AMD64")
        set(_engine_arch "x86_64")
    endif()
elseif(UNIX)
    set(_engine_os "linux")
    set(_engine_arch "${CMAKE_SYSTEM_PROCESSOR}")
    if(_engine_arch STREQUAL "AMD64" OR _engine_arch STREQUAL "amd64")
        set(_engine_arch "x86_64")
    endif()
else()
    set(_engine_os "other")
endif()

set(_engine_asset "")
set(FW_BACKPORT_ENGINE_SHA256 "")
if(FW_BACKPORT_ENGINE_VERSION STREQUAL "0.3.6-test9")
    set(_engine_tag "testing-0.3.6-test9")
    set(FW_BACKPORT_ENGINE_REVISION "3e08eda5-29ef078fd3")
    set(FW_BACKPORT_ENGINE_TESTING ON)
    if(_engine_os STREQUAL "windows")
        set(FW_BACKPORT_ENGINE_SHA256 "b54fc75fc88fbe29b9cccec4ebf875087eb092128aa6f80ed28216cb6cd6396a")
        set(_engine_asset "PS5BackportGUI-0.3.6-test9.exe")
    elseif(_engine_os STREQUAL "linux" AND _engine_arch STREQUAL "x86_64")
        set(FW_BACKPORT_ENGINE_SHA256 "2c349bcb216f1ef0ac0aee91f9057d8a04f6f0119a9437c51cf53048f23d87e7")
        set(_engine_asset "PS5BackportGUI-0.3.6-test9-linux-x86_64.tar.gz")
        set(_engine_top "PS5BackportGUI-0.3.6-test9-linux-x86_64")
    elseif(_engine_os STREQUAL "macos" AND _engine_arch STREQUAL "arm64")
        set(FW_BACKPORT_ENGINE_SHA256 "da290f8eae1ecbc57bef65d9916aeffac36cc6fcdb939e6f94aa0e3dec28699d")
        set(_engine_asset "PS5BackportGUI-0.3.6-test9-macos-arm64.zip")
    elseif(_engine_os STREQUAL "macos" AND _engine_arch STREQUAL "x86_64")
        set(FW_BACKPORT_ENGINE_SHA256 "1a8785b9f06d35e9026689031592e9c167f060c6b38f864ca0d774a1e5700db1")
        set(_engine_asset "PS5BackportGUI-0.3.6-test9-macos-x86_64.zip")
    endif()
elseif(FW_BACKPORT_ENGINE_VERSION STREQUAL "0.3.5-test8")
    set(_engine_tag "testing-0.3.5-test8")
    set(FW_BACKPORT_ENGINE_REVISION "3e08eda5-69525da297")
    set(FW_BACKPORT_ENGINE_TESTING ON)
    if(_engine_os STREQUAL "windows")
        set(FW_BACKPORT_ENGINE_SHA256 "dbed62479e22bccffa5f17ae675055aa6855afc60ecd49d76983de2bc0d0a44b")
        set(_engine_asset "PS5BackportGUI-0.3.5-test8.exe")
    elseif(_engine_os STREQUAL "linux" AND _engine_arch STREQUAL "x86_64")
        set(FW_BACKPORT_ENGINE_SHA256 "7293b26e28c29262d635ec4ad6ceec7532afbfbde9ed7cc13977ed49eb881a5c")
        set(_engine_asset "PS5BackportGUI-0.3.5-test8-linux-x86_64.tar.gz")
        set(_engine_top "PS5BackportGUI-0.3.5-test8-linux-x86_64")
    elseif(_engine_os STREQUAL "macos" AND _engine_arch STREQUAL "arm64")
        set(FW_BACKPORT_ENGINE_SHA256 "bd8623eb40f3eb4062a3b758c037cb26a3492e2051753c744808e1185b32ac49")
        set(_engine_asset "PS5BackportGUI-0.3.5-test8-macos-arm64.zip")
    elseif(_engine_os STREQUAL "macos" AND _engine_arch STREQUAL "x86_64")
        set(FW_BACKPORT_ENGINE_SHA256 "4e42a78f8b5bcc4fe6625600debdaef2eccef4fa0e778bccfc28cb2e8725c452")
        set(_engine_asset "PS5BackportGUI-0.3.5-test8-macos-x86_64.zip")
    endif()
elseif(FW_BACKPORT_ENGINE_VERSION STREQUAL "0.3.5-test7")
    set(_engine_tag "testing-0.3.5-test7")
    set(FW_BACKPORT_ENGINE_REVISION "3e08eda5-69525da297")
    set(FW_BACKPORT_ENGINE_TESTING ON)
    if(_engine_os STREQUAL "windows")
        set(FW_BACKPORT_ENGINE_SHA256 "a629787b7983c48f3a4c944a4eb905bedbdadda0cc4d4b9c0a394e84b59f3ff4")
        set(_engine_asset "PS5BackportGUI-0.3.5-test7.exe")
    elseif(_engine_os STREQUAL "linux" AND _engine_arch STREQUAL "x86_64")
        set(FW_BACKPORT_ENGINE_SHA256 "bcc424fa959b604f6cded4d429d0a6b1644f39e0ad14aa4795897f6b1ddec2b5")
        set(_engine_asset "PS5BackportGUI-0.3.5-test7-linux-x86_64.tar.gz")
        set(_engine_top "PS5BackportGUI-0.3.5-test7-linux-x86_64")
    elseif(_engine_os STREQUAL "macos" AND _engine_arch STREQUAL "arm64")
        set(FW_BACKPORT_ENGINE_SHA256 "445af761654a2a76f306bbd2c29e576bfbf0804b2f27b5a8ddad39d2f146db9a")
        set(_engine_asset "PS5BackportGUI-0.3.5-test7-macos-arm64.zip")
    elseif(_engine_os STREQUAL "macos" AND _engine_arch STREQUAL "x86_64")
        set(FW_BACKPORT_ENGINE_SHA256 "52387fa63b411808c04ae3661b130e0b250fe48738a5295bf0ee8a4c702d2b72")
        set(_engine_asset "PS5BackportGUI-0.3.5-test7-macos-x86_64.zip")
    endif()
elseif(FW_BACKPORT_ENGINE_VERSION STREQUAL "0.3.5-test5")
    set(_engine_tag "testing-0.3.5-test5")
    set(FW_BACKPORT_ENGINE_REVISION "3e08eda5-19422409a6")
    set(FW_BACKPORT_ENGINE_TESTING ON)
    if(_engine_os STREQUAL "windows")
        set(FW_BACKPORT_ENGINE_SHA256 "f6bdf991db9934671a478e9a34096b276442b4b25e81fce615f30c63434abc04")
        set(_engine_asset "PS5BackportGUI-0.3.5-test5.exe")
    elseif(_engine_os STREQUAL "linux" AND _engine_arch STREQUAL "x86_64")
        set(FW_BACKPORT_ENGINE_SHA256 "3698b7e6ca8199c9191cd77a2eb99979c971767ed2105ae9c3ca4f295148086c")
        set(_engine_asset "PS5BackportGUI-0.3.5-test5-linux-x86_64.tar.gz")
        set(_engine_top "PS5BackportGUI-0.3.5-test5-linux-x86_64")
    elseif(_engine_os STREQUAL "macos" AND _engine_arch STREQUAL "arm64")
        set(FW_BACKPORT_ENGINE_SHA256 "56839d27557f6e7592097ab920e4960e7047fcd783f0b4943f96af2cf8667b11")
        set(_engine_asset "PS5BackportGUI-0.3.5-test5-macos-arm64.zip")
    elseif(_engine_os STREQUAL "macos" AND _engine_arch STREQUAL "x86_64")
        set(FW_BACKPORT_ENGINE_SHA256 "dd80b284eac6bc54f21c16e70803ffd1d43e87ee5cd70070e10bad0b068fabc3")
        set(_engine_asset "PS5BackportGUI-0.3.5-test5-macos-x86_64.zip")
    endif()
elseif(FW_BACKPORT_ENGINE_VERSION STREQUAL "0.3.5-test4")
    set(_engine_tag "v0.3.5-test4")
    set(FW_BACKPORT_ENGINE_REVISION "3e08eda5-19422409a6")
    set(FW_BACKPORT_ENGINE_TESTING ON)
    if(_engine_os STREQUAL "windows")
        set(FW_BACKPORT_ENGINE_SHA256 "68d09ea57cdcea8676d297e01ef2ce55a270184982fbc8dbd1657cf1addde6f4")
        set(_engine_asset "PS5BackportGUI-0.3.5-test4.exe")
    endif()
elseif(FW_BACKPORT_ENGINE_VERSION STREQUAL "0.3.4")
    set(_engine_tag "early-testing-beta-0.3.4")
    set(FW_BACKPORT_ENGINE_REVISION "3e08eda5-914d90065d")
    set(FW_BACKPORT_ENGINE_TESTING OFF)
    if(_engine_os STREQUAL "windows")
        set(FW_BACKPORT_ENGINE_SHA256 "cf8eaa884f087a78f57ba1ae32cb28231393e622a0626a42ef4f1bd00804cf42")
        set(_engine_asset "PS5BackportGUI-0.3.4.exe")
    endif()
else()
    message(FATAL_ERROR "FW_BACKPORT_ENGINE_VERSION must be 0.3.6-test9, 0.3.5-test8, 0.3.5-test7, 0.3.5-test5, 0.3.5-test4 or 0.3.4, not \"${FW_BACKPORT_ENGINE_VERSION}\"")
endif()
if(_engine_asset)
    set(FW_BACKPORT_ENGINE_URL "https://github.com/kerrdec97/PS5-Backport-GUI/releases/download/${_engine_tag}/${_engine_asset}")
endif()
if(FW_BACKPORT_ENGINE_TESTING)
    set(_engine_testing 1)
else()
    set(_engine_testing 0)
endif()
target_compile_definitions(fw_app_lib PUBLIC
    "FW_BACKPORT_ENGINE_VERSION_STR=\"${FW_BACKPORT_ENGINE_VERSION}\""
    "FW_BACKPORT_ENGINE_REVISION_STR=\"${FW_BACKPORT_ENGINE_REVISION}\""
    FW_BACKPORT_ENGINE_TESTING=${_engine_testing})
set(FW_BACKPORT_ENGINE_EXE "" CACHE FILEPATH "Local copy of this platform's PS5 Backport ${FW_BACKPORT_ENGINE_VERSION} release file (Windows .exe, Linux .tar.gz, macOS .zip) to bundle")
option(FW_FETCH_BACKPORT_ENGINE "Download the pinned PS5 Backport engine release when no local copy is given" OFF)

set(_engine_dir "${PROJECT_BINARY_DIR}/bin/engines/backport")
set(_engine_src "")
if(NOT _engine_asset)
    if(FW_BACKPORT_ENGINE_EXE OR FW_FETCH_BACKPORT_ENGINE)
        message(WARNING "PS5 Backport engine ${FW_BACKPORT_ENGINE_VERSION} has no release file for ${_engine_os} ${_engine_arch} "
                        "(0.3.6-test9, 0.3.5-test8, test7 and test5 have Windows, Linux x86_64, macOS arm64 and macOS x86_64; build one macOS architecture at a time): not bundled")
    endif()
elseif(FW_BACKPORT_ENGINE_EXE)
    set(_engine_src "${FW_BACKPORT_ENGINE_EXE}")
elseif(FW_FETCH_BACKPORT_ENGINE)
    set(_engine_src "${CMAKE_BINARY_DIR}/_deps/backport-engine/${_engine_asset}")
    if(NOT EXISTS "${_engine_src}")
        message(STATUS "Downloading the PS5 Backport engine ${FW_BACKPORT_ENGINE_VERSION} (${_engine_asset})")
        file(DOWNLOAD "${FW_BACKPORT_ENGINE_URL}" "${_engine_src}"
             EXPECTED_HASH SHA256=${FW_BACKPORT_ENGINE_SHA256} SHOW_PROGRESS STATUS _dl)
        list(GET _dl 0 _dl_code)
        if(NOT _dl_code EQUAL 0)
            file(REMOVE "${_engine_src}")
            message(FATAL_ERROR "Could not download the PS5 Backport engine: ${_dl}")
        endif()
    endif()
endif()

set(FW_BACKPORT_ENGINE_BUNDLED OFF)
if(_engine_src)
    if(NOT EXISTS "${_engine_src}")
        message(FATAL_ERROR "FW_BACKPORT_ENGINE_EXE does not exist: ${_engine_src}")
    endif()
    # A local copy replaced in place re-runs configure, and with it the
    # SHA-256 check below (the copy step alone would bundle any file).
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_engine_src}")
    file(SHA256 "${_engine_src}" _engine_hash)
    if(NOT _engine_hash STREQUAL FW_BACKPORT_ENGINE_SHA256)
        if(NOT FW_BACKPORT_ENGINE_EXE)
            file(REMOVE "${_engine_src}") # a damaged earlier download: fetched again by the next configure
        endif()
        message(FATAL_ERROR "The PS5 Backport engine does not match the pinned SHA-256 "
                            "(${_engine_hash} instead of ${FW_BACKPORT_ENGINE_SHA256}).")
    endif()
    set(FW_BACKPORT_ENGINE_BUNDLED ON)
    # bin/engines/backport/.fw-engine-sha256: the checked SHA-256, one line of
    # lowercase hex (packaging/make-release-unix.sh reads it), on every platform.
    if(_engine_os STREQUAL "windows")
        set(_engine_dst "${_engine_dir}/PS5BackportGUI.exe")
        set(_engine_sha_src "${CMAKE_BINARY_DIR}/_deps/backport-engine/fw-engine-sha256")
        string(TOLOWER "${FW_BACKPORT_ENGINE_SHA256}" _sha_lower)
        file(WRITE "${_engine_sha_src}.new" "${_sha_lower}\n")
        file(COPY_FILE "${_engine_sha_src}.new" "${_engine_sha_src}" ONLY_IF_DIFFERENT)
        file(REMOVE "${_engine_sha_src}.new")
        add_custom_command(OUTPUT "${_engine_dst}" "${_engine_dir}/.fw-engine-sha256"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_engine_dir}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_engine_src}" "${_engine_dst}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_engine_sha_src}" "${_engine_dir}/.fw-engine-sha256"
            DEPENDS "${_engine_src}" "${_engine_sha_src}"
            COMMENT "Bundling the PS5 Backport engine ${FW_BACKPORT_ENGINE_VERSION}")
    else()
        # Unpacked at build time by BackportEngineUnpack.cmake: the old folder
        # goes first, then the archive is unpacked into a staging folder and
        # moved in. .fw-engine-sha256 (written last) is the output: a
        # half-unpacked folder never counts as bundled.
        set(_engine_dst "${_engine_dir}/.fw-engine-sha256")
        add_custom_command(OUTPUT "${_engine_dst}"
            COMMAND ${CMAKE_COMMAND} "-DARCHIVE=${_engine_src}" "-DDEST=${_engine_dir}"
                    "-DSTAGE=${CMAKE_BINARY_DIR}/_deps/backport-engine-unpack" "-DOS=${_engine_os}"
                    "-DTOP=${_engine_top}" "-DSHA256=${FW_BACKPORT_ENGINE_SHA256}"
                    -P "${CMAKE_CURRENT_LIST_DIR}/BackportEngineUnpack.cmake"
            DEPENDS "${_engine_src}" "${CMAKE_CURRENT_LIST_DIR}/BackportEngineUnpack.cmake"
            COMMENT "Unpacking the PS5 Backport engine ${FW_BACKPORT_ENGINE_VERSION} (${_engine_asset})")
    endif()
    add_custom_target(fw_backport_engine ALL DEPENDS "${_engine_dst}")
    message(STATUS "PS5 Backport engine ${FW_BACKPORT_ENGINE_VERSION}: bundled (${_engine_src})")
else()
    # Nothing an earlier configure bundled may stay behind.
    if(_engine_os STREQUAL "windows")
        file(REMOVE "${_engine_dir}/PS5BackportGUI.exe" "${_engine_dir}/.fw-engine-sha256")
    else()
        file(REMOVE_RECURSE "${_engine_dir}")
    endif()
    message(STATUS "PS5 Backport engine: not bundled (set FW_BACKPORT_ENGINE_EXE or FW_FETCH_BACKPORT_ENGINE=ON)")
endif()
