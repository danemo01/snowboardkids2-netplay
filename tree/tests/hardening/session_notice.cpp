// What a player is told while a rollback session waits or has stopped (include/sk2_session_notice.hpp): a pure function of
// the session's published status, driven here with one status per state and per class of failure. Nothing else is linked.
#include "sk2_session_notice.hpp"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using sk2::rollback::Status;
using sk2::session_notice::Notice;
using sk2::session_notice::make;

void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
std::string all(const Notice& notice) {
    std::string text = notice.headline;
    for (const auto& line : notice.lines) text += "\n" + line;
    return text;
}
bool has(const Notice& notice, const std::string& part) { return all(notice).find(part) != std::string::npos; }

// Two machines, one player each; this is endpoint `self`.
Status net_status(const std::string& state, unsigned self = 0) {
    Status status;
    status.enabled = true;
    status.state = state;
    status.source = "live";
    status.feed = "net";
    status.net.self = self;
    status.net.endpoints = 2;
    status.net.bind = self == 0 ? "100.64.0.1:47800" : "100.64.0.2:47800";
    status.net.port_owner = {0, 1, -1, -1};
    const unsigned other = 1 - self;
    status.net.peers[other].exists = true;
    status.net.peers[other].address = other == 0 ? "100.64.0.1:47800" : "100.64.0.2:47800";
    return status;
}
Status halted(const std::string& kind, const std::string& error, int endpoint, std::uint64_t records = 7017) {
    Status status = net_status("halted");
    status.error_kind = kind;
    status.error = error;
    status.error_endpoint = endpoint;
    status.committed_records = records;
    return status;
}

void test_nothing_is_shown_while_it_runs() {
    for (const char* state : {"off", "boot", "running", "paused", "done", "stopped"}) {
        const Notice notice = make(net_status(state), 3);
        require(!notice.show && notice.headline.empty() && notice.lines.empty(), std::string("a notice in state ") + state);
    }
    Status off = net_status("connecting");
    off.enabled = false;
    require(!make(off, 0).show, "a notice without a session");
}

void test_connecting() {
    Status status = net_status("connecting");
    status.net.peers[1].datagrams_sent = 2181;
    Notice notice = make(status, 67);
    require(notice.show && !notice.stopped && notice.headline == "Waiting for the other player to connect", "connecting: " + all(notice));
    require(notice.lines.size() == 4 && notice.lines[0] == "This game: player 1, listening on 100.64.0.1:47800." &&
            notice.lines[1] == "Player 2 at 100.64.0.2:47800: no answer yet (2181 requests sent)." && notice.lines[2] == "Waiting for 1:07." &&
            notice.lines[3] == "Press Esc, then Quit, to cancel.", "connecting, nobody there: " + all(notice));
    require(make(status, -1).lines.size() == 3 && !has(make(status, -1), "Waiting for 0"), "an unknown time is printed");

    status.net.peers[1].datagrams_received = 4;
    require(has(make(status, 1), "Player 2 at 100.64.0.2:47800: answering, not connected yet."), "connecting, answering: " + all(make(status, 1)));
    status.net.peers[1].linked = true;
    require(has(make(status, 1), "Player 2 at 100.64.0.2:47800: connected, getting ready."), "connecting, linked: " + all(make(status, 1)));
    status.net.peers[1].ready = true;
    require(has(make(status, 1), "Player 2 at 100.64.0.2:47800: connected and ready."), "connecting, ready: " + all(make(status, 1)));

    // Datagrams arrive but are not a valid peer's: the same player number on both sides, or another mix-up.
    Status same = net_status("connecting");
    same.net.peers[1].misaddressed = 40;
    same.net.peers[1].misaddressed_from = 0;
    same.net.peers[1].misaddressed_to = 1;
    require(has(make(same, 9), "receiving data, but that game was started with the same player number as this one. One of the two must use the other number."),
            "same index: " + all(make(same, 9)));
    same.net.peers[1].misaddressed_from = 2;
    require(has(make(same, 9), "receiving data, but it is not a valid peer for this session: check that the two players used different player numbers"),
            "another mix-up: " + all(make(same, 9)));
    // Data from an address that is not in the list.
    Status stranger = net_status("connecting");
    stranger.net.strangers = 12;
    stranger.net.stranger = "100.64.0.9:51000";
    require(has(make(stranger, 9), "Data arrives from 100.64.0.9:51000, which is not an address of this session"), "a stranger: " + all(make(stranger, 9)));
    stranger.net.peers[1].linked = true;
    require(!has(make(stranger, 9), "Data arrives from"), "a stranger is mentioned although everybody is linked");

    // Endpoint 1's view, and more than two machines with several players on one of them.
    require(has(make(net_status("connecting", 1), 0), "This game: player 2, listening on 100.64.0.2:47800.") &&
            has(make(net_status("connecting", 1), 0), "Player 1 at 100.64.0.1:47800: no answer yet"), "endpoint 1: " + all(make(net_status("connecting", 1), 0)));
    Status three = net_status("connecting");
    three.net.endpoints = 3;
    three.net.port_owner = {0, 1, 1, 2};
    three.net.peers[2].exists = true;
    three.net.peers[2].address = "100.64.0.3:47800";
    three.net.peers[1].linked = true;
    notice = make(three, 5);
    require(notice.headline == "Waiting for the other players to connect (1 of 2)" && has(notice, "Players 2 and 3 at 100.64.0.2:47800: connected, getting ready.") &&
            has(notice, "Player 4 at 100.64.0.3:47800: no answer yet"), "three machines: " + all(notice));
}

