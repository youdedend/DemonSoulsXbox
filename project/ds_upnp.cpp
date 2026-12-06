/* Demon's Souls co-op: ask the host's router to open the co-op ports (see ds_upnp.h, docs/COOP_DEV.md).
 *
 * Two ways in, tried in this order:
 *   UPnP IGD: SSDP M-SEARCH on 239.255.255.250:1900, fetch the device description the router names (LOCATION),
 *             find its WANIPConnection or WANPPPConnection service and send it SOAP actions over HTTP/1.1.
 *   NAT-PMP:  RFC 6886, UDP 5351 on the default gateway, for routers that have no IGD (Apple's, some others).
 * A tiny HTTP client and a tag finder stand in for curl and an XML parser: router descriptions are small, and
 * pulling either library into the game for this would cost more than it saves.
 *
 * Etiquette with someone else's network: a port already forwarded to another device is reported, never taken
 * over (GetSpecificPortMappingEntry first, and the router's own error 718); a forwarding to this machine that the
 * player made by hand (another description) is used as it is and never removed; on close only what this file added
 * (or adopted: one with our description to this machine, left by a run that was killed) is deleted, and only once
 * the router confirms it still points here. A router that does not answer on the way out is left alone: the lease
 * runs out by itself, and the game's exit is never held up more than a few seconds.
 *
 * A native test: clang++ -std=c++17 -DDS_UPNP_MAIN ds_upnp.cpp -lpthread, then --info (only reads from the
 * router), --open / --close (change its forwardings). */
#include "ds_upnp.h"
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef PS3RECOMP_UWP
/* iphlpapi is included on desktop for its adapter types, but no iphlpapi
 * function is actually called (UPnP/IGD discovery here is pure Winsock SSDP +
 * NAT-PMP). iphlpapi's adapter-address APIs are desktop-only, so the include
 * and its import lib are skipped under UWP. */
#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")
#endif
#pragma comment(lib, "ws2_32.lib")
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define close_sock closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#include <net/if.h>
#include <net/route.h>
#endif
typedef int sock_t;
#define BAD_SOCK (-1)
#define close_sock close
#endif
/* A router that drops the connection mid-reply must not kill the game with SIGPIPE (see ds_coop_server.cpp). */
#if defined(MSG_NOSIGNAL)
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif

namespace {

/* How our forwardings show on the router's page. Plain ASCII on purpose: some routers escape or drop punctuation
 * when they store it, and the description is how a later run (or close) tells ours from the player's. */
const char* const DESC = "DemonsSouls coop";
const unsigned DISCOVER_MS = 2000;                 /* SSDP: answers come within MX = 1 s, plus slack */
const unsigned HTTP_MS = 3000;                     /* one description fetch or SOAP call */
const unsigned CLOSE_MS = 1000;                    /* removing at exit should not hold the game up long */
const unsigned CLOSE_TOTAL_MS = 2600;              /* all of ds_upnp_close, waiting for a running open included */
const unsigned REDISCOVER_S = 30;                  /* after a failed discovery, do not search again sooner */
const unsigned PMP_DEFAULT_LEASE = 7200;           /* NAT-PMP has no "permanent"; RFC 6886 suggests 2 hours */
const char* const PERMANENT_NOTE = "The router only keeps permanent forwards: they are removed when the game quits "
                                   "normally.";

typedef std::chrono::steady_clock clk;
long long ms_left(clk::time_point end)
{
    return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(end - clk::now()).count();
}

/* Raised by ds_upnp_close before it waits for anything: whatever is talking to the router gives up quickly (the
 * open loop and the renew thread return between calls, and a call in flight shrinks to CLOSE_MS). A count, so two
 * closes at once do not lower it under each other. */
std::atomic<int> g_closing{0};
bool closing() { return g_closing.load(std::memory_order_acquire) > 0; }

/* The deadline of one network exchange, cut down to CLOSE_MS from its start as soon as the game is closing. */
struct Deadline {
    clk::time_point start, end;
    explicit Deadline(unsigned ms) : start(clk::now()), end(start + std::chrono::milliseconds(ms)) {}
    long long left()
    {
        if (closing()) {
            clk::time_point cut = start + std::chrono::milliseconds(CLOSE_MS);
            if (cut < end) end = cut;
        }
        return ms_left(end);
    }
};

bool net_init()
{
#ifdef _WIN32
    /* Reference counted by Winsock, so it does not matter that the co-op server may have done it already. */
    static bool ok = [] { WSADATA w; return WSAStartup(MAKEWORD(2, 2), &w) == 0; }();
    return ok;
#else
    return true;
#endif
}

void no_sigpipe(sock_t s)
{
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)s;
#endif
}

void set_nonblocking(sock_t s, bool on)
{
#ifdef _WIN32
    u_long v = on ? 1 : 0;
    ioctlsocket(s, FIONBIO, &v);
#else
    int f = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, on ? (f | O_NONBLOCK) : (f & ~O_NONBLOCK));
#endif
}

/* Wait until s is readable (or writable), or has an error to report, at most ms. True = the next recv / send /
 * SO_ERROR will not block, and says how it went. */
bool wait_sock(sock_t s, bool write, long long ms)
{
    if (ms < 0) ms = 0;
#ifdef _WIN32
    fd_set fs, ex;
    FD_ZERO(&fs);
    FD_ZERO(&ex);
    FD_SET(s, &fs);
    FD_SET(s, &ex);   /* Windows reports a failed connect here, not as writable */
    timeval tv;
    tv.tv_sec = (long)(ms / 1000);
    tv.tv_usec = (long)(ms % 1000) * 1000;
    int n = select(0, write ? nullptr : &fs, write ? &fs : nullptr, &ex, &tv);   /* nfds is ignored on Windows */
    return n > 0;
#else
    /* poll, not select: a descriptor past FD_SETSIZE (a game has many open) would overrun an fd_set. */
    pollfd p;
    p.fd = s;
    p.events = write ? POLLOUT : POLLIN;
    p.revents = 0;
    int n = poll(&p, 1, (int)std::min<long long>(ms, 1 << 30));
    return n > 0 && (p.revents & (p.events | POLLERR | POLLHUP | POLLNVAL));
#endif
}

/* wait_sock until d runs out, in short slices so that a close in the meantime is noticed. */
bool wait_for(sock_t s, bool write, Deadline& d)
{
    while (true) {
        long long left = d.left();
        if (left <= 0) return false;
        if (wait_sock(s, write, std::min<long long>(left, 100))) return true;
    }
}

std::string ip_str(in_addr a)
{
    char b[INET_ADDRSTRLEN] = "";
    inet_ntop(AF_INET, &a, b, sizeof b);
    return b;
}

bool parse_ip(const std::string& s, in_addr* a)
{
    return inet_pton(AF_INET, s.c_str(), a) == 1;
}

bool ieq(const std::string& a, const char* b)
{
    size_t n = strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    return true;
}

