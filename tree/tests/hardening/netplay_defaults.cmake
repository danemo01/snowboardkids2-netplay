# The relay server a package offers and what netplay.json keeps beside it (include/sk2_netplay_defaults.hpp) alone: pure
# functions of two texts. No runtime, no frontend.
add_executable(sk2-netplay-defaults-test tests/hardening/netplay_defaults.cpp)
target_include_directories(sk2-netplay-defaults-test PRIVATE $<TARGET_PROPERTY:sk2-frame-step-test,INCLUDE_DIRECTORIES>)
list(APPEND SK2_HARDENING_TESTS sk2-netplay-defaults-test)
