# ultramodern::input::sample_pads against the guest controller read path of the same file (ultramodern/src/input.cpp
# alone; the frame-step mode flags, the SI message and the checkpoint registry are fakes in the test source).
add_executable(sk2-sample-pads-test
    tests/hardening/sample_pads.cpp
    lib/N64ModernRuntime/ultramodern/src/input.cpp)
target_include_directories(sk2-sample-pads-test PRIVATE
    lib/N64ModernRuntime/ultramodern/include
    lib/N64ModernRuntime/thirdparty
    lib/N64ModernRuntime/thirdparty/concurrentqueue)
target_link_libraries(sk2-sample-pads-test PRIVATE Threads::Threads)
list(APPEND SK2_HARDENING_TESTS sk2-sample-pads-test)