std::string trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a])) a++;
    while (b > a && isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

/* The value of header name in a block of "Name: value" lines, case-insensitive as HTTP wants. */
std::string header(const std::string& head, const char* name)
{
    size_t at = 0;
    while (at < head.size()) {
        size_t eol = head.find('\n', at);
        if (eol == std::string::npos) eol = head.size();
        std::string line = head.substr(at, eol - at);
        size_t colon = line.find(':');
        if (colon != std::string::npos && ieq(trim(line.substr(0, colon)), name)) return trim(line.substr(colon + 1));
        at = eol + 1;
    }
    return "";
}

/* ---- URLs and HTTP ---------------------------------------------------------------------------------------- */

struct Url { std::string host; unsigned port = 80; std::string path = "/"; };

/* Routers only ever hand out http:// with a literal IPv4 host here, so that is all this understands. */
bool parse_url(const std::string& u, Url* out)
{
    if (u.compare(0, 7, "http://") != 0) return false;
    size_t hs = 7, pe = u.find('/', hs);
    std::string hp = u.substr(hs, pe == std::string::npos ? std::string::npos : pe - hs);
    out->path = pe == std::string::npos ? "/" : u.substr(pe);
    size_t colon = hp.rfind(':');
    out->port = 80;
    if (colon != std::string::npos) {
        out->port = (unsigned)atoi(hp.c_str() + colon + 1);
        hp.resize(colon);
    }
    out->host = hp;
    in_addr a;
    return out->port > 0 && out->port < 65536 && parse_ip(hp, &a);
}

/* controlURL may be absolute, absolute-path, or relative to URLBase (UPnP 1.0) or else the description's URL. */
std::string resolve_url(const std::string& base, const std::string& ref)
{
    if (ref.compare(0, 7, "http://") == 0) return ref;
    Url b;
    if (!parse_url(base, &b)) return "";
    std::string root = "http://" + b.host + ":" + std::to_string(b.port);
    if (!ref.empty() && ref[0] == '/') return root + ref;
    std::string dir = b.path.substr(0, b.path.rfind('/') + 1);
    return root + dir + ref;
}

std::string dechunk(const std::string& body)
{
    std::string out;
    size_t at = 0;
    while (at < body.size()) {
        size_t eol = body.find("\r\n", at);
        if (eol == std::string::npos) break;
        unsigned long n = strtoul(body.c_str() + at, nullptr, 16);   /* stops at ';' extensions too */
        at = eol + 2;
        if (n == 0 || at + n > body.size()) break;
        out.append(body, at, n);
        at += n + 2;
    }
    return out;
}

/* One HTTP/1.1 request with Connection: close. Returns the status (0 = no answer), the body in *body. */
int http(const char* method, const Url& u, const std::string& extra_headers, const std::string& req_body,
         std::string* body, unsigned timeout_ms)
{
    body->clear();
    if (closing() && timeout_ms > CLOSE_MS) timeout_ms = CLOSE_MS;
    Deadline end(timeout_ms);
    sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)u.port);
    if (!parse_ip(u.host, &sa.sin_addr)) return 0;
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == BAD_SOCK) return 0;
    no_sigpipe(s);
    set_nonblocking(s, true);
    int rc = connect(s, (sockaddr*)&sa, sizeof sa);
    if (rc != 0) {
#ifdef _WIN32
        bool pending = WSAGetLastError() == WSAEWOULDBLOCK;
#else
        bool pending = errno == EINPROGRESS;
#endif
        int err = 0;
        socklen_t el = sizeof err;
        if (!pending || !wait_for(s, true, end) ||
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &el) != 0 || err != 0) {
            close_sock(s);
            return 0;
        }
    }
    std::string req = std::string(method) + " " + u.path + " HTTP/1.1\r\n"
                      "Host: " + u.host + ":" + std::to_string(u.port) + "\r\n"
                      "Connection: close\r\n" + extra_headers;
    if (!req_body.empty() || strcmp(method, "POST") == 0)
        req += "Content-Length: " + std::to_string(req_body.size()) + "\r\n";
    req += "\r\n" + req_body;
    size_t sent = 0;
    while (sent < req.size()) {
        if (!wait_for(s, true, end)) { close_sock(s); return 0; }
        int n = (int)send(s, req.data() + sent, (int)(req.size() - sent), SEND_FLAGS);
        if (n <= 0) { close_sock(s); return 0; }
        sent += (size_t)n;
    }
    /* Read until the server closes, the declared length is in, or the last chunk; whichever comes first. */
    std::string resp;
    size_t head_end = std::string::npos;
    long long want = -1;
    bool chunked = false;
    char buf[4096];
    while (resp.size() < (256u << 10)) {
        if (!wait_for(s, false, end)) break;
        int n = (int)recv(s, buf, sizeof buf, 0);
        if (n <= 0) break;
        resp.append(buf, (size_t)n);
        if (head_end == std::string::npos && (head_end = resp.find("\r\n\r\n")) != std::string::npos) {
            std::string head = resp.substr(0, head_end);
            std::string te = header(head, "Transfer-Encoding"), cl = header(head, "Content-Length");
            chunked = !te.empty() && te.find("hunked") != std::string::npos;
            if (!chunked && !cl.empty()) want = atoll(cl.c_str());
        }
        if (head_end != std::string::npos) {
            size_t got = resp.size() - head_end - 4;
            if (want >= 0 && (long long)got >= want) break;
            if (chunked && resp.size() >= 5 && resp.compare(resp.size() - 5, 5, "0\r\n\r\n") == 0) break;
        }
    }
    close_sock(s);
    if (head_end == std::string::npos || resp.compare(0, 5, "HTTP/") != 0) return 0;
    size_t sp = resp.find(' ');
    int status = sp == std::string::npos ? 0 : atoi(resp.c_str() + sp + 1);
    *body = resp.substr(head_end + 4);
    if (chunked) *body = dechunk(*body);
    else if (want >= 0 && (long long)body->size() > want) body->resize((size_t)want);
    return status;
}

/* ---- the little XML we need --------------------------------------------------------------------------------- */

/* XML's escapes back to the characters: the five named ones and &#NN; / &#xNN; (written out as UTF-8). Anything
 * else that starts with '&' is kept as it is. */
