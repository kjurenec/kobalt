# Run with the desktop suite, which already builds the Kindle window. The
# pinned Linux image has no OpenSSL headers. Keep the other tests available there.
include("${KOBALT_ROOT}/src/hosts/kindle/google_drive/openssl.cmake")
if(NOT OpenSSL_FOUND)
    message(WARNING "Skipping the Google Drive tests: install the OpenSSL 3 development files")
    return()
endif()
include("${KOBALT_ROOT}/src/hosts/kindle/google_drive/google_drive.cmake")
function(kobalt_add_drive_test name)
    add_executable(kobalt-drive-${name}-tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/${name}_test.cpp" ${ARGN})
    set_target_properties(kobalt-drive-${name}-tests PROPERTIES AUTOMOC ON)
    target_link_libraries(kobalt-drive-${name}-tests PRIVATE kobalt_google_drive
        kobalt_drive_crypto Qt6::Test)
    target_compile_options(kobalt-drive-${name}-tests PRIVATE -Wall -Wextra -Werror)
    add_dependencies(kobalt-tests kobalt-drive-${name}-tests)
endfunction()
kobalt_add_drive_test(client)
kobalt_add_regression(desktop.libraryDriveClient "$<TARGET_FILE:kobalt-drive-client-tests>"
    "" 30 "platform;integration")
kobalt_add_drive_test(sync)
kobalt_add_regression(desktop.libraryDriveSync "$<TARGET_FILE:kobalt-drive-sync-tests>"
    "" 30 "platform;integration")
# The same host sources as the Kindle window tests.
get_target_property(kindle_window_sources kobalt-kindle-window-tests SOURCES)
list(FILTER kindle_window_sources EXCLUDE REGEX "window_test[.]cpp$")
kobalt_add_drive_test(action ${kindle_window_sources}
    "${KOBALT_ROOT}/src/hosts/kindle/google_drive/drive_action.cpp")
target_link_libraries(kobalt-drive-action-tests PRIVATE kobalt-desktop kobalt-core
    kobalt-reader-inputs Qt6::GuiPrivate)
target_include_directories(kobalt-drive-action-tests PRIVATE "${KOBALT_ROOT}/tests")
target_compile_definitions(kobalt-drive-action-tests PRIVATE KOBALT_KINDLE_NATIVE_TESTING
    KOBALT_TEST_ZIP="${KOBALT_TEST_ZIP}")
foreach(check menuNeedsHost hiddenWithoutSetup neverStartsAlone syncAddsBooks explainsProblems
        secondTap pausesForBook exitEndsPausedSync sleepAndExit endsWhileConnecting closesDuringTransfer
        keepsMenuAfterTextSize explainsEmptyFolder explainsSleep tapWhileStopping keepsOtherNotices
        keepsOpenMenu)
    kobalt_add_regression(desktop.libraryDriveAction.${check}
        "$<TARGET_FILE:kobalt-drive-action-tests>" "${check}" 60 "lifecycle;integration")
endforeach()
