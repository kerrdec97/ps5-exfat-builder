# cmake -DARCHIVE=<release file> -DDEST=<bin/engines/backport> -DSTAGE=<temp folder>
#       -DOS=linux|macos [-DTOP=<top folder of the .tar.gz>] -DSHA256=<hex> -P BackportEngineUnpack.cmake
#
# Unpacks the PS5 Backport engine release for Linux (.tar.gz: one top folder
# holding Deckerr97BackportGuiBeta/, BUILD_INFO.json, THIRD_PARTY_NOTICES.txt,
# licenses/) or macOS (.zip made with `ditto -c -k --keepParent`:
# Deckerr97BackportGuiBeta.app) into DEST, which is replaced as a whole. The
# hash was checked at configure time (BackportEngine.cmake). Symbolic links
# and the executable bits are kept: libarchive (cmake -E tar) on Linux, ditto
# on macOS (it also keeps the bundle's extended attributes and its ad-hoc
# signature intact). DEST/.fw-engine-sha256 (the checked SHA-256 of the
# archive, one line of lowercase hex; read by packaging/make-release-unix.sh)
# is written last: it is the build step's output, so a half-unpacked folder
# never counts as bundled.

foreach(v ARCHIVE DEST STAGE OS SHA256)
    if(NOT DEFINED ${v} OR "${${v}}" STREQUAL "")
        message(FATAL_ERROR "BackportEngineUnpack.cmake: ${v} is not set")
    endif()
endforeach()

file(REMOVE_RECURSE "${STAGE}" "${DEST}")
file(MAKE_DIRECTORY "${STAGE}")

if(OS STREQUAL "macos")
    find_program(_ditto ditto PATHS /usr/bin NO_DEFAULT_PATH)
    if(_ditto)
        execute_process(COMMAND "${_ditto}" -x -k "${ARCHIVE}" "${STAGE}" RESULT_VARIABLE _rc)
    else()
        execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xf "${ARCHIVE}" WORKING_DIRECTORY "${STAGE}" RESULT_VARIABLE _rc)
    endif()
else()
    execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xf "${ARCHIVE}" WORKING_DIRECTORY "${STAGE}" RESULT_VARIABLE _rc)
endif()
if(NOT _rc EQUAL 0)
    file(REMOVE_RECURSE "${STAGE}")
    message(FATAL_ERROR "Could not unpack ${ARCHIVE} (${_rc})")
endif()

get_filename_component(_parent "${DEST}" DIRECTORY)
file(MAKE_DIRECTORY "${_parent}")
if(OS STREQUAL "macos")
    set(_app "${STAGE}/Deckerr97BackportGuiBeta.app")
    if(NOT IS_DIRECTORY "${_app}")
        file(REMOVE_RECURSE "${STAGE}")
        message(FATAL_ERROR "${ARCHIVE} holds no Deckerr97BackportGuiBeta.app at its top")
    endif()
    file(MAKE_DIRECTORY "${DEST}")
    file(RENAME "${_app}" "${DEST}/Deckerr97BackportGuiBeta.app")
    set(_program "${DEST}/Deckerr97BackportGuiBeta.app/Contents/MacOS/Deckerr97BackportGuiBeta")
else()
    if(NOT TOP OR NOT IS_DIRECTORY "${STAGE}/${TOP}")
        file(REMOVE_RECURSE "${STAGE}")
        message(FATAL_ERROR "${ARCHIVE} holds no folder ${TOP} at its top")
    endif()
    file(RENAME "${STAGE}/${TOP}" "${DEST}")
    set(_program "${DEST}/Deckerr97BackportGuiBeta/Deckerr97BackportGuiBeta")
endif()
file(REMOVE_RECURSE "${STAGE}")
if(NOT EXISTS "${_program}" OR IS_DIRECTORY "${_program}")
    message(FATAL_ERROR "The unpacked PS5 Backport engine has no program at ${_program}")
endif()
# The program must be executable whatever the umask was (libarchive applies it).
file(CHMOD "${_program}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
string(TOLOWER "${SHA256}" _sha)
file(WRITE "${DEST}/.fw-engine-sha256" "${_sha}\n")
