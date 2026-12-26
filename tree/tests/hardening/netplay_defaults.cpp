// The relay server a package offers and what netplay.json keeps beside it (include/sk2_netplay_defaults.hpp): the file's
// text as a packager may leave it, and a player's choices across two packages. Nothing else is linked.
#include "sk2_netplay_defaults.hpp"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using sk2::netplay::offered_server;
using sk2::netplay::packaged_server;
using sk2::netplay::remembered_server;
using sk2::netplay::tidy_server;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }

void test_the_file() {
    require(packaged_server(R"({"server_address": "relay.example.net"})") == "relay.example.net", "a name is read");
    require(packaged_server("{\n \"server_address\": \"  203.0.113.5:9000 \\n\"\n}\n") == "203.0.113.5:9000", "blanks around the address do not count");
    require(packaged_server(R"({"server_address": "", "port": 7000})").empty(), "an empty address is no server");
    require(packaged_server(R"({"server": "relay.example.net"})").empty(), "another key is no server");
    require(packaged_server(R"({"server_address": 7480})").empty(), "a number is no server");
    require(packaged_server(R"(["relay.example.net"])").empty(), "a list is no server");
    require(packaged_server(R"({"server_address": "relay.example.net")").empty(), "a damaged file is as good as none");
    require(packaged_server("").empty(), "an empty file is as good as none");
    require(packaged_server(R"({"server_address": ")" + std::string(200, 'a') + R"("})") == std::string(sk2::netplay::max_server_text, 'a'), "an address is cut like a typed one");
    require(tidy_server(" \t\r\n").empty(), "blanks alone are nothing typed");
}

// One player's netplay.json across what he does. `packaged`: the server of the package he runs at that moment.
void test_a_player() {
    std::string kept; // netplay.json's server_address
    const std::string first = "relay-one.example.net", second = "relay-two.example.net", own = "198.51.100.7";

    require(offered_server(kept, first) == first, "a fresh player is offered the package's server");
    kept = remembered_server(tidy_server(offered_server(kept, first)), first);
    require(kept.empty(), "using the package's server does not copy it into netplay.json");
    require(offered_server(kept, second) == second, "a later package's server replaces the earlier one for him");

    kept = remembered_server(tidy_server(" " + own + " "), second);
    require(kept == own && offered_server(kept, second) == own, "a server the player typed is his, whatever the package says");
    kept = remembered_server(second, second);
    require(kept.empty() && offered_server(kept, first) == first, "typing the package's server again follows the package from then on");

    require(offered_server("", "").empty(), "no package server and nothing typed: the field is empty");
    require(remembered_server(own, "") == own, "without a package server a typed one is kept as before");
}
} // namespace

int main() {
    try {
        test_the_file();
        test_a_player();
    } catch (const std::exception& error) {
        std::cerr << "netplay defaults test failed: " << error.what() << "\n";
        return 1;
    }
    std::cout << "netplay defaults tests passed\n";
    return 0;
}
