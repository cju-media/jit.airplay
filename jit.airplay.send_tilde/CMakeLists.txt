# NOTE: the Max SDK's pretarget script derives the Max object name from THIS
# DIRECTORY'S NAME (not from any project() call here) - it replaces a trailing
# "_tilde" with "~", so the folder must be named "jit.airplay.send_tilde"
# for the built external to come out as "jit.airplay.send~.mxo".

set(MIN_API_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../min-api)
# The package directory is defined by the top-level CMakeLists; fall back to a
# sensible local path if this project is ever configured on its own.
if(NOT DEFINED C74_EXTERNALS_DIR)
    set(C74_EXTERNALS_DIR "${CMAKE_CURRENT_BINARY_DIR}/../jit.airplay/externals")
endif()
set(C74_LIBRARY_OUTPUT_DIRECTORY "${C74_EXTERNALS_DIR}")
include(${MIN_API_DIR}/script/min-pretarget.cmake)

# ---------------------------------------------------------------------------
# Go c-archive bridge (third_party/doubletake/bridge).
#
# Unlike the receive side - which links a vendored C library directly - the
# send side's protocol layer is Go, compiled to a static archive with a C ABI.
# See prototype/airplay-send-spike/FINDINGS.md for why: client-side FairPlay
# SAP and SRP-6a pairing have no equivalent in the vendored UxPlay code, and a
# hand-port of them would fail silently and be near-undebuggable. Building them
# as an archive keeps the exact bytes that were validated against real hardware.
# ---------------------------------------------------------------------------
find_program(GO_EXECUTABLE go REQUIRED
    HINTS /opt/homebrew/bin /usr/local/go/bin /usr/local/bin
    DOC "Go toolchain, required to build the AirPlay sender protocol bridge")

set(BRIDGE_SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/doubletake)
set(BRIDGE_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/go)
set(BRIDGE_LIB ${BRIDGE_OUT_DIR}/libairplaysend.a)
set(BRIDGE_HDR ${BRIDGE_OUT_DIR}/libairplaysend.h)

# Re-run the Go build whenever any Go source changes. Globbing at configure
# time is normally discouraged, but the vendored tree is a pinned snapshot that
# only changes when it is deliberately re-vendored, so the usual "new file
# won't be noticed" hazard doesn't really apply here.
file(GLOB_RECURSE BRIDGE_GO_SOURCES CONFIGURE_DEPENDS
    ${BRIDGE_SRC_DIR}/bridge/*.go
    ${BRIDGE_SRC_DIR}/internal/*.go
    ${BRIDGE_SRC_DIR}/go.mod
    ${BRIDGE_SRC_DIR}/go.sum
)

add_custom_command(
    OUTPUT ${BRIDGE_LIB} ${BRIDGE_HDR}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${BRIDGE_OUT_DIR}
    COMMAND ${CMAKE_COMMAND} -E env
            CGO_ENABLED=1
            "CGO_CFLAGS=-mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}"
            ${GO_EXECUTABLE} build -buildmode=c-archive
            -o ${BRIDGE_LIB} ./bridge
    WORKING_DIRECTORY ${BRIDGE_SRC_DIR}
    DEPENDS ${BRIDGE_GO_SOURCES}
    COMMENT "Building AirPlay sender protocol bridge (Go c-archive)"
    VERBATIM
)
add_custom_target(airplay_send_bridge DEPENDS ${BRIDGE_LIB} ${BRIDGE_HDR})

set(SOURCE_FILES source/jit.airplay.send_tilde.cpp)
add_library(${PROJECT_NAME} MODULE ${SOURCE_FILES})
add_dependencies(${PROJECT_NAME} airplay_send_bridge)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${MIN_API_DIR}/include
    ${C74_INCLUDES}
    ${BRIDGE_OUT_DIR}      # generated libairplaysend.h
)

target_link_libraries(${PROJECT_NAME} PUBLIC
    ${BRIDGE_LIB}
    # The Go runtime's net/crypto packages pull these in: Security and
    # CoreFoundation for the system trust store, resolv for DNS.
    "-framework Security"
    "-framework CoreFoundation"
    resolv
    # VideoToolbox H.264 encode of the incoming Jitter matrix / GL texture.
    "-framework VideoToolbox"
    "-framework CoreMedia"
    "-framework CoreVideo"
    # vImage, for the per-frame ARGB->BGRA channel swap on the main thread.
    "-framework Accelerate"
)

include(${MIN_API_DIR}/script/min-posttarget.cmake)