void test_starting_and_assigning() {
    Status status = net_status("starting");
    status.net.peers[1].linked = status.net.peers[1].ready = true;
    const Notice starting = make(status, 2);
    require(starting.show && starting.headline == "Everyone is connected: the game is starting" && !has(starting, "to cancel") && !has(starting, "Waiting for"),
            "starting: " + all(starting));
    Status assigning = net_status("assigning");
    assigning.assign_wait = "1 of 2 players assigned";
    const Notice notice = make(assigning, 12);
    require(notice.show && notice.headline == "Waiting for the controllers" && notice.lines.size() == 3 && notice.lines[0] == "1 of 2 players assigned." &&
            notice.lines[1] == "Waiting for 0:12." && notice.lines[2] == "Press Esc, then Quit, to cancel.", "assigning: " + all(notice));
    // The prologue (the scripted way to the Battle menu, before anybody is asked to connect): how far it is, and how to leave.
    Status prologue = net_status("prologue");
    prologue.prologue_frames = 764;
    for (const auto& [tick, text] : {std::pair<std::uint64_t, const char*>{0, "0%"}, {191, "25%"}, {763, "99%"}, {764, "100%"}, {900, "100%"}}) {
        prologue.tick = tick;
        const Notice shown = make(prologue, 3);
        require(shown.show && !shown.stopped && shown.headline == "Starting the game" && shown.lines.size() == 2 &&
                shown.lines[0] == std::string("Getting to the Battle menu: ") + text + "." && shown.lines[1] == "Press Esc, then Quit, to cancel.",
                "prologue at tick " + std::to_string(tick) + ": " + all(shown));
    }
    prologue.prologue_frames = 0; // never divides by zero
    require(has(make(prologue, 0), "Getting to the Battle menu: 0%."), "prologue without a length: " + all(make(prologue, 0)));
}

