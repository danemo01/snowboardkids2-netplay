# The slow-call recorder (include/sk2_slow_calls.hpp) alone: what is recorded, what is not, the order and the bound of the ring.
# Header-only, no runtime, no frontend.
add_executable(sk2-slow-calls-test tests/hardening/slow_calls.cpp)
target_include_directories(sk2-slow-calls-test PRIVATE include)
target_link_libraries(sk2-slow-calls-test PRIVATE Threads::Threads)
list(APPEND SK2_HARDENING_TESTS sk2-slow-calls-test)