std::string xml_unescape(const std::string& s)
{
    if (s.find('&') == std::string::npos) return s;
    std::string out;
    for (size_t i = 0; i < s.size();) {
        size_t semi = s[i] == '&' ? s.find(';', i) : std::string::npos;
        if (semi != std::string::npos && semi - i <= 10) {
            std::string ent = s.substr(i + 1, semi - i - 1);
            long cp = -1;
            if (ent == "amp") cp = '&';
            else if (ent == "lt") cp = '<';
            else if (ent == "gt") cp = '>';
            else if (ent == "quot") cp = '"';
            else if (ent == "apos") cp = '\'';
            else if (ent.size() > 1 && ent[0] == '#') {
                bool hex = ent[1] == 'x' || ent[1] == 'X';
                const char* digits = ent.c_str() + (hex ? 2 : 1);
                char* stop = nullptr;
                unsigned long v = *digits ? strtoul(digits, &stop, hex ? 16 : 10) : 0;
                if (stop && !*stop && v > 0 && v <= 0x10FFFF && !(v >= 0xD800 && v <= 0xDFFF)) cp = (long)v;
            }
            if (cp >= 0) {
                if (cp < 0x80) out += (char)cp;
                else if (cp < 0x800) { out += (char)(0xC0 | cp >> 6); out += (char)(0x80 | (cp & 0x3F)); }
                else if (cp < 0x10000) {
                    out += (char)(0xE0 | cp >> 12); out += (char)(0x80 | (cp >> 6 & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
                } else {
                    out += (char)(0xF0 | cp >> 18); out += (char)(0x80 | (cp >> 12 & 0x3F));
                    out += (char)(0x80 | (cp >> 6 & 0x3F)); out += (char)(0x80 | (cp & 0x3F));
                }
                i = semi + 1;
                continue;
            }
        }
        out += s[i++];
    }
    return out;
}

/* Text of the first <name> (or <prefix:name>) element in s[from, to), and where it ends in *after. Good enough for
 * device descriptions and SOAP replies, which never nest an element inside one of these. */
bool xml_find(const std::string& s, const char* name, size_t from, size_t to, std::string* val, size_t* after)
{
    std::string n = name;
    size_t at = from;
    while (true) {
        at = s.find(n, at);
        if (at == std::string::npos || at >= to) return false;
        size_t e = at + n.size();
        bool open_ok = at > 0 && (s[at - 1] == '<' || s[at - 1] == ':');
        if (open_ok && s[at - 1] == ':') {   /* the prefix must belong to an opening tag, not </x:name> */
            size_t lt = s.rfind('<', at);
            open_ok = lt != std::string::npos && s[lt + 1] != '/' && s.find_first_of(" />", lt + 1) >= at - 1;
        }
        if (open_ok && e < s.size() && (s[e] == '>' || s[e] == ' ' || s[e] == '/')) {
            size_t gt = s.find('>', e);
            if (gt == std::string::npos) return false;
            if (s[gt - 1] == '/') { val->clear(); if (after) *after = gt + 1; return true; }   /* <name/> */
            size_t close = s.find("</", gt + 1);
            if (close == std::string::npos) return false;
            *val = trim(xml_unescape(s.substr(gt + 1, close - gt - 1)));
            if (after) *after = close;
            return true;
        }
        at = e;
    }
}

std::string xml_val(const std::string& s, const char* name)
{
    std::string v;
    return xml_find(s, name, 0, s.size(), &v, nullptr) ? v : std::string();
}

/* ---- state ---------------------------------------------------------------------------------------------------- */

struct Igd {
    bool ok = false;
    std::string service;   /* urn:schemas-upnp-org:service:WANIPConnection:1, ... */
    std::string control;   /* absolute control URL */
    Url url;
    std::string lan_ip;    /* this machine's address on the router's side */
};

struct Mapping {
    bool tcp;
    unsigned short port;
    bool pmp;              /* added through NAT-PMP, else IGD */
    unsigned lease;        /* what the router granted; 0 = permanent, no renewing */
};

struct State {
    std::mutex mu;                /* the router state and the network calls on it */
    std::mutex api;               /* one ds_upnp_open / ds_upnp_close at a time */
    Igd igd;
    Igd last_igd;                 /* the last one that worked, for removing what we added on it if a search fails */
    bool igd_tried = false;
    clk::time_point igd_when;     /* when discovery last ran, to space out searches after a failed one */
    std::string gateway;          /* NAT-PMP target, looked up again after a lookup that found no NAT-PMP */
    std::string ssdp_from;        /* who answered SSDP, a gateway guess when there is no IGD */
    std::vector<Mapping> maps;    /* what we added, to renew and to remove */
    unsigned lease_req = 0;
    std::mutex cv_mu;
    std::condition_variable cv;
    bool stop = false;
    std::thread* renew = nullptr; /* a pointer on purpose: a joinable std::thread destroyed at exit aborts */
};

/* Built on first use, not at start-up: the game may call in from another file's start-up code. */
State& st()
{
    static State* s = new State;   /* never destroyed, so the renew thread can never outlive it */
    return *s;
}

/* ---- SSDP discovery and the description --------------------------------------------------------------------- */

std::vector<std::string> ssdp_search(unsigned timeout_ms, std::string* responder)
{
    std::vector<std::string> locs;
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BAD_SOCK) return locs;
    unsigned char ttl = 2;   /* the router is one hop away; never let the search wander further */
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&ttl, sizeof ttl);
    sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(1900);
    parse_ip("239.255.255.250", &to.sin_addr);
    static const char* const targets[] = {
        "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
        "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
        "urn:schemas-upnp-org:service:WANIPConnection:1",
        "urn:schemas-upnp-org:service:WANPPPConnection:1",
    };
    clk::time_point end = clk::now() + std::chrono::milliseconds(timeout_ms);
    clk::time_point resend = clk::now();
    int rounds = 0;
    bool got = false;
    char buf[2048];
    while (ms_left(end) > 0) {
        if (rounds < 2 && clk::now() >= resend) {   /* UDP: say it twice in case one search is lost */
            for (const char* t : targets) {
                std::string m = std::string("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
                                            "MAN: \"ssdp:discover\"\r\nMX: 1\r\nST: ") + t + "\r\n\r\n";
                sendto(s, m.data(), (int)m.size(), 0, (sockaddr*)&to, sizeof to);
            }
            rounds++;
            resend = clk::now() + std::chrono::milliseconds(700);
        }
        if (closing()) break;   /* nothing found now would be used */
        long long wait = ms_left(end);
        if (rounds < 2) wait = std::min<long long>(wait, ms_left(resend));
        if (!wait_sock(s, false, std::min<long long>(wait, 100))) continue;
        sockaddr_in from;
        socklen_t fl = sizeof from;
        int n = (int)recvfrom(s, buf, sizeof buf - 1, 0, (sockaddr*)&from, &fl);
        if (n <= 0) continue;
        std::string r(buf, (size_t)n);
        std::string loc = header(r, "LOCATION");
        if (loc.empty()) continue;
        bool dup = false;
        for (const std::string& l : locs) dup |= l == loc;
        if (!dup) locs.push_back(loc);
        if (responder && responder->empty()) *responder = ip_str(from.sin_addr);
        /* The router answers for each target within a moment; once one is in, stop soon after. */
        if (!got) {
            got = true;
            clk::time_point soon = clk::now() + std::chrono::milliseconds(300);
            if (soon < end) end = soon;
        }
    }
    close_sock(s);
    return locs;
}

/* This machine's address as seen from ip: what the route to it would leave from. connect() on UDP sends nothing. */
std::string local_addr_towards(const std::string& ip)
{
    sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(1900);
    if (!parse_ip(ip, &sa.sin_addr)) return "";
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BAD_SOCK) return "";
    std::string out;
    sockaddr_in me;
    socklen_t ml = sizeof me;
    if (connect(s, (sockaddr*)&sa, sizeof sa) == 0 && getsockname(s, (sockaddr*)&me, &ml) == 0)
        out = ip_str(me.sin_addr);
    close_sock(s);
    return out == "0.0.0.0" ? "" : out;
}

