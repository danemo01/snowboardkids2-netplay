# The net feed of the rollback session: several processes of one program, each an endpoint over real UDP on 127.0.0.1.
# tests/hardening/net_session.cpp includes tests/frame_step.cpp, so the program is built from the sources and include
# directories of sk2-frame-step-test, whatever they are, with that one file replaced.
get_target_property(SK2_NET_SESSION_SOURCES sk2-frame-step-test SOURCES)
list(REMOVE_ITEM SK2_NET_SESSION_SOURCES tests/frame_step.cpp)
# src/net/room_server.cpp: the relay server itself (the game has only the games' side of a room): one case runs it in a thread.
add_executable(sk2-net-session-test tests/hardening/net_session.cpp src/net/room_server.cpp ${SK2_NET_SESSION_SOURCES})
target_include_directories(sk2-net-session-test PRIVATE $<TARGET_PROPERTY:sk2-frame-step-test,INCLUDE_DIRECTORIES>)
target_link_libraries(sk2-net-session-test PRIVATE Threads::Threads)
if(WIN32)
    target_link_libraries(sk2-net-session-test PRIVATE ws2_32)
endif()
list(APPEND SK2_HARDENING_TESTS sk2-net-session-test)
