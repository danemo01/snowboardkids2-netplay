// SK2 network transport: plain UDP over IPv4 behind sk2::net::Link. One non-blocking socket per endpoint; peers are fixed
// "a.b.c.d:port" addresses. The platform-specific part is the block below and five calls (socket, bind, ioctl, sendto,
// recvfrom); everything else is shared.
#include "sk2_net.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
namespace {
using socket_t = SOCKET;
using socklen = int;
const socket_t no_socket = INVALID_SOCKET;
int last_error() noexcept { return WSAGetLastError(); }
bool would_block(int code) noexcept { return code == WSAEWOULDBLOCK; }
// Windows reports an ICMP "port unreachable" for an earlier sendto as WSAECONNRESET on a later recvfrom of the same UDP
// socket (the peer's program is not running yet, or has gone); a datagram larger than the buffer is WSAEMSGSIZE. Neither
// says anything about the next datagram: both are skipped, the first one is counted.
bool skip_and_retry(int code) noexcept { return code == WSAECONNRESET || code == WSAENETRESET || code == WSAEMSGSIZE; }
bool unreachable_report(int code) noexcept { return code == WSAECONNRESET; }
int bind_class(int code) noexcept { return code == WSAEADDRNOTAVAIL ? 1 : code == WSAEADDRINUSE ? 2 : code == WSAEACCES ? 3 : 0; }
void close_socket(socket_t handle) noexcept { closesocket(handle); }
bool set_non_blocking(socket_t handle) noexcept {
    u_long enabled = 1;
    return ioctlsocket(handle, FIONBIO, &enabled) == 0;
}
bool platform_start() noexcept {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
}
void platform_stop() noexcept { WSACleanup(); }
// > 0: readable; 0: the time is up; < 0: failed.
int wait_one(socket_t handle, unsigned timeout_ms) noexcept {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(handle, &set);
    timeval wait;
    wait.tv_sec = static_cast<long>(timeout_ms / 1000);
    wait.tv_usec = static_cast<long>((timeout_ms % 1000) * 1000);
    return ::select(0, &set, nullptr, nullptr, &wait);
}
} // namespace
#else
#  include <arpa/inet.h>
#  include <cerrno>
#  include <ifaddrs.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
namespace {
using socket_t = int;
using socklen = socklen_t;
const socket_t no_socket = -1;
int last_error() noexcept { return errno; }
bool would_block(int code) noexcept { return code == EAGAIN || code == EWOULDBLOCK; }
bool skip_and_retry(int code) noexcept { return code == EINTR || code == ECONNREFUSED; }
bool unreachable_report(int code) noexcept { return code == ECONNREFUSED; } // not delivered to an unconnected socket in practice
int bind_class(int code) noexcept { return code == EADDRNOTAVAIL ? 1 : code == EADDRINUSE ? 2 : code == EACCES ? 3 : 0; }
void close_socket(socket_t handle) noexcept { ::close(handle); }
bool set_non_blocking(socket_t handle) noexcept {
    const int flags = fcntl(handle, F_GETFL, 0);
    return flags >= 0 && fcntl(handle, F_SETFL, flags | O_NONBLOCK) == 0;
}
bool platform_start() noexcept { return true; }
void platform_stop() noexcept {}
// > 0: readable; 0: the time is up (or a signal came); < 0: failed.
int wait_one(socket_t handle, unsigned timeout_ms) noexcept {
    pollfd item{handle, POLLIN, 0};
    const int found = ::poll(&item, 1, static_cast<int>(timeout_ms));
    return found < 0 && errno == EINTR ? 0 : found;
}
} // namespace
#endif

