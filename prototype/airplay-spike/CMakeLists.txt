# Standalone spike (no Max SDK involved) - proves the vendored UxPlay `raop`
# protocol layer can negotiate a real AirPlay mirroring connection and that
# VideoToolbox can decode the delivered H.264 into real pixels, before any
# of this is wired into the actual jit.airplay.receive~ Max external.
#
#   cmake -B build && cmake --build build
#   ./build/airplay-spike --name "jit.airplay spike" --duration 60 --out ./captures

cmake_minimum_required(VERSION 3.19)
project(airplay-spike LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT APPLE)
    message(FATAL_ERROR "This spike targets macOS only (VideoToolbox/dns_sd).")
endif()

# vendored UxPlay protocol layer, as a static library - shared definition,
# see third_party/uxplay-raop/CMakeLists.txt (also used by the real external).
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/uxplay-raop uxplay-raop-build)

# --- the spike executable ---------------------------------------------------
add_executable(airplay-spike main.cpp)
target_link_libraries(airplay-spike PRIVATE
    uxplay_raop
    "-framework VideoToolbox"
    "-framework CoreMedia"
    "-framework CoreVideo"
    "-framework CoreGraphics"
    "-framework ImageIO"
    "-framework CoreFoundation"
    "-framework AudioToolbox"
)
