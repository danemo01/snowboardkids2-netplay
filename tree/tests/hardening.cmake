# Focused fixtures of the hardening patch series; included from the SK2_BUILD_DIAGNOSTIC_TESTS block of CMakeLists.txt.
# Every tests/hardening/*.cmake defines one executable and appends its target name to SK2_HARDENING_TESTS, so a fixture is
# added by dropping two files into tests/hardening/ and no existing test target or source list is touched.
# `sk2-hardening-tests` builds and runs them all.
set(SK2_HARDENING_TESTS "")
file(GLOB SK2_HARDENING_TEST_FILES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/hardening/*.cmake")
list(SORT SK2_HARDENING_TEST_FILES)
foreach(SK2_HARDENING_TEST_FILE IN LISTS SK2_HARDENING_TEST_FILES)
    include("${SK2_HARDENING_TEST_FILE}")
endforeach()
set(SK2_HARDENING_COMMANDS "")
foreach(SK2_HARDENING_TEST IN LISTS SK2_HARDENING_TESTS)
    list(APPEND SK2_HARDENING_COMMANDS COMMAND "$<TARGET_FILE:${SK2_HARDENING_TEST}>")
endforeach()
add_custom_target(sk2-hardening-tests ${SK2_HARDENING_COMMANDS} DEPENDS ${SK2_HARDENING_TESTS})
