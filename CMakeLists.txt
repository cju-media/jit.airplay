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

add_subdirectory(jit.airplay.receive_tilde)
add_subdirectory(jit.airplay.send_tilde)
