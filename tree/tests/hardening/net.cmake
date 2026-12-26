# The network transport library, its tests and its probe tool (targets sk2net, sk2-net-test, sk2-net-udp-test,
# sk2-net-probe, sk2-net-tests). They are a project of their own in tests/net and are not part of sk2-hardening-tests.
add_subdirectory("${CMAKE_SOURCE_DIR}/tests/net" "${CMAKE_BINARY_DIR}/sk2-net")