struct SoapResult { int http = 0; int error = 0; std::string desc; std::string body; };

SoapResult soap(const Igd& g, const char* action, const std::string& args, unsigned timeout_ms)
{
    SoapResult r;
    std::string env = "<?xml version=\"1.0\"?>\r\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>"
        "<u:" + std::string(action) + " xmlns:u=\"" + g.service + "\">" + args +
        "</u:" + action + "></s:Body></s:Envelope>\r\n";
    std::string hdr = "Content-Type: text/xml; charset=\"utf-8\"\r\n"
                      "SOAPAction: \"" + g.service + "#" + action + "\"\r\n";
    r.http = http("POST", g.url, hdr, env, &r.body, timeout_ms);
    if (r.http != 200) {
        std::string code = xml_val(r.body, "errorCode");
        r.error = code.empty() ? -1 : atoi(code.c_str());
        r.desc = xml_val(r.body, "errorDescription");
    }
    return r;
}

std::string arg(const char* name, const std::string& v) { return "<" + std::string(name) + ">" + v + "</" + name + ">"; }

/* The WAN connection services of one description, best first. */
std::vector<std::pair<std::string, std::string>> wan_services(const std::string& desc, const std::string& location)
{
    std::vector<std::pair<std::string, std::string>> found;   /* (service type, absolute control URL) */
    std::string base = xml_val(desc, "URLBase");
    if (base.empty()) base = location;
    size_t at = 0;
    while (true) {
        size_t sv = desc.find("<service>", at);
        if (sv == std::string::npos) sv = desc.find("<service ", at);
        if (sv == std::string::npos) break;
        size_t end = desc.find("</service>", sv);
        if (end == std::string::npos) break;
        std::string type, ctl;
        xml_find(desc, "serviceType", sv, end, &type, nullptr);
        xml_find(desc, "controlURL", sv, end, &ctl, nullptr);
        at = end + 10;
        if (ctl.empty()) continue;
        int rank = type.find(":service:WANIPConnection:2") != std::string::npos ? 0
                 : type.find(":service:WANIPConnection:1") != std::string::npos ? 1
                 : type.find(":service:WANPPPConnection:1") != std::string::npos ? 2 : -1;
        if (rank < 0) continue;
        std::string url = resolve_url(base, ctl);
        if (url.empty()) url = resolve_url(location, ctl);
        if (url.empty()) continue;
        size_t pos = 0;
        while (pos < found.size()) {
            const std::string& t = found[pos].first;
            int r2 = t.find("WANIPConnection:2") != std::string::npos ? 0 : t.find("WANIPConnection:1") != std::string::npos ? 1 : 2;
            if (rank < r2) break;
            pos++;
        }
        found.insert(found.begin() + (std::ptrdiff_t)pos, std::make_pair(type, url));
    }
    return found;
}

bool usable_ext(const std::string& ip)
{
    in_addr a;
    return !ip.empty() && parse_ip(ip, &a) && a.s_addr != 0;
}

bool have_pmp_maps();
void forget_gateway();

/* Find the router's IGD and keep it. again = look afresh even though one was found (it may have restarted with a
 * new control URL). A failed search is not final, since the router may only have been slow or still booting: it
 * runs again on the next call, but not within REDISCOVER_S of the last one (each costs DISCOVER_MS or more). A
 * router with both an IP and a PPP service (or several WAN links) usually has only one connected: prefer the one
 * that knows its external address. Call with st().mu held. */
bool find_igd(bool again)
{
    State& S = st();
    if (S.igd_tried) {
        if (S.igd.ok && !again) return true;
        if (!S.igd.ok && clk::now() - S.igd_when < std::chrono::seconds(REDISCOVER_S)) return false;
    }
    if (closing()) return S.igd.ok;   /* a search now would only hold the exit up */
    if (!net_init()) return false;
    S.igd_tried = true;
    S.igd_when = clk::now();
    if (S.igd.ok) S.last_igd = S.igd;
    S.igd = Igd();
    S.ssdp_from.clear();
    std::vector<std::string> locs = ssdp_search(DISCOVER_MS, &S.ssdp_from);
    Igd first;
    for (const std::string& loc : locs) {
        if (closing()) break;
        Url u;
        if (!parse_url(loc, &u)) continue;
        std::string desc;
        if (http("GET", u, "", "", &desc, HTTP_MS) != 200) continue;
        for (auto& svc : wan_services(desc, loc)) {
            if (closing()) break;
            Igd g;
            g.service = svc.first;
            g.control = svc.second;
            if (!parse_url(g.control, &g.url)) continue;
            g.lan_ip = local_addr_towards(g.url.host);
            if (g.lan_ip.empty()) continue;
            g.ok = true;
            SoapResult r = soap(g, "GetExternalIPAddress", "", HTTP_MS);
            if (r.http == 200 && usable_ext(xml_val(r.body, "NewExternalIPAddress"))) {
                S.igd = S.last_igd = g;
                S.igd_when = clk::now();
                return true;
            }
            if (!first.ok) first = g;
        }
    }
    S.igd = first;
    if (S.igd.ok) S.last_igd = S.igd;
    S.igd_when = clk::now();   /* the 30 s count from the end: a slow search must not run back to back */
    if (!S.igd.ok) forget_gateway();   /* the network may have changed under us: look the gateway up again too */
    return S.igd.ok;
}

/* ---- NAT-PMP (RFC 6886) ----------------------------------------------------------------------------------------- */

