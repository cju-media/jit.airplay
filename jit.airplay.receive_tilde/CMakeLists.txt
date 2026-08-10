# NOTE: the Max SDK's pretarget script derives the Max object name from THIS
# DIRECTORY'S NAME (not from any project() call here) - it replaces a trailing
# "_tilde" with "~", so the folder must be named "jit.airplay.receive_tilde"
# for the built external to come out as "jit.airplay.receive~.mxo".

set(MIN_API_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../min-api)
# The package directory is defined by the top-level CMakeLists; fall back to a
# sensible local path if this project is ever configured on its own.
if(NOT DEFINED C74_EXTERNALS_DIR)
    set(C74_EXTERNALS_DIR "${CMAKE_CURRENT_BINARY_DIR}/../jit.airplay/externals")
endif()
set(C74_LIBRARY_OUTPUT_DIRECTORY "${C74_EXTERNALS_DIR}")
include(${MIN_API_DIR}/script/min-pretarget.cmake)

# vendored UxPlay protocol layer (see third_party/uxplay-raop/CMakeLists.txt
# and THIRD_PARTY_NOTICES.md), shared with the prototype/airplay-spike/ CLI
# spike this external's pipeline was proven against.
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../third_party/uxplay-raop uxplay-raop-build)

# fdk-aac for AAC-ELD decode, in place of AudioToolbox's AudioConverter -
# AudioConverter applies priming/edge effects on every single
# FillComplexBuffer call regardless of reset, which is fundamentally at
# odds with decoding one small AAC-ELD packet at a time as they arrive
# (produced audible artifacts at every packet boundary). fdk-aac's
# aacDecoder_Fill/aacDecoder_DecodeFrame pair is meant to be fed exactly
# this way with a single persistent decoder instance and no per-call reset -
# same approach obs-airplay uses for the same format.
find_package(PkgConfig REQUIRED)
set(ENV{PKG_CONFIG_PATH} "/opt/homebrew/opt/fdk-aac/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
pkg_check_modules(FDKAAC REQUIRED IMPORTED_TARGET fdk-aac)

set(SOURCE_FILES source/jit.airplay.receive_tilde.cpp)
add_library(${PROJECT_NAME} MODULE ${SOURCE_FILES})

target_include_directories(${PROJECT_NAME} PRIVATE
    ${MIN_API_DIR}/include
    ${C74_INCLUDES}
)

target_link_libraries(${PROJECT_NAME} PUBLIC
    uxplay_raop
    PkgConfig::FDKAAC
    "-framework VideoToolbox"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework CoreFoundation"
)

include(${MIN_API_DIR}/script/min-posttarget.cmake)
