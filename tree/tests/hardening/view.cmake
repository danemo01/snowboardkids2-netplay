# The own view setting (include/sk2_view.hpp) alone: spellings, startup refusals, and that it leaves the session pins
# (the identity) alone. Header-only, no runtime, no frontend.
add_executable(sk2-view-test tests/hardening/view.cpp)
target_include_directories(sk2-view-test PRIVATE $<TARGET_PROPERTY:sk2-frame-step-test,INCLUDE_DIRECTORIES>)
list(APPEND SK2_HARDENING_TESTS sk2-view-test)