std::string default_gateway()
{
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    MIB_IPFORWARDROW row;
    in_addr probe;
    parse_ip("1.1.1.1", &probe);   /* any internet address: we only want the route, nothing is sent */
    if (GetBestRoute(probe.s_addr, 0, &row) == NO_ERROR && row.dwForwardNextHop != 0) {
        in_addr a;
        a.s_addr = row.dwForwardNextHop;
        return ip_str(a);
    }
#elif defined(PS3RECOMP_UWP)
    /* GetBestRoute is WINAPI_PARTITION_DESKTOP in iphlpapi.h (only
     * GetBestInterfaceEx is APP-family), and MIB_IPFORWARDROW lives in
     * ipmib.h, which is desktop-only as well. There is no AppContainer
     * equivalent, so NAT-PMP gets no gateway here and returns empty; UPnP/IGD
     * over SSDP is unaffected, and it is the path that actually gets used,
     * since it needs no gateway address. */
#elif defined(__linux__)
    if (FILE* f = fopen("/proc/net/route", "r")) {
        char line[256];
        std::string gw;
        while (gw.empty() && fgets(line, sizeof line, f)) {
            char ifc[64];
            unsigned long dest, gate, flags;
            /* The addresses are printed as the raw 32-bit words, so they load straight back into s_addr. */
            if (sscanf(line, "%63s %lx %lx %lx", ifc, &dest, &gate, &flags) == 4 && dest == 0 && (flags & 2) && gate) {
                in_addr a;
                a.s_addr = (uint32_t)gate;
                gw = ip_str(a);
            }
        }
        fclose(f);
        if (!gw.empty()) return gw;
    }
#elif defined(__APPLE__)
    /* The routing table as the kernel dumps it for `netstat -rn`: one rt_msghdr per route, each followed by the
     * sockaddrs its rtm_addrs bits name, in RTAX order, each padded to a 4-byte boundary (a zero sa_len still takes
     * 4 bytes). The default route is the one whose destination is 0.0.0.0; its RTAX_GATEWAY is the router. */
    {
        int mib[6] = {CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_GATEWAY};
        size_t len = 0;
        std::vector<char> buf;
        /* The table can grow between the two calls: retry a few times with room to spare. */
        for (int tries = 0; tries < 3; tries++) {
            if (sysctl(mib, 6, nullptr, &len, nullptr, 0) != 0 || len == 0) { len = 0; break; }
            len += len / 4 + 512;
            buf.resize(len);
            if (sysctl(mib, 6, buf.data(), &len, nullptr, 0) == 0) break;
            len = 0;
            if (errno != ENOMEM) break;
        }
        std::string gw, scoped;
        const size_t align = sizeof(uint32_t);
        for (size_t at = 0; at + sizeof(rt_msghdr) <= len && gw.empty();) {
            const rt_msghdr* rtm = (const rt_msghdr*)(buf.data() + at);
            if (rtm->rtm_msglen < sizeof(rt_msghdr) || at + rtm->rtm_msglen > len) break;
            size_t next = at + rtm->rtm_msglen;
            if (rtm->rtm_version == RTM_VERSION && (rtm->rtm_flags & RTF_GATEWAY) && (rtm->rtm_flags & RTF_UP)) {
                const sockaddr* addrs[RTAX_MAX] = {};
                size_t p = at + sizeof(rt_msghdr);
                for (int i = 0; i < RTAX_MAX && p < next; i++) {
                    if (!(rtm->rtm_addrs & (1 << i))) continue;
                    const sockaddr* sa = (const sockaddr*)(buf.data() + p);
                    size_t l = sa->sa_len ? (((size_t)sa->sa_len + align - 1) & ~(align - 1)) : align;
                    if (p + l > next) break;
                    addrs[i] = sa;
                    p += l;
                }
                const sockaddr* dst = addrs[RTAX_DST];
                const sockaddr* via = addrs[RTAX_GATEWAY];
                const size_t need = offsetof(sockaddr_in, sin_addr) + sizeof(in_addr);
                if (dst && via && dst->sa_family == AF_INET && dst->sa_len >= need && via->sa_family == AF_INET &&
                    via->sa_len >= need) {
                    in_addr d, g;
                    memcpy(&d, (const char*)dst + offsetof(sockaddr_in, sin_addr), sizeof d);
                    memcpy(&g, (const char*)via + offsetof(sockaddr_in, sin_addr), sizeof g);
                    if (d.s_addr == 0 && g.s_addr != 0) {
#ifdef RTF_IFSCOPE
                        /* A route scoped to one interface (a second network, a VPN's) is only a fallback. */
                        if (rtm->rtm_flags & RTF_IFSCOPE) { if (scoped.empty()) scoped = ip_str(g); }
                        else
#endif
                        gw = ip_str(g);
                    }
                }
            }
            at = next;
        }
        if (gw.empty()) gw = scoped;
        if (!gw.empty()) return gw;
    }
#endif
    /* Elsewhere (and as a fallback): whoever answered SSDP, else the usual x.y.z.1 of our own network. */
    State& S = st();
    if (!S.ssdp_from.empty()) return S.ssdp_from;
    std::string me = local_addr_towards("1.1.1.1");
    size_t dot = me.rfind('.');
    return dot == std::string::npos ? "" : me.substr(0, dot) + ".1";
}

/* Whether S.gateway is still needed to remove a NAT-PMP mapping we made. */
bool have_pmp_maps()
{
    for (const Mapping& m : st().maps)
        if (m.pmp) return true;
    return false;
}

/* Drop the cached gateway so the next call looks it up again, unless our NAT-PMP mappings still live on it. */
void forget_gateway()
{
    if (!have_pmp_maps()) st().gateway.clear();
}

/* One request/answer to the gateway, retried from 250 ms doubling as RFC 6886 says, within timeout_ms. */
bool pmp_call(const std::string& gw, const unsigned char* req, int rlen, unsigned char* resp, int want, unsigned timeout_ms)
{
    sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(5351);
    if (!parse_ip(gw, &sa.sin_addr)) return false;
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BAD_SOCK) return false;
    /* connect() so only the gateway's answers come back to us (RFC 6886 says to ignore anyone else's). */
    if (connect(s, (sockaddr*)&sa, sizeof sa) != 0) { close_sock(s); return false; }
    if (closing() && timeout_ms > CLOSE_MS) timeout_ms = CLOSE_MS;
    Deadline end(timeout_ms);
    long long wait = 250;
    bool ok = false;
    while (!ok && end.left() > 0) {
        send(s, (const char*)req, rlen, 0);
        Deadline round((unsigned)std::min<long long>(wait, end.left()));
        while (wait_for(s, false, round)) {
            int n = (int)recv(s, (char*)resp, want, 0);
            /* An error answer may be shorter than a success; resp was zeroed, so the rest reads as 0. */
            if (n >= 4 && resp[0] == 0 && resp[1] == (unsigned char)(req[1] | 0x80)) { ok = true; break; }
        }
        wait *= 2;
    }
    close_sock(s);
    return ok;
}

unsigned be16(const unsigned char* p) { return (unsigned)p[0] << 8 | p[1]; }
uint32_t be32(const unsigned char* p) { return (uint32_t)be16(p) << 16 | be16(p + 2); }

bool pmp_external(const std::string& gw, std::string* ip, unsigned timeout_ms)
{
    unsigned char req[2] = {0, 0}, r[12] = {0};
    if (!pmp_call(gw, req, 2, r, 12, timeout_ms) || be16(r + 2) != 0) return false;
    in_addr a;
    memcpy(&a.s_addr, r + 8, 4);   /* already in network order */
    *ip = ip_str(a);
    return usable_ext(*ip);
}

/* Map (lifetime > 0) or unmap (lifetime 0). Returns the NAT-PMP result code, -1 = no answer; *got = the external
 * port and *life = the lifetime the gateway actually granted. */
int pmp_map(const std::string& gw, bool tcp, unsigned short port, unsigned lifetime, unsigned* got, unsigned* life,
            unsigned timeout_ms)
{
    unsigned char req[12] = {0, (unsigned char)(tcp ? 2 : 1), 0, 0,
                             (unsigned char)(port >> 8), (unsigned char)port,
                             (unsigned char)(lifetime ? port >> 8 : 0), (unsigned char)(lifetime ? port : 0),
                             (unsigned char)(lifetime >> 24), (unsigned char)(lifetime >> 16),
                             (unsigned char)(lifetime >> 8), (unsigned char)lifetime};
    unsigned char r[16] = {0};
    if (!pmp_call(gw, req, 12, r, 16, timeout_ms)) return -1;
    if (got) *got = be16(r + 10);
    if (life) *life = be32(r + 12);
    return (int)be16(r + 2);
}