namespace sk2::net {
namespace {

// "a.b.c.d:port" with a decimal port 0..65535 and nothing else.
bool parse_address(const char* text, sockaddr_in& out) noexcept {
    if (text == nullptr) return false;
    const char* colon = std::strrchr(text, ':');
    if (colon == nullptr || colon == text || colon - text >= 16) return false;
    char host[16];
    std::memcpy(host, text, static_cast<std::size_t>(colon - text));
    host[colon - text] = '\0';
    const char* digits = colon + 1;
    if (*digits == '\0' || std::strlen(digits) > 5) return false;
    unsigned long port = 0;
    for (const char* at = digits; *at != '\0'; ++at) {
        if (*at < '0' || *at > '9') return false;
        port = port * 10 + static_cast<unsigned long>(*at - '0');
    }
    if (port > 65535) return false;
    std::memset(&out, 0, sizeof out);
    out.sin_family = AF_INET;
    out.sin_port = htons(static_cast<unsigned short>(port));
    return inet_pton(AF_INET, host, &out.sin_addr) == 1;
}

void describe(std::string& error, const char* what, int code) noexcept {
    char text[160];
    std::snprintf(text, sizeof text, "%s failed (socket error %d)", what, code);
    error = text;
}
// A bind failure in plain words, the numeric code kept: the three ways a wrong launcher line fails.
void describe_bind(std::string& error, const char* address, int code) noexcept {
    const char* host_end = std::strrchr(address, ':');
    const std::string port = host_end ? host_end + 1 : "?";
    const std::string tail = " (bind failed, socket error " + std::to_string(code) + ")";
    switch (bind_class(code)) {
    case 1: error = std::string("cannot use address ") + address + ": it is not an address of this PC" + tail; break;
    case 2: error = "port " + port + " is already in use on this PC (is the game already running?)" + tail; break;
    case 3: error = "not allowed to open port " + port + " (firewall or permissions)" + tail; break;
    default: describe(error, "bind", code); break;
    }
}

} // namespace

struct UdpLink::Impl {
    socket_t handle = no_socket;
    bool platform = false;
    std::uint16_t port = 0;
    std::array<sockaddr_in, link_peers> peers{}; // the endpoints, and at relay_peer a relay server that is no endpoint
    std::array<bool, link_peers> known{};
    std::uint64_t foreign = 0, unreachable = 0;
    sockaddr_in stranger{}; // the sender of the last datagram that came from no configured peer
};

UdpLink::UdpLink() noexcept : impl_(new (std::nothrow) Impl) {}
UdpLink::~UdpLink() {
    close();
    delete impl_;
}

bool UdpLink::open(const char* bind_address, std::string& error) noexcept {
    if (impl_ == nullptr) { error = "out of memory"; return false; }
    close();
    sockaddr_in local;
    if (!parse_address(bind_address, local)) { error = "the bind address must be a.b.c.d:port"; return false; }
    if (!platform_start()) { error = "the socket library could not be started"; return false; }
    impl_->platform = true;
    impl_->handle = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (impl_->handle == no_socket) { describe(error, "socket", last_error()); close(); return false; }
    if (!set_non_blocking(impl_->handle)) { describe(error, "non-blocking mode", last_error()); close(); return false; }
    if (::bind(impl_->handle, reinterpret_cast<const sockaddr*>(&local), static_cast<socklen>(sizeof local)) != 0) {
        describe_bind(error, bind_address, last_error());
        close();
        return false;
    }
    sockaddr_in bound;
    socklen length = static_cast<socklen>(sizeof bound);
    if (::getsockname(impl_->handle, reinterpret_cast<sockaddr*>(&bound), &length) != 0) { describe(error, "getsockname", last_error()); close(); return false; }
    impl_->port = ntohs(bound.sin_port);
    return true;
}

bool UdpLink::set_peer(unsigned index, const char* address, std::string& error) noexcept {
    if (impl_ == nullptr) { error = "out of memory"; return false; }
    sockaddr_in parsed;
    if (index >= link_peers || !parse_address(address, parsed) || parsed.sin_port == 0) {
        error = "a peer address must be a.b.c.d:port with a non-zero port, for an endpoint index 0..3";
        return false;
    }
    impl_->peers[index] = parsed;
    impl_->known[index] = true;
    return true;
}

void UdpLink::close() noexcept {
    if (impl_ == nullptr) return;
    if (impl_->handle != no_socket) close_socket(impl_->handle);
    impl_->handle = no_socket;
    if (impl_->platform) platform_stop();
    impl_->platform = false;
    impl_->port = 0;
}

std::uint16_t UdpLink::local_port() const noexcept { return impl_ ? impl_->port : 0; }
std::uint64_t UdpLink::foreign() const noexcept { return impl_ ? impl_->foreign : 0; }
std::uint64_t UdpLink::unreachable() const noexcept { return impl_ ? impl_->unreachable : 0; }
std::string UdpLink::last_stranger() const {
    if (impl_ == nullptr || impl_->foreign == 0) return {};
    char host[INET_ADDRSTRLEN] = "";
    if (inet_ntop(AF_INET, &impl_->stranger.sin_addr, host, sizeof host) == nullptr) return {};
    return std::string(host) + ":" + std::to_string(ntohs(impl_->stranger.sin_port));
}

bool UdpLink::wait_readable(unsigned timeout_ms) const noexcept {
    return impl_ != nullptr && impl_->handle != no_socket && wait_one(impl_->handle, timeout_ms) >= 0;
}

bool UdpLink::send(unsigned peer, const std::uint8_t* data, std::size_t size) noexcept {
    // max_wire: a session datagram, or one in the relay's envelope (sk2_net_relay.hpp).
    if (impl_ == nullptr || impl_->handle == no_socket || peer >= link_peers || !impl_->known[peer] || size == 0 || size > max_wire) return false;
    const auto sent = ::sendto(impl_->handle, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                               reinterpret_cast<const sockaddr*>(&impl_->peers[peer]), static_cast<socklen>(sizeof(sockaddr_in)));
    return sent == static_cast<decltype(sent)>(size);
}

int UdpLink::receive(unsigned& peer, std::uint8_t* buffer, std::size_t capacity) noexcept {
    if (impl_ == nullptr || impl_->handle == no_socket || buffer == nullptr || capacity == 0) return -1;
    // Bounded: datagrams from strangers and per-datagram errors are skipped, at most this many per call.
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        sockaddr_in from;
        socklen length = static_cast<socklen>(sizeof from);
        const auto size = ::recvfrom(impl_->handle, reinterpret_cast<char*>(buffer), static_cast<int>(capacity), 0,
                                     reinterpret_cast<sockaddr*>(&from), &length);
        if (size < 0) {
            const int code = last_error();
            if (would_block(code)) return 0;
            if (skip_and_retry(code)) {
                if (unreachable_report(code)) ++impl_->unreachable;
                continue;
            }
            return -1;
        }
        if (size == 0) continue; // an empty datagram
        bool matched = false;
        for (unsigned index = 0; index < link_peers && !matched; ++index) {
            if (!impl_->known[index] || from.sin_family != AF_INET) continue;
            if (from.sin_port == impl_->peers[index].sin_port && std::memcmp(&from.sin_addr, &impl_->peers[index].sin_addr, sizeof from.sin_addr) == 0) {
                peer = index;
                matched = true;
            }
        }
        if (matched) return static_cast<int>(size);
        ++impl_->foreign;
        if (from.sin_family == AF_INET) impl_->stranger = from;
    }
    return 0;
}

