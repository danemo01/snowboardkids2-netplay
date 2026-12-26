#pragma once
// The relay server a copy of the game comes with: netplay-defaults.json beside the game (where assets/ is), written by
// whoever packages the game and never by the game itself:
//   {"server_address": "relay.example.net"}     a name or a.b.c.d; ":port" only when it is not the default port
// The Netplay screen offers that server while the player has typed none of his own. netplay.json (the app folder) keeps only
// what the player typed, never a copy of the package's address: a later package can so name another server and be obeyed.
// Pure functions of texts: no file, no frontend.
#include "json/json.hpp"

#include <cstddef>
#include <string>

namespace sk2::netplay {

constexpr std::size_t max_server_text = 80;

// An address as typed or as read from a file: without the blanks around it, at most max_server_text characters.
inline std::string tidy_server(const std::string& text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1).substr(0, max_server_text);
}

// The text of netplay-defaults.json -> the server it names. Empty: none (no text, damaged, no such key, not a string).
inline std::string packaged_server(const std::string& text) {
    const auto json = nlohmann::json::parse(text, nullptr, false);
    if (!json.is_object()) return {};
    const auto found = json.find("server_address");
    return found != json.end() && found->is_string() ? tidy_server(found->get<std::string>()) : std::string();
}

// What the server field starts with: the player's own address, else the package's.
inline std::string offered_server(const std::string& remembered, const std::string& packaged) { return remembered.empty() ? packaged : remembered; }

// What netplay.json keeps of the address a player confirmed: nothing when it is the package's own.
inline std::string remembered_server(const std::string& confirmed, const std::string& packaged) { return confirmed == packaged ? std::string() : confirmed; }

} // namespace sk2::netplay
