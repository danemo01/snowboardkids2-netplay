# Loaded by the game's project() on every configure, including automatic regeneration.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/VERSION")
file(READ "${CMAKE_CURRENT_LIST_DIR}/VERSION" sk2_release_version)
string(STRIP "${sk2_release_version}" sk2_release_version)
if(NOT sk2_release_version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+(-[0-9A-Za-z.-]+)?$")
    message(FATAL_ERROR "Invalid release VERSION: ${sk2_release_version}")
endif()
set(ENV{GAME_VERSION} "${sk2_release_version}")
