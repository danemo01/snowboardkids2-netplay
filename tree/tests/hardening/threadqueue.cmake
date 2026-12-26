# ultramodern's guest thread queues (threadqueue.cpp) alone: insert, pop and remove on queues that live in a fake RDRAM.
add_executable(sk2-threadqueue-test
    tests/hardening/threadqueue.cpp
    lib/N64ModernRuntime/ultramodern/src/threadqueue.cpp)
target_include_directories(sk2-threadqueue-test PRIVATE
    lib/N64ModernRuntime/ultramodern/include
    lib/N64ModernRuntime/thirdparty
    lib/N64ModernRuntime/thirdparty/concurrentqueue)
target_link_libraries(sk2-threadqueue-test PRIVATE Threads::Threads)
list(APPEND SK2_HARDENING_TESTS sk2-threadqueue-test)
