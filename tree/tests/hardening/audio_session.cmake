# Audio of a rollback session: the session fixtures of tests/frame_step.cpp with an audio source and a recording device.
# tests/hardening/audio_session.cpp includes tests/frame_step.cpp, so the program is built from the sources and include
# directories of sk2-frame-step-test, whatever they are, with that one file replaced.
get_target_property(SK2_AUDIO_SESSION_SOURCES sk2-frame-step-test SOURCES)
list(REMOVE_ITEM SK2_AUDIO_SESSION_SOURCES tests/frame_step.cpp)
add_executable(sk2-audio-session-test tests/hardening/audio_session.cpp ${SK2_AUDIO_SESSION_SOURCES})
target_include_directories(sk2-audio-session-test PRIVATE $<TARGET_PROPERTY:sk2-frame-step-test,INCLUDE_DIRECTORIES>)
target_compile_definitions(sk2-audio-session-test PRIVATE
    SK2_AU_TAPE_TOOL="${CMAKE_SOURCE_DIR}/scripts/make-input-tape.py"
    SK2_AU_COMPARE_TOOL="${CMAKE_SOURCE_DIR}/scripts/compare-audio-trace.py")
target_link_libraries(sk2-audio-session-test PRIVATE Threads::Threads)
list(APPEND SK2_HARDENING_TESTS sk2-audio-session-test)
if(WIN32)
    target_link_libraries(sk2-audio-session-test PRIVATE ws2_32)
endif()
