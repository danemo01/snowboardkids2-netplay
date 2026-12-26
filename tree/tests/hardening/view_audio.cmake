# Exercise the same generated audio microcode as the game, with the builder's own US ROM.
add_executable(sk2-view-audio-test tests/hardening/view_audio.cpp src/game/view_audio.cpp rsp/aspMain.cpp)
target_include_directories(sk2-view-audio-test PRIVATE
    $<TARGET_PROPERTY:sk2-frame-step-test,INCLUDE_DIRECTORIES>
    lib/N64ModernRuntime/librecomp/include lib/N64ModernRuntime/N64Recomp/include)
target_compile_definitions(sk2-view-audio-test PRIVATE SK2_AUDIO_ROM="${CMAKE_SOURCE_DIR}/snowboardkids2.z64")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64")
    target_compile_options(sk2-view-audio-test PRIVATE -march=nehalem -fno-strict-aliasing)
endif()
list(APPEND SK2_HARDENING_TESTS sk2-view-audio-test)
