#pragma once

// What a player is told while a rollback session is not running: waiting for the devices, for the other machines, for the
// start, or stopped with a reason. A pure function of the session's published status (sk2::rollback::Status) and of how
// long the state has lasted; the frontend draws it (src/main/main.cpp: an overlay and the window title) and the status
// file carries it (`session.notice`). Presentation only: nothing here is read by the session.

#include "sk2_rollback.hpp"

#include <string>
#include <vector>

namespace sk2::session_notice {

struct Notice {
    bool show = false;
    bool stopped = false;            // the session is over (halted): the text says why
    std::string headline;            // one line; also the window title
    std::vector<std::string> lines;  // details, one per line
    bool operator==(const Notice&) const = default;
};

inline const char* const cancel_hint = "Press Esc, then Quit, to cancel.";
inline const char* const close_hint = "Press Esc, then Quit, to close the game.";

// "player 2", "players 3 and 4": the guest ports an endpoint owns, counted from 1. "the other game" when unknown.
inline std::string players_of(const rollback::Status& status, int endpoint) {
    std::vector<unsigned> ports;
    for (unsigned port = 0; port < rollback::pad_count; ++port)
        if (endpoint >= 0 && status.net.port_owner[port] == endpoint) ports.push_back(port + 1);
    if (ports.empty()) return "the other game";
    std::string text = ports.size() == 1 ? "player " : "players ";
    for (std::size_t index = 0; index < ports.size(); ++index)
        text += (index == 0 ? "" : index + 1 == ports.size() ? " and " : ", ") + std::to_string(ports[index]);
    return text;
}
inline std::string capital(std::string text) {
    if (!text.empty() && text[0] >= 'a' && text[0] <= 'z') text[0] = static_cast<char>(text[0] - 'a' + 'A');
    return text;
}
// "0:07", "12:40". Negative: unknown, empty.
inline std::string clock_text(long long seconds) {
    if (seconds < 0) return {};
    return std::to_string(seconds / 60) + ":" + (seconds % 60 < 10 ? "0" : "") + std::to_string(seconds % 60);
}

// One line per other endpoint while connecting: what is known about it. A player whose data travels through the host's game
// or through a relay server (the session's routes) is named so: there is no address of its own to check.
inline std::string peer_line(const rollback::Status& status, unsigned k) {
    const auto& peer = status.net.peers[k];
    const char* const through = status.net.server.empty() ? " (through the host's game): " : " (through the server): ";
    const std::string who = capital(players_of(status, static_cast<int>(k))) + (peer.via_host ? through : " at " + peer.address + ": ");
    if (peer.linked && peer.ready) return who + "connected and ready.";
    if (peer.linked) return who + "connected, getting ready.";
    if (peer.misaddressed != 0) {
        if (peer.misaddressed_from == status.net.self)
            return who + "receiving data, but that game was started with the same player number as this one. One of the two must use the other number.";
        return who + "receiving data, but it is not a valid peer for this session: check that the two players used different player numbers and the same address list.";
    }
    if (peer.datagrams_received != 0) return who + "answering, not connected yet.";
    return who + "no answer yet (" + std::to_string(peer.datagrams_sent) + " requests sent).";
}

// `elapsed_s`: how long the session has been in this state; negative: unknown (no time is printed).
inline Notice make(const rollback::Status& status, long long elapsed_s) {
    Notice notice;
    if (!status.enabled) return notice;
    const bool net = status.feed == "net";
    const std::string waited = elapsed_s < 0 ? std::string{} : "Waiting for " + clock_text(elapsed_s) + ".";
    if (status.state == "assigning") {
        notice.show = true;
        notice.headline = "Waiting for the controllers";
        if (!status.assign_wait.empty()) notice.lines.push_back(capital(status.assign_wait) + ".");
        if (!waited.empty()) notice.lines.push_back(waited);
        notice.lines.push_back(cancel_hint);
    } else if (status.state == "prologue") {
        notice.show = true;
        notice.headline = "Starting the game";
        const auto percent = status.prologue_frames ? status.tick * 100 / status.prologue_frames : 0;
        notice.lines.push_back("Getting to the Battle menu: " + std::to_string(percent > 100 ? 100 : percent) + "%.");
        notice.lines.push_back(cancel_hint);
    } else if (status.state == "connecting" || status.state == "starting") {
        notice.show = true;
        const bool starting = status.state == "starting";
        unsigned others = 0, linked = 0;
        for (unsigned k = 0; k < status.net.peers.size(); ++k)
            if (status.net.peers[k].exists && k != status.net.self) { ++others; linked += status.net.peers[k].linked ? 1 : 0; }
        notice.headline = starting ? "Everyone is connected: the game is starting"
                        : others > 1 ? "Waiting for the other players to connect (" + std::to_string(linked) + " of " + std::to_string(others) + ")"
                                     : "Waiting for the other player to connect";
        if (net) {
            notice.lines.push_back("This game: " + players_of(status, static_cast<int>(status.net.self)) + ", listening on " + status.net.bind + ".");
            for (unsigned k = 0; k < status.net.peers.size(); ++k)
                if (status.net.peers[k].exists && k != status.net.self) notice.lines.push_back(peer_line(status, k));
            if (!starting && linked < others && status.net.strangers != 0 && !status.net.stranger.empty())
                notice.lines.push_back("Data arrives from " + status.net.stranger + ", which is not an address of this session: check the addresses both players entered.");
            if (starting) { // what this session will feel like: the input delay it runs with, and its slowest connection as seen from here
                std::uint32_t worst_us = 0;
                unsigned slowest = 0;
                for (unsigned k = 0; k < status.net.peers.size(); ++k)
                    if (status.net.peers[k].exists && k != status.net.self && status.net.peers[k].rtt_us > worst_us) { worst_us = status.net.peers[k].rtt_us; slowest = k; }
                std::string line = "Input delay: " + std::to_string(status.net.input_delay) + (status.net.input_delay == 1 ? " frame." : " frames.");
                if (worst_us != 0)
                    line += " Slowest connection: " + players_of(status, static_cast<int>(slowest)) + ", " + std::to_string((worst_us + 500) / 1000) + " ms there and back" +
                            (!status.net.peers[slowest].via_host ? "." : status.net.server.empty() ? " through the host's game." : " through the server.");
                notice.lines.push_back(line);
            }
        }
        if (!starting && !waited.empty()) notice.lines.push_back(waited);
        if (!starting) notice.lines.push_back(cancel_hint);
    } else if (status.state == "halted") {
        notice.show = true;
        notice.stopped = true;
        const std::string who = players_of(status, status.error_endpoint);
        const std::string& kind = status.error_kind;
        if (kind == "left") notice.headline = status.error_endpoint >= 0 && who != "the other game" ? capital(who) + " left the session." : "The other player left the session.";
        else if (kind == "peer_error") notice.headline = "The game of " + who + " stopped with an error.";
        else if (kind == "peer_refused") notice.headline = "The game of " + who + " refused the session.";
        else if (kind == "timeout") {
            // A player whose data came through the host's game is lost when the host is: the host is named then. With a relay
            // server any player may come through it, the host too, and the server is named.
            const bool server = !status.net.server.empty();
            const bool relayed = status.error_endpoint >= (server ? 0 : 1) && static_cast<std::size_t>(status.error_endpoint) < status.net.peers.size() &&
                                 status.net.peers[static_cast<std::size_t>(status.error_endpoint)].via_host;
            bool any_relayed = false;
            for (const auto& peer : status.net.peers) any_relayed = any_relayed || (peer.exists && peer.via_host);
            const bool host_silent = status.net.self != 0 && status.net.peers[0].exists && status.net.peers[0].silent;
            if (status.error_endpoint < 0) notice.headline = "The other player did not connect in time.";
            else if (relayed && server) notice.headline = "Lost the connection to " + who + " (it came through the server: the server may have stopped).";
            else if (relayed && host_silent) notice.headline = "Lost the connection to " + players_of(status, 0) + " (the host), and with it to " + who + ".";
            else if (relayed) notice.headline = "Lost the connection to " + who + " (it came through the host's game).";
            else notice.headline = "Lost the connection to " + who + ".";
            if (!server && status.error_endpoint == 0 && any_relayed) notice.lines.push_back("The players who were connected through the host's game are cut off with it.");
            if (server && status.net.server_closed != 0) notice.lines.push_back("The server says that the room is gone (it was restarted, or it did not hear this game for too long).");
            // Nobody answered before the start, in a lobby of different builds: a game of an earlier version refuses a start it
            // does not know (a way to the Battle menu that came later) and stays on its Netplay screen. Nothing on the wire
            // says which game is the older one, so this is a hint.
            if (status.error_endpoint < 0 && status.net.any_build)
                notice.lines.push_back("The games in this lobby are different builds. A game of an older version cannot start a game that a newer one hosts: "
                                       "everybody needs the same version.");
        }
        else if (kind == "desync") {
            notice.headline = "The two games no longer agree (desync). Please send both run folders.";
            // Players of different builds (a lobby said so at the start; or the developer's override): the first thing to suspect.
            if (status.net.any_build) notice.lines.push_back("This session allowed different builds of the game (they are less tested together): that is the likely reason.");
        }
        else if (kind == "identity") notice.headline = "This game and the game of " + who + " are not set up the same.";
        else if (kind == "version") notice.headline = "This game and the game of " + who + " are different versions.";
        else if (kind == "start") notice.headline = "The session could not start.";
        else notice.headline = "The session stopped.";
        if (!status.error.empty()) notice.lines.push_back(capital(status.error) + ".");
        if (kind != "start" && status.committed_records != 0)
            notice.lines.push_back("The session ran for " + std::to_string(status.committed_records) + " frames; what was played is saved.");
        notice.lines.push_back(close_hint);
    }
    return notice;
}

} // namespace sk2::session_notice
