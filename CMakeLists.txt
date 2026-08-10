cmake_minimum_required(VERSION 3.19)

# Homebrew's openssl/libplist (used by third_party/uxplay-raop) on Apple
# Silicon are arm64-only. The Max SDK's pretarget script defaults
# CMAKE_OSX_ARCHITECTURES to x86_64 when unset, which would fail to link
# against them, so pin to the native arch before any project() call happens
# (including the one inside min-pretarget.cmake) - same fix jit.rtmp's root
# CMakeLists.txt uses for the same reason.
if(APPLE AND NOT CMAKE_OSX_ARCHITECTURES)
    execute_process(COMMAND uname -m OUTPUT_VARIABLE HOST_ARCH OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(CMAKE_OSX_ARCHITECTURES "${HOST_ARCH}" CACHE STRING "Build architecture" FORCE)
endif()

project(jit-airplay NONE)

# ---------------------------------------------------------------------------
# Max package layout
#
# Everything a Max package needs is assembled under build/<package name>/, so
# that one directory *is* the package and can be symlinked straight into
# ~/Documents/Max 9/Packages/. Previously the externals landed in
# build/externals and each project was wired into Max differently (some
# symlinked, some copied by hand after every build, which meant a stale .mxo
# was always one forgotten copy away).
#
#   build/jit.airplay/
#     externals/   <- built .mxo files land here
#     patchers/    -> ../../patchers   (symlink, so edits are live)
#     docs/        -> ../../docs       (symlink, when present)
#     support/     <- created at runtime; see the note in README
#
# Link it into Max with:
#   ln -s "$(pwd)/build/jit.airplay" ~/Documents/"Max 9"/Packages/jit.airplay
# ---------------------------------------------------------------------------
set(C74_PACKAGE_NAME "jit.airplay")
set(C74_PACKAGE_DIR  "${CMAKE_BINARY_DIR}/${C74_PACKAGE_NAME}")
set(C74_EXTERNALS_DIR "${C74_PACKAGE_DIR}/externals")

file(MAKE_DIRECTORY "${C74_EXTERNALS_DIR}")

# Symlink rather than copy the authored folders: a copy goes stale the moment
# a patcher is edited, and these are the files most likely to be edited while
# Max is open.
foreach(_authored patchers docs extras help media init)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_authored}")
        file(CREATE_LINK
            "${CMAKE_CURRENT_SOURCE_DIR}/${_authored}"
            "${C74_PACKAGE_DIR}/${_authored}"
            SYMBOLIC)
    endif()
endforeach()

# Max reads this for the package's name/description in the package browser.
file(WRITE "${C74_PACKAGE_DIR}/package-info.json"
"{
\t\"name\": \"jit.airplay\",
\t\"version\": \"0.1.0\",
\t\"author\": \"Cameron Johnston\",
\t\"description\": \"Send and receive AirPlay screen mirroring as Jitter matrices and MSP audio.\",
\t\"tags\": [\"jitter\", \"video\", \"audio\", \"airplay\", \"network\"]
}
")

add_subdirectory(jit.airplay.receive_tilde)
add_subdirectory(jit.airplay.send_tilde)