/* ---- adding and removing ---------------------------------------------------------------------------------------- */

void appendf(std::string& s, const char* fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    s += b;
}

/* answered = the router replied at all (found or not); false = timeout or no connection, nothing is known. */
struct Entry {
    bool answered = false; bool found = false; std::string client; std::string desc; unsigned lease = 0; int error = 0;
};

Entry igd_get_entry(const Igd& g, bool tcp, unsigned short port, unsigned timeout_ms)
{
    Entry e;
    SoapResult r = soap(g, "GetSpecificPortMappingEntry",
                        arg("NewRemoteHost", "") + arg("NewExternalPort", std::to_string(port)) +
                        arg("NewProtocol", tcp ? "TCP" : "UDP"), timeout_ms);
    e.answered = r.http != 0;
    e.error = r.http == 200 ? 0 : r.error;
    if (r.http == 200) {
        e.found = true;
        e.client = xml_val(r.body, "NewInternalClient");
        e.desc = xml_val(r.body, "NewPortMappingDescription");
        e.lease = (unsigned)strtoul(xml_val(r.body, "NewLeaseDuration").c_str(), nullptr, 10);
    }
    return e;
}

/* Whether a description the router reports is ours: compared on letters and digits only, case-folded, so a router
 * that escapes, drops or upper-cases punctuation still matches (and so does the "Demon's Souls co-op" of earlier
 * builds, which reads the same that way). */
std::string desc_key(const std::string& d)
{
    std::string k;
    for (char c : d)
        if (isalnum((unsigned char)c)) k += (char)tolower((unsigned char)c);
    return k;
}

bool desc_matches(const std::string& d) { return desc_key(d) == desc_key(DESC); }

/* An IGD mapping this run has already added or adopted. */
bool recorded(bool tcp, unsigned short port)
{
    for (const Mapping& m : st().maps)
        if (!m.pmp && m.tcp == tcp && m.port == port) return true;
    return false;
}

/* 0 = mapped (*granted = lease the router took, 0 = permanent), else the UPnP error (718 = taken by someone else),
 * -1 = no answer. */
int igd_add(const Igd& g, bool tcp, unsigned short port, unsigned lease, unsigned* granted)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        if (closing()) return -1;
        std::string p = std::to_string(port);
        SoapResult r = soap(g, "AddPortMapping",
                            arg("NewRemoteHost", "") + arg("NewExternalPort", p) + arg("NewProtocol", tcp ? "TCP" : "UDP") +
                            arg("NewInternalPort", p) + arg("NewInternalClient", g.lan_ip) + arg("NewEnabled", "1") +
                            arg("NewPortMappingDescription", DESC) + arg("NewLeaseDuration", std::to_string(lease)),
                            HTTP_MS);
        if (r.http == 200) { *granted = lease; return 0; }
        /* OnlyPermanentLeasesSupported: take a permanent one (ds_upnp_open says so), removed by ds_upnp_close. */
        if (r.error == 725 && lease != 0) { lease = 0; continue; }
        return r.http == 0 ? -1 : r.error;
    }
    return -1;
}

const char* proto(bool tcp) { return tcp ? "TCP" : "UDP"; }

void remember(const Mapping& m)
{
    for (Mapping& x : st().maps)
        if (x.tcp == m.tcp && x.port == m.port && x.pmp == m.pmp) { x = m; return; }
    st().maps.push_back(m);
}

/* Open one port; true = it now reaches this machine. Appends to why only when something went wrong. Returns false
 * at once (and says nothing) when the game is closing. */
bool open_one(bool tcp, unsigned short port, unsigned lease, bool use_igd, const std::string& gw, std::string& why)
{
    State& S = st();
    if (closing()) return false;
    if (use_igd) {
        const Igd g = S.igd;   /* a copy: nothing below may see it change half way */
        Entry e = igd_get_entry(g, tcp, port, HTTP_MS);
        if (closing()) return false;
        bool here = e.found && e.client == g.lan_ip;
        if (e.found && !here) {
            appendf(why, "Port %u (%s) is already forwarded to another device on your network; it was left alone. ",
                    port, proto(tcp));
            return false;
        }
        /* Ours: added by this run, or carrying our description (left by a run that was killed before it could
         * remove it). Adopted: renewed and removed like one we added. Anything else to this machine is the
         * player's (or another program's): used as it is, never touched. */
        bool ours = here && (recorded(tcp, port) || desc_matches(e.desc));
        if (here && !ours) return true;
        unsigned granted = 0;
        int rc = igd_add(g, tcp, port, lease, &granted);
        if (rc == 0) { remember(Mapping{tcp, port, false, granted}); return true; }
        if (closing()) return false;
        if (ours) { remember(Mapping{tcp, port, false, e.lease}); return true; }   /* could not refresh: still ours */
        if (rc == 718)
            appendf(why, "Port %u (%s) is already forwarded to another device on your network; it was left alone. ",
                    port, proto(tcp));
        else if (rc == -1)
            appendf(why, "The router did not answer when asked to open port %u (%s). ", port, proto(tcp));
        else
            appendf(why, "The router refused to open port %u (%s) (UPnP error %d). ", port, proto(tcp), rc);
        return false;
    }
    unsigned life = lease ? lease : PMP_DEFAULT_LEASE, got = 0, granted = 0;
    int rc = pmp_map(gw, tcp, port, life, &got, &granted, HTTP_MS);
    if (rc == 0 && got == port) { remember(Mapping{tcp, port, true, granted ? granted : life}); return true; }
    if (rc == 0) {
        /* The friend types only an address, so a different outside port is no use: give it back. */
        pmp_map(gw, tcp, port, 0, nullptr, nullptr, CLOSE_MS);
        appendf(why, "Port %u (%s) is already in use on the router (it offered port %u instead). ", port, proto(tcp), got);
    } else if (rc == -1) {
        appendf(why, "The router did not answer when asked to open port %u (%s). ", port, proto(tcp));
    } else {
        appendf(why, "The router refused to open port %u (%s) (NAT-PMP result %d). ", port, proto(tcp), rc);
    }
    return false;
}

/* Remove one of our mappings. false = the router did not answer (so the caller stops asking it); a mapping left
 * behind that way simply runs out with its lease. */
