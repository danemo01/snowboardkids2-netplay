# The session log's writer thread (include/sk2_line_writer.hpp) alone: a sink that blocks does not make the producer wait,
# the queue is bounded, and a close writes everything. Header-only, no runtime, no frontend.
add_executable(sk2-line-writer-test tests/hardening/line_writer.cpp)
target_include_directories(sk2-line-writer-test PRIVATE include)
target_link_libraries(sk2-line-writer-test PRIVATE Threads::Threads)
list(APPEND SK2_HARDENING_TESTS sk2-line-writer-test)