void test_halted() {
    const struct { const char* kind; const char* error; int endpoint; const char* headline; } cases[] = {
        {"left", "net session: endpoint 1 left the session", 1, "Player 2 left the session."},
        {"left", "net session: somebody left", -1, "The other player left the session."},
        {"peer_error", "net session: endpoint 1 stopped with an error (code 4)", 1, "The game of player 2 stopped with an error."},
        {"peer_refused", "net session: endpoint 1 refused the session before the start (it reported that its session is over)", 1, "The game of player 2 refused the session."},
        {"timeout", "net session: endpoint 1 timed out (no datagram for 10000 ms)", 1, "Lost the connection to player 2."},
        {"timeout", "net session: no start: endpoint 1 has not answered for 30000 ms", -1, "The other player did not connect in time."},
        {"desync", "net session: desync at frame 1410: endpoint 1 reports another state", 1, "The two games no longer agree (desync). Please send both run folders."},
        {"identity", "net session: identity mismatch with endpoint 1: the ROM differs", 1, "This game and the game of player 2 are not set up the same."},
        {"version", "net session: endpoint 1 speaks protocol version 3, this build speaks 2", 1, "This game and the game of player 2 are different versions."},
        {"internal", "rollback ring refused: out of memory", -1, "The session stopped."},
        {"", "something else", -1, "The session stopped."},
    };
    for (const auto& item : cases) {
        const Notice notice = make(halted(item.kind, item.error, item.endpoint), 30);
        require(notice.show && notice.stopped && notice.headline == item.headline, std::string(item.kind) + ": headline '" + notice.headline + "'");
        // The reason itself (with its frame number, its code, ...) is always there, and how to leave.
        require(notice.lines.size() == 3 && notice.lines[0] == sk2::session_notice::capital(item.error) + "." &&
                notice.lines[1] == "The session ran for 7017 frames; what was played is saved." && notice.lines[2] == "Press Esc, then Quit, to close the game.",
                std::string(item.kind) + ": " + all(notice));
    }
    require(has(make(halted("desync", "net session: desync at frame 1410: endpoint 1 reports another state", 1), 0), "desync at frame 1410"), "the desync frame is lost");
    {   // A session that did not compare the executable (a lobby of different builds): the desync notice says so; otherwise not.
        Status mixed = halted("desync", "net session: desync at frame 1410: endpoint 1 reports another state", 1);
        require(!has(make(mixed, 0), "different builds"), "a desync of one build speaks of different builds: " + all(make(mixed, 0)));
        mixed.net.any_build = true;
        require(make(mixed, 0).headline == "The two games no longer agree (desync). Please send both run folders." &&
                    has(make(mixed, 0), "This session allowed different builds of the game (they are less tested together): that is the likely reason.") &&
                    has(make(mixed, 0), "desync at frame 1410"),
                "a desync of a mixed session does not say that the builds differ: " + all(make(mixed, 0)));
    }
    {   // Nobody connected, in a lobby of different builds: the hint about an older version; in a lobby of one build, or when a
        // connection is lost later, not.
        Status silent = halted("timeout", "net session: no start: endpoint 1 has not answered for 30000 ms", -1);
        require(!has(make(silent, 0), "older version"), "no start in a lobby of one build speaks of versions: " + all(make(silent, 0)));
        silent.net.any_build = true;
        require(make(silent, 0).headline == "The other player did not connect in time." &&
                    has(make(silent, 0), "The games in this lobby are different builds. A game of an older version cannot start a game that a newer one hosts: "
                                         "everybody needs the same version."),
                "no start in a lobby of different builds does not give the hint: " + all(make(silent, 0)));
        Status lost = halted("timeout", "net session: endpoint 1 timed out (no datagram for 10000 ms)", 1);
        lost.net.any_build = true;
        require(!has(make(lost, 0), "older version"), "a lost connection speaks of versions: " + all(make(lost, 0)));
    }
    // Refused before it began: the reason in the source's plain words, no "what was played".
    const Notice bind = make(halted("start", "net session: cannot use address 100.80.1.2:47800: it is not an address of this PC (bind failed, socket error 10049)", -1, 0), 4);
    require(bind.stopped && bind.headline == "The session could not start." && bind.lines.size() == 2 &&
            bind.lines[0] == "Net session: cannot use address 100.80.1.2:47800: it is not an address of this PC (bind failed, socket error 10049)." &&
            bind.lines[1] == "Press Esc, then Quit, to close the game.", "a refused start: " + all(bind));
    // Stopped before a frame was committed (an identity mismatch): nothing was played.
    require(make(halted("identity", "net session: identity mismatch with endpoint 1: the mods differ", 1, 0), 0).lines.size() == 2, "nothing was played, yet it is mentioned");
}

void test_helpers() {
    using namespace sk2::session_notice;
    require(clock_text(0) == "0:00" && clock_text(7) == "0:07" && clock_text(67) == "1:07" && clock_text(760) == "12:40" && clock_text(-1).empty(), "clock text");
    Status status = net_status("connecting");
    status.net.port_owner = {0, 0, 1, 1};
    require(players_of(status, 0) == "players 1 and 2" && players_of(status, 1) == "players 3 and 4" && players_of(status, 3) == "the other game" &&
            players_of(status, -1) == "the other game", "players of an endpoint");
    status.net.port_owner = {1, 1, 1, 0};
    require(players_of(status, 1) == "players 1, 2 and 3" && players_of(status, 0) == "player 4", "three players on one machine");
}

