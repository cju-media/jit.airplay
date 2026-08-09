# Vendored UxPlay AirPlay/RAOP protocol layer (see THIRD_PARTY_NOTICES.md for
# license breakdown), built as a static library. Shared by both the CLI
# spike (prototype/airplay-spike/) and the real Max external
# (jit.airplay.receive_tilde/) so the file list only lives in one place.
#
# Dynamically links openssl/libplist via pkg-config - fine for local dev
# builds; revisit (static linking, like UxPlay's own lib/CMakeLists.txt does
# on Apple) before distributing a built external to anyone else's machine.

if(NOT APPLE)
    message(FATAL_ERROR "third_party/uxplay-raop's CMakeLists.txt currently only targets macOS (dns_sd.h).")
endif()

find_package(PkgConfig REQUIRED)
set(ENV{PKG_CONFIG_PATH} "/opt/homebrew/opt/libplist/lib/pkgconfig:/opt/homebrew/opt/openssl@3/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
pkg_check_modules(PLIST REQUIRED IMPORTED_TARGET libplist-2.0)
pkg_check_modules(OPENSSL REQUIRED IMPORTED_TARGET openssl)

file(GLOB UXPLAY_RAOP_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/*.c)
list(APPEND UXPLAY_RAOP_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/playfair/hand_garble.c
    ${CMAKE_CURRENT_SOURCE_DIR}/playfair/modified_md5.c
    ${CMAKE_CURRENT_SOURCE_DIR}/playfair/omg_hax.c
    ${CMAKE_CURRENT_SOURCE_DIR}/playfair/playfair.c
    ${CMAKE_CURRENT_SOURCE_DIR}/playfair/sap_hash.c
    ${CMAKE_CURRENT_SOURCE_DIR}/llhttp/api.c
    ${CMAKE_CURRENT_SOURCE_DIR}/llhttp/http.c
    ${CMAKE_CURRENT_SOURCE_DIR}/llhttp/llhttp.c
)

add_library(uxplay_raop STATIC ${UXPLAY_RAOP_SOURCES})
target_include_directories(uxplay_raop PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/playfair
    ${CMAKE_CURRENT_SOURCE_DIR}/llhttp
)
target_link_libraries(uxplay_raop PUBLIC
    PkgConfig::PLIST
    PkgConfig::OPENSSL
    pthread
)