bool close_one(const Mapping& m, unsigned timeout_ms)
{
    State& S = st();
    if (m.pmp) {
        if (S.gateway.empty()) return true;
        return pmp_map(S.gateway, m.tcp, m.port, 0, nullptr, nullptr, timeout_ms) != -1;
    }
    const Igd& g = S.igd.ok ? S.igd : S.last_igd;
    if (!g.ok) return true;
    /* Only once the router confirms it is still ours: the player may have pointed it somewhere else, or replaced
     * it with their own, in the meantime. Not found = already gone. No answer = nothing known: leave it alone. */
    clk::time_point t0 = clk::now();
    Entry e = igd_get_entry(g, m.tcp, m.port, timeout_ms);
    if (!e.answered) return false;
    if (!e.found || e.client != g.lan_ip || !desc_matches(e.desc)) return true;
    long long left = (long long)timeout_ms - (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 clk::now() - t0).count();
    if (left < 100) left = 100;   /* the lookup just answered, so the delete should too */
    SoapResult r = soap(g, "DeletePortMapping",
                        arg("NewRemoteHost", "") + arg("NewExternalPort", std::to_string(m.port)) +
                        arg("NewProtocol", proto(m.tcp)), (unsigned)left);
    return r.http != 0;
}

void stop_renew()
{
    State& S = st();
    if (!S.renew) return;
    {
        std::lock_guard<std::mutex> lk(S.cv_mu);
        S.stop = true;
    }
    S.cv.notify_all();
    S.renew->join();
    delete S.renew;
    S.renew = nullptr;
}

/* Re-ask for every mapping at half its lease, so the router never lets one lapse while the game runs. */
void renew_loop()
{
    State& S = st();
    while (true) {
        unsigned shortest = 0;
        {
            std::lock_guard<std::mutex> lk(S.mu);
            for (const Mapping& m : S.maps)
                if (m.lease && (!shortest || m.lease < shortest)) shortest = m.lease;
        }
        if (!shortest) return;   /* everything is permanent */
        unsigned wait_s = shortest / 2 < 30 ? 30 : shortest / 2;
        {
            std::unique_lock<std::mutex> lk(S.cv_mu);
            if (S.cv.wait_for(lk, std::chrono::seconds(wait_s), [&] { return S.stop; })) return;
        }
        if (closing()) return;
        std::lock_guard<std::mutex> lk(S.mu);
        std::vector<Mapping> now = S.maps;
        for (const Mapping& m : now) {
            if (closing()) return;   /* ds_upnp_close is waiting to join us */
            if (!m.lease) continue;
            std::string ignored;
            if (!open_one(m.tcp, m.port, S.lease_req, !m.pmp, S.gateway, ignored) && !closing()) {
                /* An IGD that restarted may have a new control URL: look again once, then try that. */
                if (!m.pmp && find_igd(true)) open_one(m.tcp, m.port, S.lease_req, true, S.gateway, ignored);
            }
        }
    }
}

void put(char* out, unsigned cap, const std::string& s)
{
    if (!out || !cap) return;
    size_t n = s.size() < cap - 1 ? s.size() : cap - 1;
    memcpy(out, s.data(), n);
    out[n] = 0;
}

/* The external address by whichever way works; call with st().mu held. */
bool external_locked(std::string* ip, unsigned timeout_ms, bool* via_igd)
{
    State& S = st();
    if (!net_init()) return false;
    if (via_igd) *via_igd = false;
    if (find_igd(false)) {
        SoapResult r = soap(S.igd, "GetExternalIPAddress", "", timeout_ms);
        if (r.http == 0 && !closing() && find_igd(true)) r = soap(S.igd, "GetExternalIPAddress", "", timeout_ms);
        if (r.http == 200 && usable_ext(*ip = xml_val(r.body, "NewExternalIPAddress"))) {
            if (via_igd) *via_igd = true;
            return true;
        }
    }
    if (closing()) return false;
    if (S.gateway.empty()) S.gateway = default_gateway();
    if (!S.gateway.empty() && pmp_external(S.gateway, ip, timeout_ms)) return true;
    forget_gateway();   /* no NAT-PMP there: the next call looks the gateway up again rather than trusting this one */
    return false;
}

} // namespace

extern "C" int ds_upnp_classify(const char* ip)
{
    in_addr a;
    if (!ip || inet_pton(AF_INET, ip, &a) != 1) return DS_UPNP_ADDR_INVALID;
    uint32_t v = ntohl(a.s_addr);
    if (v == 0) return DS_UPNP_ADDR_INVALID;
    if ((v >> 22) == (100u << 2 | 1)) return DS_UPNP_ADDR_SHARED;   /* 100.64.0.0/10 */
    if ((v >> 24) == 10 || (v >> 24) == 127 || (v >> 20) == (172u << 4 | 1) || (v >> 16) == (192u << 8 | 168) ||
        (v >> 16) == (169u << 8 | 254) || (v >> 24) == 0)
        return DS_UPNP_ADDR_PRIVATE;
    return DS_UPNP_ADDR_PUBLIC;
}

extern "C" int ds_upnp_external_ip(char* out, unsigned cap, unsigned timeout_ms)
{
    State& S = st();
    std::lock_guard<std::mutex> lk(S.mu);
    std::string ip;
    if (!external_locked(&ip, timeout_ms ? timeout_ms : HTTP_MS, nullptr)) { put(out, cap, ""); return 0; }
    put(out, cap, ip);
    return 1;
}

extern "C" int ds_upnp_open(const unsigned short* tcp_ports, int ntcp, const unsigned short* udp_ports, int nudp,
                            unsigned lease_s, char* why, unsigned why_cap)
{
    State& S = st();
    std::lock_guard<std::mutex> api(S.api);
    stop_renew();   /* before taking mu: the renew thread takes it too */
    std::string msg;
    bool all = true;
    int opened = 0;
    const char* const quitting = "Not opened: the game is closing.";
    {
        std::lock_guard<std::mutex> lk(S.mu);
        if (closing()) { put(why, why_cap, quitting); return 0; }
        S.lease_req = lease_s;
        std::string ext;
        bool via_igd = false;
        bool ext_ok = external_locked(&ext, HTTP_MS, &via_igd);
        if (closing()) { put(why, why_cap, quitting); return 0; }
        if (!ext_ok && !S.igd.ok) {
            put(why, why_cap, "No router on this network answered a request to open ports (UPnP and NAT-PMP may be "
                              "turned off in its settings). Forward the ports by hand, or use Tailscale.");
            return 0;
        }
        if (!via_igd && S.igd.ok) via_igd = true;   /* an IGD that does not know its address can still map */
        for (int i = 0; i < ntcp + nudp; i++) {
            bool tcp = i < ntcp;
            unsigned short port = tcp ? tcp_ports[i] : udp_ports[i - ntcp];
            if (open_one(tcp, port, lease_s, via_igd, S.gateway, msg)) opened++;
            else all = false;
            /* What did get opened is in S.maps, and the close that is waiting removes it. */
            if (closing()) { put(why, why_cap, quitting); return 0; }
        }
        if (all)
            appendf(msg, "Opened %d port%s on the router (%s). ", opened, opened == 1 ? "" : "s",
                    via_igd ? "UPnP" : "NAT-PMP");
        bool permanent = false;
        for (const Mapping& m : S.maps) permanent |= !m.pmp && m.lease == 0;
        if (permanent && lease_s != 0) msg += std::string(PERMANENT_NOTE) + " ";
        int cls = ds_upnp_classify(ext.c_str());
        if (cls == DS_UPNP_ADDR_SHARED)
            msg += "But your internet provider shares your address with other customers, so a friend still cannot "
                   "reach you this way: use Tailscale instead.";
        else if (cls == DS_UPNP_ADDR_PRIVATE)
            msg += "But your router is itself behind another router (its outside address is private), so a friend "
                   "still cannot reach you unless that one forwards the ports too, or use Tailscale.";
    }
    {
        std::lock_guard<std::mutex> lk(S.cv_mu);
        S.stop = false;
    }
    S.renew = new std::thread(renew_loop);
    put(why, why_cap, trim(msg));
    return all ? 1 : 0;
}

