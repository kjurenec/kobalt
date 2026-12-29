# Google Drive sync for the Kindle Library. See doc/google-drive.md.
# Signing in needs an RSA signature, which Qt does not offer.
if(CMAKE_CROSSCOMPILING)
    # The package already ships this library for Qt's TLS plugin. The SDK has no
    # OpenSSL headers; see crypto.h.
    add_library(kobalt_drive_crypto INTERFACE)
    target_link_libraries(kobalt_drive_crypto INTERFACE "${qt}/../openssl/lib/libcrypto.so.3")
else()
    if(APPLE AND NOT DEFINED OPENSSL_ROOT_DIR)
        set(OPENSSL_ROOT_DIR /opt/homebrew/opt/openssl@3)
    endif()
    find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
    add_library(kobalt_drive_crypto INTERFACE)
    target_link_libraries(kobalt_drive_crypto INTERFACE OpenSSL::Crypto)
endif()
add_library(kobalt_google_drive STATIC "${CMAKE_CURRENT_LIST_DIR}/drive_client.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/drive_sync.cpp")
set_target_properties(kobalt_google_drive PROPERTIES AUTOMOC OFF POSITION_INDEPENDENT_CODE ON)
target_include_directories(kobalt_google_drive PUBLIC "${KOBALT_ROOT}/src")
target_compile_options(kobalt_google_drive PRIVATE -Wall -Wextra -Werror)
target_link_libraries(kobalt_google_drive PUBLIC Qt6::Network kobalt_support
    PRIVATE kobalt_drive_crypto)
