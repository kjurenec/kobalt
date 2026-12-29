# Run with the desktop suite, which already builds the Kindle window.
include("${KOBALT_ROOT}/src/hosts/kindle/google_drive/google_drive.cmake")
function(kobalt_add_drive_test name source)
    add_executable(kobalt-drive-${name}-tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/${source}" ${ARGN})
    set_target_properties(kobalt-drive-${name}-tests PROPERTIES AUTOMOC ON)
    target_link_libraries(kobalt-drive-${name}-tests PRIVATE kobalt_google_drive
        kobalt_drive_crypto Qt6::Test)
    target_compile_options(kobalt-drive-${name}-tests PRIVATE -Wall -Wextra -Werror)
    add_dependencies(kobalt-tests kobalt-drive-${name}-tests)
endfunction()
kobalt_add_drive_test(client client_test.cpp)
kobalt_add_regression(desktop.libraryDriveClient "$<TARGET_FILE:kobalt-drive-client-tests>"
    "" 30 "platform;integration")
kobalt_add_drive_test(sync sync_test.cpp)
kobalt_add_regression(desktop.libraryDriveSync "$<TARGET_FILE:kobalt-drive-sync-tests>"
    "" 30 "platform;integration")
