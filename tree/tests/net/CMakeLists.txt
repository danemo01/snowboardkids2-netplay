# SK2 network library (no dependency beyond the C++ standard library and the OS sockets), its tests, sk2-net-probe (a
# stand-in for the game, to try the transport between real machines) and sk2-relay-server (the relay server with rooms: a
# console program without the game, see src/server/sk2_relay_server.cpp). Works in two ways:
#   - inside the game build: tests/hardening/net.cmake adds this directory when SK2_BUILD_DIAGNOSTIC_TESTS is ON;
#   - on its own, without the game tree being configured (this is what a Windows builder runs first, and all that is
#     needed to build the relay server):
#       cmake -G Ninja -S tests/net -B <dir> -DCMAKE_BUILD_TYPE=Release [-DCMAKE_CXX_COMPILER=clang-cl]
#       ninja -C <dir> sk2-relay-server        (the server program alone)
#       ninja -C <dir> sk2-net-tests           (everything, and the test programs are run)
# The probe is started by hand (see probe.cpp).
cmake_minimum_required(VERSION 3.20)
project(sk2net LANGUAGES CXX)

get_filename_component(SK2_NET_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

add_library(sk2net STATIC
    "${SK2_NET_ROOT}/src/net/protocol.cpp"
    "${SK2_NET_ROOT}/src/net/endpoint.cpp"
    "${SK2_NET_ROOT}/src/net/udp_link.cpp"
    "${SK2_NET_ROOT}/src/net/lobby.cpp"
    "${SK2_NET_ROOT}/src/net/relay.cpp"
    "${SK2_NET_ROOT}/src/net/room.cpp"
    "${SK2_NET_ROOT}/src/net/room_server.cpp")
target_include_directories(sk2net PUBLIC "${SK2_NET_ROOT}/include")
target_compile_features(sk2net PUBLIC cxx_std_20)
if(WIN32)
    target_link_libraries(sk2net PUBLIC ws2_32)
endif()
find_package(Threads REQUIRED)
target_link_libraries(sk2net PUBLIC Threads::Threads) # the relay's forwarding thread

find_package(Threads REQUIRED)
foreach(SK2_NET_TEST sk2-net-test sk2-net-udp-test sk2-net-probe sk2-room-test sk2-room-udp-test sk2-room-flow-test sk2-relay-server)
    if(SK2_NET_TEST STREQUAL "sk2-net-test")
        add_executable(${SK2_NET_TEST} net_tests.cpp lobby_tests.cpp)
    elseif(SK2_NET_TEST STREQUAL "sk2-net-udp-test")
        add_executable(${SK2_NET_TEST} udp_tests.cpp)
    elseif(SK2_NET_TEST STREQUAL "sk2-room-test")
        add_executable(${SK2_NET_TEST} room_tests.cpp)          # the room protocol and the server on simulated links
    elseif(SK2_NET_TEST STREQUAL "sk2-room-udp-test")
        add_executable(${SK2_NET_TEST} room_udp_tests.cpp)      # the same over real UDP on this machine
    elseif(SK2_NET_TEST STREQUAL "sk2-room-flow-test")
        add_executable(${SK2_NET_TEST} room_flow_tests.cpp)     # a lobby and a session through the server, end to end
    elseif(SK2_NET_TEST STREQUAL "sk2-relay-server")
        add_executable(${SK2_NET_TEST} "${SK2_NET_ROOT}/src/server/sk2_relay_server.cpp")
    else()
        add_executable(${SK2_NET_TEST} probe.cpp)
    endif()
    target_include_directories(${SK2_NET_TEST} PRIVATE "${SK2_NET_ROOT}/src/net")
    target_link_libraries(${SK2_NET_TEST} PRIVATE sk2net Threads::Threads)
endforeach()

foreach(SK2_NET_TARGET sk2net sk2-net-test sk2-net-udp-test sk2-net-probe sk2-room-test sk2-room-udp-test sk2-room-flow-test sk2-relay-server)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
        target_compile_options(${SK2_NET_TARGET} PRIVATE /W4)
    else()
        target_compile_options(${SK2_NET_TARGET} PRIVATE -Wall -Wextra)
    endif()
endforeach()

add_custom_target(sk2-net-tests
    COMMAND "$<TARGET_FILE:sk2-net-test>"
    COMMAND "$<TARGET_FILE:sk2-net-udp-test>"
    COMMAND "$<TARGET_FILE:sk2-room-test>"
    COMMAND "$<TARGET_FILE:sk2-room-udp-test>" "$<TARGET_FILE:sk2-relay-server>" # also starts the program itself (not on Windows)
    COMMAND "$<TARGET_FILE:sk2-room-flow-test>"
    DEPENDS sk2-net-test sk2-net-udp-test sk2-net-probe sk2-room-test sk2-room-udp-test sk2-room-flow-test sk2-relay-server)