// The lobby's view of the same socket: any address.
bool UdpLink::send_to(const Address& to, const std::uint8_t* data, std::size_t size) noexcept {
    // max_wire: a relay server passes on session datagrams in their envelope.
    if (impl_ == nullptr || impl_->handle == no_socket || to.port == 0 || data == nullptr || size == 0 || size > max_wire) return false;
    sockaddr_in address;
    std::memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons(to.port);
    address.sin_addr.s_addr = htonl(to.host);
    const auto sent = ::sendto(impl_->handle, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                               reinterpret_cast<const sockaddr*>(&address), static_cast<socklen>(sizeof address));
    return sent == static_cast<decltype(sent)>(size);
}

int UdpLink::receive_from(Address& from, std::uint8_t* buffer, std::size_t capacity) noexcept {
    if (impl_ == nullptr || impl_->handle == no_socket || buffer == nullptr || capacity == 0) return -1;
    for (unsigned attempt = 0; attempt < 64; ++attempt) { // bounded, as receive(): per-datagram errors are skipped
        sockaddr_in sender;
        socklen length = static_cast<socklen>(sizeof sender);
        const auto size = ::recvfrom(impl_->handle, reinterpret_cast<char*>(buffer), static_cast<int>(capacity), 0,
                                     reinterpret_cast<sockaddr*>(&sender), &length);
        if (size < 0) {
            const int code = last_error();
            if (would_block(code)) return 0;
            if (skip_and_retry(code)) {
                if (unreachable_report(code)) ++impl_->unreachable;
                continue;
            }
            return -1;
        }
        if (size == 0 || sender.sin_family != AF_INET) continue;
        from.host = ntohl(sender.sin_addr.s_addr);
        from.port = ntohs(sender.sin_port);
        return static_cast<int>(size);
    }
    return 0;
}

