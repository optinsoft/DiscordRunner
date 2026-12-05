#pragma once
// Local relay for the redirector (Wintun backend).
//
// The redirector reflects client packets to a local port (see redirector_wintun.c);
// the "source" address of a reflected packet equals the original destination, and the
// destination port is the local proxy port. The local proxy resolves the real
// destination via redir_lookup() and connects it:
//   is_target == 1  -> through the SOCKS5 server (traffic of a target process, i.e. Discord)
//   is_target == 0  -> directly through the physical interface (all other system traffic)
//
// TCP and UDP are supported (UDP - via SOCKS5 UDP ASSOCIATE, RFC 1928).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <stdint.h>
#include <stdio.h>
#include <string>

struct ProxyConfig {
    uint16_t tcp_port = 7800;       // local TCP relay port
    uint16_t udp_port = 7800;       // local UDP relay port
    bool     no_udp   = false;      // --no-udp: do not tunnel UDP
    bool     notify   = true;       // "Discord closed" tray notification
    bool     launch   = true;       // auto-start Discord when DiscordRunner starts
    bool     verbose  = false;      // --verbose: log direct (non-target) traffic too

    std::string proxy_host;         // SOCKS5 server host
    uint16_t    proxy_port = 1080;
    std::string proxy_user, proxy_pass;
    sockaddr_storage proxy_addr{};  // resolved SOCKS5 server address
    int         proxy_addrlen = 0;
};

// Timestamped log (written by the main thread and by relay threads).
void proxy_log(const char* fmt, ...);

// Same for wide (localized) format strings; the output is converted to UTF-8.
void proxy_logw(const wchar_t* fmt, ...);

// wide -> UTF-8 conversion (for console/file output).
std::string utf8(const wchar_t* w);

// Also duplicate the log into a file (when the console is hidden).
void proxy_log_set_file(FILE* f);

// Start the relay (listening sockets + threads). 0 = success.
int  proxy_start(const ProxyConfig& cfg);

// Stop: close the listening sockets (worker threads exit on their own).
void proxy_stop();
