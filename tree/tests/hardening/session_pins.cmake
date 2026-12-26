# The session pins through the real exports: src/game/recomp_api.cpp is compiled as it is, with the main executable's
# include directories and the compile requirements (not the code) of the libraries it uses; every host service it reads is
# a recording fake in the test source. $<COMPILE_ONLY:...> needs CMake 3.27.
if(CMAKE_VERSION VERSION_LESS 3.27)
    message(STATUS "sk2-session-pins-test skipped: it needs CMake 3.27 or newer")
    return()
endif()
add_executable(sk2-session-pins-test
    tests/hardening/session_pins.cpp
    src/game/recomp_api.cpp)
target_include_directories(sk2-session-pins-test PRIVATE
    $<TARGET_PROPERTY:SnowboardKids2Recompiled,INCLUDE_DIRECTORIES>)
target_compile_options(sk2-session-pins-test PRIVATE -fno-strict-aliasing -fms-extensions)
target_link_libraries(sk2-session-pins-test PRIVATE
    $<COMPILE_ONLY:recompui> $<COMPILE_ONLY:recompinput> $<COMPILE_ONLY:librecomp> $<COMPILE_ONLY:ultramodern> $<COMPILE_ONLY:rt64>
    Threads::Threads)
list(APPEND SK2_HARDENING_TESTS sk2-session-pins-test)
