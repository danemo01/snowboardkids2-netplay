# The guest-visible audio queue of frame-step mode (ultramodern/logical_audio.hpp) alone: plain arithmetic against a model
# of the game's buffer sizing, and the checkpoint domain's round trip. No runtime, no SDL.
add_executable(sk2-logical-audio-test tests/hardening/logical_audio.cpp)
target_include_directories(sk2-logical-audio-test PRIVATE $<TARGET_PROPERTY:sk2-frame-step-test,INCLUDE_DIRECTORIES>)
list(APPEND SK2_HARDENING_TESTS sk2-logical-audio-test)