extern "C" void ds_upnp_close(void)
{
    State& S = st();
    /* First, before waiting for any lock: an open or a renewal in progress sees it and gives up within CLOSE_MS. */
    g_closing.fetch_add(1, std::memory_order_acq_rel);
    clk::time_point end = clk::now() + std::chrono::milliseconds(CLOSE_TOTAL_MS);
    {
        std::lock_guard<std::mutex> api(S.api);
        stop_renew();
        std::lock_guard<std::mutex> lk(S.mu);
        bool igd_answers = true, pmp_answers = true;
        for (const Mapping& m : S.maps) {
            bool& answers = m.pmp ? pmp_answers : igd_answers;
            long long left = ms_left(end);
            if (!answers || left < 150) continue;   /* left to its lease */
            if (!close_one(m, (unsigned)std::min<long long>(CLOSE_MS, left))) answers = false;
        }
        S.maps.clear();
    }
    g_closing.fetch_sub(1, std::memory_order_acq_rel);
}

#ifdef DS_UPNP_MAIN
/* The native test. --info only reads from the router, and never prints the public address itself or another
 * device's address: its output may be pasted into a bug report. */
static const unsigned short TEST_TCP[] = {36100};
static const unsigned short TEST_UDP[] = {36100, 3658};

static const char* class_name(int c)
{
    return c == DS_UPNP_ADDR_PUBLIC ? "public" : c == DS_UPNP_ADDR_PRIVATE ? "private (double NAT)"
         : c == DS_UPNP_ADDR_SHARED ? "shared (carrier-grade NAT)" : "invalid";
}

/* Router pages often put the device's address in the description ("192.168.1.9:9308 to 9308"): blank it. */
static std::string hide_addresses(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size();) {
        size_t j = i;
        int dots = 0;
        while (j < s.size() && (isdigit((unsigned char)s[j]) || (s[j] == '.' && j > i))) dots += s[j++] == '.';
        if (dots == 3 && isdigit((unsigned char)s[j - 1])) { out += "x.x.x.x"; i = j; }
        else { out += s[i]; i++; }
    }
    return out;
}

static int info()
{
    State& S = st();
    std::lock_guard<std::mutex> lk(S.mu);
    if (!net_init()) return 1;
    if (find_igd(false)) {
        printf("IGD:         %s\ncontrol URL: %s\nthis machine: %s\n", S.igd.service.c_str(), S.igd.control.c_str(),
               S.igd.lan_ip.c_str());
        SoapResult r = soap(S.igd, "GetExternalIPAddress", "", HTTP_MS);
        std::string ext = r.http == 200 ? xml_val(r.body, "NewExternalIPAddress") : "";
        if (r.http == 200) printf("external address: %s\n", class_name(ds_upnp_classify(ext.c_str())));
        else printf("external address: not given (HTTP %d, UPnP error %d %s)\n", r.http, r.error, r.desc.c_str());
        printf("existing forwardings:\n");
        int n = 0;
        for (int i = 0; i < 128; i++) {
            SoapResult e = soap(S.igd, "GetGenericPortMappingEntry", arg("NewPortMappingIndex", std::to_string(i)), HTTP_MS);
            if (e.http != 200) {
                if (e.error != 713 && e.error != 714 && e.error != 402 && e.error != 501)   /* 713 = past the end */
                    printf("  (listing stopped: HTTP %d, UPnP error %d %s)\n", e.http, e.error, e.desc.c_str());
                break;
            }
            std::string client = xml_val(e.body, "NewInternalClient");
            printf("  %s %s -> %s port %s, %s, lease %s s, \"%s\"\n", xml_val(e.body, "NewProtocol").c_str(),
                   xml_val(e.body, "NewExternalPort").c_str(),
                   client == S.igd.lan_ip ? "this machine" : "another device",
                   xml_val(e.body, "NewInternalPort").c_str(),
                   xml_val(e.body, "NewEnabled") == "1" ? "enabled" : "disabled",
                   xml_val(e.body, "NewLeaseDuration").c_str(),
                   hide_addresses(xml_val(e.body, "NewPortMappingDescription")).c_str());
            n++;
        }
        if (!n) printf("  none\n");
        for (int i = 0; i < 3; i++) {
            bool tcp = i == 0;
            unsigned short port = tcp ? TEST_TCP[0] : TEST_UDP[i - 1];
            Entry e = igd_get_entry(S.igd, tcp, port, HTTP_MS);
            printf("co-op %s %u: %s\n", proto(tcp), port,
                   !e.found ? "not forwarded" : e.client == S.igd.lan_ip ? "forwarded to this machine"
                                                                         : "forwarded to another device (conflict)");
        }
    } else {
        printf("IGD: %s\n", S.ssdp_from.empty() ? "no UPnP device answered"
                                                : "a UPnP device answered, but none offers a WAN connection service");
    }
    std::string gw = default_gateway(), ext;
    printf("gateway: %s\n", gw.empty() ? "unknown" : gw.c_str());
    if (!gw.empty() && pmp_external(gw, &ext, 1500))
        printf("NAT-PMP: answers, external address %s\n", class_name(ds_upnp_classify(ext.c_str())));
    else
        printf("NAT-PMP: no answer\n");
    return 0;
}

int main(int argc, char** argv)
{
    const char* cmd = argc > 1 ? argv[1] : "--info";
    if (!strcmp(cmd, "--info")) return info();
    if (!strcmp(cmd, "--open")) {
        char why[1024];
        int ok = ds_upnp_open(TEST_TCP, 1, TEST_UDP, 2, 3600, why, sizeof why);
        printf("%s: %s\nPress Enter to remove them again.\n", ok ? "open" : "not all open", why);
        getchar();
        ds_upnp_close();
        printf("removed\n");
        return ok ? 0 : 1;
    }
    if (!strcmp(cmd, "--close")) {
        /* A run that died without closing: remove our own forwardings to this machine on the co-op ports. */
        {
            State& S = st();
            std::lock_guard<std::mutex> lk(S.mu);
            if (net_init() && find_igd(false))
                for (int i = 0; i < 3; i++) remember(Mapping{i == 0, i == 0 ? TEST_TCP[0] : TEST_UDP[i - 1], false, 0});
        }
        ds_upnp_close();   /* close_one checks each is still ours before deleting */
        printf("closed\n");
        return 0;
    }
    fprintf(stderr, "usage: %s [--info | --open | --close]\n", argv[0]);
    return 2;
}
#endif