// A session in which players talk through the host's game (the routes of a lobby's START). This is player 2's game
// (endpoint 1) of three: the host directly, player 3 through the host.
void test_relayed() {
    Status status = net_status("connecting", 1);
    status.net.endpoints = 3;
    status.net.port_owner = {0, 1, 2, -1};
    status.net.peers[2].exists = true;
    status.net.peers[2].address = "100.64.0.3:47800";
    status.net.peers[2].via_host = true;
    status.net.peers[2].datagrams_sent = 5;
    require(has(make(status, 3), "Player 3 (through the host's game): no answer yet (5 requests sent).") && has(make(status, 3), "Player 1 at 100.64.0.1:47800: ") &&
                !has(make(status, 3), "100.64.0.3"),
            "connecting through the host: " + all(make(status, 3)));
    // At the start: the delay the session runs with, and its slowest connection as this game sees it.
    status.state = "starting";
    status.net.input_delay = 2;
    status.net.peers[0].linked = status.net.peers[0].ready = status.net.peers[2].linked = status.net.peers[2].ready = true;
    status.net.peers[0].rtt_us = 31'400;
    status.net.peers[2].rtt_us = 64'600;
    require(has(make(status, 0), "Input delay: 2 frames. Slowest connection: player 3, 65 ms there and back through the host's game."), "starting: " + all(make(status, 0)));
    status.net.peers[2].rtt_us = 12'000;
    require(has(make(status, 0), "Input delay: 2 frames. Slowest connection: player 1, 31 ms there and back."), "starting, the host is slowest: " + all(make(status, 0)));
    status.net.peers[0].rtt_us = status.net.peers[2].rtt_us = 0;
    status.net.input_delay = 1;
    require(make(status, 0).lines.back() == "Input delay: 1 frame.", "starting, nothing measured: " + all(make(status, 0)));

    // A lost connection. The player came through the host: say so; and when the host is silent too, it is the host that is lost.
    Status lost = status;
    lost.state = "halted";
    lost.error_kind = "timeout";
    lost.error = "net session: endpoint 2 timed out (no datagram for 10000 ms)";
    lost.error_endpoint = 2;
    lost.committed_records = 100;
    require(make(lost, 0).headline == "Lost the connection to player 3 (it came through the host's game).", "a relayed player lost: " + all(make(lost, 0)));
    lost.net.peers[0].silent = true;
    require(make(lost, 0).headline == "Lost the connection to player 1 (the host), and with it to player 3.", "the host lost, seen at a relayed player: " + all(make(lost, 0)));
    lost.error = "net session: endpoint 0 timed out (no datagram for 10000 ms)";
    lost.error_endpoint = 0;
    require(make(lost, 0).headline == "Lost the connection to player 1." && has(make(lost, 0), "The players who were connected through the host's game are cut off with it."),
            "the host lost: " + all(make(lost, 0)));
    // A session without routes says none of this.
    const Notice plain = make(halted("timeout", "net session: endpoint 1 timed out (no datagram for 10000 ms)", 1), 0);
    require(plain.headline == "Lost the connection to player 2." && !has(plain, "host"), "a session without routes mentions the host: " + all(plain));
}

// A session that came out of a room of a relay server: the relayed players, the host too, come "through the server". This
// is player 2's game (endpoint 1) of three: player 1 (the host) through the server, player 3 directly.
void test_through_a_server() {
    Status status = net_status("connecting", 1);
    status.net.endpoints = 3;
    status.net.port_owner = {0, 1, 2, -1};
    status.net.server = "203.0.113.5:7480";
    status.net.peers[0].via_host = true;
    status.net.peers[0].datagrams_sent = 4;
    status.net.peers[2].exists = true;
    status.net.peers[2].address = "198.51.100.7:40211";
    require(has(make(status, 3), "Player 1 (through the server): no answer yet (4 requests sent).") && has(make(status, 3), "Player 3 at 198.51.100.7:40211: ") &&
                !has(make(status, 3), "host's game"),
            "connecting through a server: " + all(make(status, 3)));
    status.state = "starting";
    status.net.input_delay = 2;
    status.net.peers[0].linked = status.net.peers[0].ready = status.net.peers[2].linked = status.net.peers[2].ready = true;
    status.net.peers[0].rtt_us = 80'200;
    status.net.peers[2].rtt_us = 30'000;
    require(has(make(status, 0), "Input delay: 2 frames. Slowest connection: player 1, 80 ms there and back through the server."), "starting through a server: " + all(make(status, 0)));

    // The relayed player is lost: the server is named, whoever it is (here the host, endpoint 0); and what the server said.
    Status lost = status;
    lost.state = "halted";
    lost.error_kind = "timeout";
    lost.error = "net session: endpoint 0 timed out (no datagram for 10000 ms)";
    lost.error_endpoint = 0;
    lost.committed_records = 100;
    require(make(lost, 0).headline == "Lost the connection to player 1 (it came through the server: the server may have stopped)." &&
                !has(make(lost, 0), "host's game") && !has(make(lost, 0), "room is gone"),
            "a player through the server lost: " + all(make(lost, 0)));
    lost.net.server_closed = 3;
    require(has(make(lost, 0), "The server says that the room is gone (it was restarted, or it did not hear this game for too long)."), "the room is gone: " + all(make(lost, 0)));
    // A direct player of the same session is lost like in any session.
    lost.error = "net session: endpoint 2 timed out (no datagram for 10000 ms)";
    lost.error_endpoint = 2;
    lost.net.server_closed = 0;
    require(make(lost, 0).headline == "Lost the connection to player 3.", "a direct player of a server session lost: " + all(make(lost, 0)));
}
} // namespace

int main() {
    try {
        test_nothing_is_shown_while_it_runs();
        test_connecting();
        test_starting_and_assigning();
        test_halted();
        test_helpers();
        test_relayed();
        test_through_a_server();
    } catch (const std::exception& error) {
        std::cerr << "session notice test failed: " << error.what() << "\n";
        return 1;
    }
    std::cout << "session notice tests passed\n";
    return 0;
}
