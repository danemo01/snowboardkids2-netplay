# The host audio reserve policy of a paced rollback session (include/sk2_audio_reserve.hpp) alone: a pure function driven
# with a model of the device queue and of late ticks. No SDL, no runtime.
add_executable(sk2-audio-reserve-test tests/hardening/audio_reserve.cpp)
target_include_directories(sk2-audio-reserve-test PRIVATE include)
list(APPEND SK2_HARDENING_TESTS sk2-audio-reserve-test)
