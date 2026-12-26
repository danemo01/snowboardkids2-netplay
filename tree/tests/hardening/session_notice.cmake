# What a player is told while a rollback session waits or has stopped (include/sk2_session_notice.hpp) alone: a pure
# function of the session's published status. No runtime, no frontend.
add_executable(sk2-session-notice-test tests/hardening/session_notice.cpp)
target_include_directories(sk2-session-notice-test PRIVATE $<TARGET_PROPERTY:sk2-frame-step-test,INCLUDE_DIRECTORIES>)
list(APPEND SK2_HARDENING_TESTS sk2-session-notice-test)