bool resolve_address(const std::string& text, std::uint16_t default_port, Address& out, std::string& error) {
    out = Address{};
    std::string host = text;
    unsigned long port = default_port;
    if (const auto colon = host.rfind(':'); colon != std::string::npos) {
        const std::string digits = host.substr(colon + 1);
        if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos) { error = "the port after ':' must be a number from 1 to 65535"; return false; }
        port = std::stoul(digits);
        host.resize(colon);
    }
    if (host.empty() || host.size() > 253 || port == 0 || port > 65535) { error = host.empty() ? "no address was given" : "the port must be a number from 1 to 65535"; return false; }
    for (const char c : host)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) { error = "an address is a.b.c.d or a name of letters, digits, '.' and '-'"; return false; }
    const bool started = platform_start();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* list = nullptr;
    const int code = started ? getaddrinfo(host.c_str(), nullptr, &hints, &list) : -1;
    bool found = false;
    for (const addrinfo* at = list; code == 0 && at != nullptr && !found; at = at->ai_next) {
        if (at->ai_family != AF_INET || at->ai_addr == nullptr) continue;
        out.host = ntohl(reinterpret_cast<const sockaddr_in*>(at->ai_addr)->sin_addr.s_addr);
        out.port = static_cast<std::uint16_t>(port);
        found = true;
    }
    if (list != nullptr) freeaddrinfo(list);
    if (started) platform_stop();
    if (!found) error = "the name " + host + " was not found";
    return found;
}

void local_ipv4(std::vector<std::uint32_t>& found, std::uint32_t& route) {
    found.clear();
    route = 0;
    if (!platform_start()) return;
    sockaddr_in elsewhere{}, own{};
    elsewhere.sin_family = AF_INET;
    elsewhere.sin_port = htons(9);
    elsewhere.sin_addr.s_addr = htonl((192u << 24) | (2u << 8) | 1u); // 192.0.2.1: "connecting" a UDP socket sends nothing
#ifdef _WIN32
    char name[256] = "";
    addrinfo hints{};
    hints.ai_family = AF_INET;
    addrinfo* list = nullptr;
    if (gethostname(name, sizeof name) == 0 && getaddrinfo(name, nullptr, &hints, &list) == 0) {
        for (const addrinfo* at = list; at != nullptr; at = at->ai_next)
            if (at->ai_family == AF_INET && at->ai_addr != nullptr) found.push_back(ntohl(reinterpret_cast<const sockaddr_in*>(at->ai_addr)->sin_addr.s_addr));
        freeaddrinfo(list);
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (const ifaddrs* at = list; at != nullptr; at = at->ifa_next)
            if (at->ifa_addr != nullptr && at->ifa_addr->sa_family == AF_INET) found.push_back(ntohl(reinterpret_cast<const sockaddr_in*>(at->ifa_addr)->sin_addr.s_addr));
        freeifaddrs(list);
    }
#endif
    const socket_t probe = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (probe != no_socket) {
        socklen length = static_cast<socklen>(sizeof own);
        if (::connect(probe, reinterpret_cast<const sockaddr*>(&elsewhere), static_cast<socklen>(sizeof elsewhere)) == 0 &&
            ::getsockname(probe, reinterpret_cast<sockaddr*>(&own), &length) == 0)
            route = ntohl(own.sin_addr.s_addr);
        close_socket(probe);
    }
    platform_stop();
}

} // namespace sk2::net
