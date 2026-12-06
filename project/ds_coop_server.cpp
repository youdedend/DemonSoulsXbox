/* Demon's Souls co-op: the matchmaking server, inside the host's game (docs/COOP_DEV.md, "Host / Join").
 *
 * The player who hosts runs this; the one who joins only types the host's address. It speaks the psnr protocol
 * our runtime's client uses (ps3recomp libs/network: psnr/psnr.c, np_psnr.c, sceNpMatching2.c) -- HELLO,
 * heartbeats, UDP probes and rooms -- and is a C++ port of tools/coop/mini_psnr.py, checked by the same
 * tools/coop/psnr_selftest.py (PSNR_SELFTEST_CMD runs it against a native build of this file, -DDS_COOP_SERVER_MAIN).
 *
 * One addition for co-op: COOP_GET (0x40). The guest's port (ds_coop.cpp) asks for the host's session key and its
 * map block / position; the host's port hands them over in memory (ds_coop_server_set_key / _set_pos). That
 * replaces the mailbox files of the dev runs, so the two players need no shared folder.
 *   COOP_GET  req u32 [| online name [16] | character name blob]   (the guest's own names, when known)
 *   COOP_INFO req u32 | key version u32 | key len u16 | key | have pos u8 | block s32 | x f32 | y f32 | z f32 |
 *             pos age ms u32 | host name blob | n u8 | n x (online name [16] | character name blob)
 *                                                                          (all big-endian; floats as IEEE bits)
 * Character names (UTF-16BE, as the game keeps them) let each player see the other's character name over their
 * character instead of the online name: ds_coop.cpp writes them into the game's remote player data.
 * The key version starts at a random number in each run of the host's game, so a guest can tell a restarted
 * host's new session from the one it already joined; 0 means "no key yet". The host name is the online name the
 * host's own game said HELLO with (from 127.0.0.1), empty until it has: a guest with the same name renames itself
 * before its own HELLO (ds_coop.cpp), since the game shows and compares these names.
 *
 * Wire format (psnr.c): every frame is  type u8 | len u16 | payload[len], big-endian; requests and replies start
 * the payload with the request id u32, pushes don't. Scores and the relay are not served. */
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <chrono>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define close_sock closesocket
typedef int socklen_t;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define close_sock close
#endif
/* A peer that vanished must not kill the game: Linux sends SIGPIPE on a write to a dead socket unless told not to
 * (MSG_NOSIGNAL); macOS has no such flag, so its sockets get SO_NOSIGPIPE instead (no_sigpipe below). */
#if defined(MSG_NOSIGNAL)
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0
#endif

namespace {

enum {
    HELLO = 0x01, HEARTBEAT = 0x02,
    CREATE_ROOM = 0x10, SEARCH_ROOMS, JOIN_ROOM, LEAVE_ROOM, SET_ROOM_DATA, ROOM_MESSAGE, KICK_MEMBER,
    STREAM_CONNECT = 0x30, STREAM_ACCEPT = 0x31,
    COOP_GET = 0x40,
    HELLO_ACK = 0x81, ERROR_ = 0x8F, ROOM_JOINED = 0x90, ROOM_LIST = 0x91, OK = 0x93,
    MEMBER_JOINED = 0xA1, MEMBER_LEFT, ROOM_DATA, ROOM_MSG, KICKED,
    COOP_INFO = 0xC0,
};
enum { E_BAD_REQUEST = 1, E_NOT_FOUND, E_ROOM_FULL, E_NOT_OWNER, E_NOT_IN_ROOM, E_LIMIT, E_NO_HELLO, E_NAME_TAKEN, E_NO_RELAY };
const int IDLE_DROP_SECS = 90;                       /* psnr.h: heartbeat every 20 s, dropped after 90 s silent */
const uint64_t ROOM_ID_BASE = 0x0000000100000000ull; /* room ids above 2^32, as mini_psnr.py */
const int MEMBER_MAX = 16;                           /* sceNpMatching2.c keeps at most 16 members per room */

/* Nothing here may need a constructor: the host starts the server from ds_coop.cpp's start-up object, which can
 * run before this file's own dynamic initialisers (stderr is a function call in the Windows CRT). */
FILE* g_log = nullptr;     /* nullptr = stderr */
const size_t MAX_CLIENTS = 32;   /* two players need 3 connections; fd_set holds 64 on Windows */

void no_sigpipe(sock_t s)
{
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)s;
#endif
}

void set_nonblocking(sock_t s)
{
#ifdef _WIN32
    u_long one = 1;
    ioctlsocket(s, FIONBIO, &one);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
}
int g_verbose = 0;
int g_rename = 0;       /* in the game: a second player with the same name is renamed instead of refused */
double now_s()
{
    static const auto t0 = std::chrono::steady_clock::now();   /* first use, thread-safe */
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

void logf(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    FILE* f = g_log ? g_log : stderr;
    fprintf(f, "[coop-server] %9.3f %s\n", now_s(), buf);
    fflush(f);
}

struct Bad { int code; };

/* big-endian packing */
void p8(std::string& o, unsigned v) { o.push_back((char)(v & 0xFF)); }
void p16(std::string& o, unsigned v) { p8(o, v >> 8); p8(o, v); }
void p32(std::string& o, uint32_t v) { p16(o, v >> 16); p16(o, v & 0xFFFF); }
void p64(std::string& o, uint64_t v) { p32(o, (uint32_t)(v >> 32)); p32(o, (uint32_t)v); }
void pblob(std::string& o, const std::string& b) { p16(o, (unsigned)b.size()); o += b; }
void pname16(std::string& o, const std::string& s) { std::string n = s.substr(0, 16); n.resize(16, '\0'); o += n; }
unsigned g8(const std::string& b, size_t at) { if (at + 1 > b.size()) throw Bad{E_BAD_REQUEST}; return (uint8_t)b[at]; }
unsigned g16(const std::string& b, size_t at) { return g8(b, at) << 8 | g8(b, at + 1); }
uint32_t g32(const std::string& b, size_t at) { return (uint32_t)g16(b, at) << 16 | g16(b, at + 2); }
uint64_t g64(const std::string& b, size_t at) { return (uint64_t)g32(b, at) << 32 | g32(b, at + 4); }
std::string gblob(const std::string& b, size_t& at)
{
    const unsigned n = g16(b, at);
    if (at + 2 + n > b.size()) throw Bad{E_BAD_REQUEST};
    std::string r = b.substr(at + 2, n);
    at += 2 + n;
    return r;
}

struct Client {
    sock_t s = BAD_SOCK;
    sockaddr_in addr{};
    std::string rx;
    uint32_t id = 0, token = 0;
    std::string name = "?", comm;
    uint16_t p2p_port = 0;
    bool has_udp = false;
    sockaddr_in udp_ep{};
    bool relayed = false;   /* has sent through the relay (logged once) */
    unsigned long long relayed_n = 0;
    double relay_said = -100;
    double last_rx = 0;
    bool dead = false;

    std::string ip() const { char b[32]; inet_ntop(AF_INET, (void*)&addr.sin_addr, b, sizeof b); return b; }
    std::string label() const
    {
        char b[96];
        if (id) snprintf(b, sizeof b, "%s#%u", name.c_str(), id);
        else snprintf(b, sizeof b, "%s:%u", ip().c_str(), (unsigned)ntohs(addr.sin_port));
        return b;
    }
    /* the P2P address peers get: the probe-observed endpoint, else the TCP peer's IP with HELLO's port */
    void endpoint(uint8_t ipb[4], uint16_t& port) const
    {
        const sockaddr_in& a = has_udp ? udp_ep : addr;
        memcpy(ipb, &a.sin_addr, 4);
        port = has_udp ? ntohs(udp_ep.sin_port) : p2p_port;
    }
    void send(unsigned typ, const std::string& body, const uint32_t* req)
    {
        if (dead) return;
        std::string p;
        if (req) p32(p, *req);
        p += body;
        if (p.size() > 0xFFFF) {
            logf("!! frame too big for %s (type %02X, %u bytes)", label().c_str(), typ, (unsigned)p.size());
            if (!req) return;
            p.clear(); p32(p, *req); p32(p, E_LIMIT); typ = ERROR_;   /* a reply must still come back */
        }
        std::string f;
        p8(f, typ); p16(f, (unsigned)p.size()); f += p;
        size_t off = 0;
        while (off < f.size()) {
            const int n = ::send(s, f.data() + off, (int)(f.size() - off), SEND_FLAGS);
            if (n <= 0) { dead = true; return; }
            off += (size_t)n;
        }
    }
    void reply(unsigned typ, uint32_t req, const std::string& body = std::string()) { send(typ, body, &req); }
    void push(unsigned typ, const std::string& body) { send(typ, body, nullptr); }
};

struct Member { uint16_t mid; Client* c; std::string data; };

struct Room {
    uint64_t id = 0;
    std::string comm;
    unsigned max = 0;
    uint32_t flags = 0;
    std::string ext, internal;
    std::map<uint16_t, Member> members;   /* member ids rise with join order */
    uint16_t owner = 0, next_mid = 1;

    Member* member_of(const Client* c) { for (auto& kv : members) if (kv.second.c == c) return &kv.second; return nullptr; }
    /* member entry: id u16 | user u32 | online_id [16] | ip [4] | port u16 | owner u8 | data blob */
    std::string entry(const Member& m) const
    {
        std::string o;
        uint8_t ip[4]; uint16_t port;
        m.c->endpoint(ip, port);
        p16(o, m.mid); p32(o, m.c->id); pname16(o, m.c->name);
        o.append((const char*)ip, 4);
        p16(o, port); p8(o, m.mid == owner ? 1 : 0); pblob(o, m.data);
        return o;
    }
    /* ROOM_JOINED: room u64 | me u16 | owner u16 | max u8 | flags u32 | ext blob | int blob | n u8 | members */
    std::string joined(uint16_t me) const
    {
        std::string o;
        p64(o, id); p16(o, me); p16(o, owner); p8(o, max); p32(o, flags);
        pblob(o, ext); pblob(o, internal); p8(o, (unsigned)members.size());
        for (auto& kv : members) o += entry(kv.second);
        return o;
    }
};

/* what the host's port hands over for COOP_GET */
struct HostShared {
    std::mutex mu;
    std::string key;
    uint32_t key_ver = 0;
    bool have_pos = false;
    int32_t blk = 0;
    float xyz[3] = {0, 0, 0};
    double pos_t = 0;
    std::string host_name;   /* the HELLO name of the host's own game (from 127.0.0.1) */
    std::map<std::string, std::string> chr_names;   /* online name -> character name (UTF-16BE bytes) */
};
/* built on first use (safe whatever the start-up order) and never destroyed (the threads outlive exit's destructors) */
HostShared& hs() { static HostShared& h = *new HostShared; return h; }   /* built on first use: safe whatever the start-up order */

uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

class Server {
public:
    int port = 36100;
    sock_t tcp = BAD_SOCK, udp = BAD_SOCK;
    std::vector<std::unique_ptr<Client>> clients;   /* connect order */
    std::map<uint64_t, Room> rooms;                 /* creation order (ids rise) */
    uint64_t next_room = 1;
    uint32_t next_id = 1;
    static uint32_t host_user_id()
    {
        const char* e = getenv("COOP_TEST_HOST_ID");
        return e && atoi(e) > 0 ? (uint32_t)atoi(e) : 1u;
    }
    Client* host_client = nullptr;                  /* the host's own game: the first HELLO from 127.0.0.1 */

    bool open(int p)
    {
        port = p;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons((uint16_t)p);
        tcp = socket(AF_INET, SOCK_STREAM, 0);
        udp = socket(AF_INET, SOCK_DGRAM, 0);
        if (tcp == BAD_SOCK || udp == BAD_SOCK) return false;
#ifndef _WIN32
        int one = 1;   /* a quick restart may find the old listener in TIME_WAIT; on Windows SO_REUSEADDR would
                        * let a second server share the port, so it is left off there */
        setsockopt(tcp, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof one);
#endif
        if (bind(tcp, (sockaddr*)&a, sizeof a) || listen(tcp, 16) || bind(udp, (sockaddr*)&a, sizeof a)) {
            close_sock(tcp); close_sock(udp); tcp = udp = BAD_SOCK;
            return false;
        }
        set_nonblocking(tcp);   /* a connection reset between select and accept must not block the server */
        logf("listening on port %d (tcp + udp)", p);
        return true;
    }

    void run()
    {
        double last_sweep = now_s();
        for (;;) {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(tcp, &rd); FD_SET(udp, &rd);
            sock_t hi = tcp > udp ? tcp : udp;
            for (auto& c : clients) { FD_SET(c->s, &rd); if (c->s > hi) hi = c->s; }
            timeval tv{1, 0};
            const int n = select((int)hi + 1, &rd, nullptr, nullptr, &tv);
            if (n > 0) {
                if (FD_ISSET(tcp, &rd)) accept_one();
                if (FD_ISSET(udp, &rd)) on_udp();
                std::vector<Client*> ready;
                for (auto& c : clients) if (FD_ISSET(c->s, &rd)) ready.push_back(c.get());
                for (Client* c : ready) if (alive(c)) on_tcp(c);
            }
            std::vector<Client*> dead;
            for (auto& c : clients) if (c->dead) dead.push_back(c.get());
            for (Client* c : dead) drop(c, "send failed");
            const double t = now_s();
            if (t - last_sweep >= 1) {
                last_sweep = t;
                std::vector<Client*> idle;
                for (auto& c : clients) if (t - c->last_rx > IDLE_DROP_SECS) idle.push_back(c.get());
                for (Client* c : idle) drop(c, "silent for 90 s");
            }
        }
    }

private:
    bool alive(const Client* c) const { for (auto& x : clients) if (x.get() == c) return true; return false; }

    void accept_one()
    {
        sockaddr_in a{};
        socklen_t al = sizeof a;
        const sock_t s = accept(tcp, (sockaddr*)&a, &al);
        if (s == BAD_SOCK) return;
        if (clients.size() >= MAX_CLIENTS) { close_sock(s); return; }
#ifdef _WIN32
        u_long zero = 0;          /* accepted sockets inherit non-blocking on Windows: replies are written whole */
        ioctlsocket(s, FIONBIO, &zero);
#else
        fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) & ~O_NONBLOCK);
#endif
        no_sigpipe(s);
        /* replies are written whole on this one thread: a player whose game stopped reading must not stall the
         * others -- after 2 s the write fails, and that client is dropped */
#ifdef _WIN32
        DWORD to = 2000;
#else
        timeval to{2, 0};
#endif
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&to, sizeof to);
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
        std::unique_ptr<Client> c(new Client);
        c->s = s; c->addr = a; c->last_rx = now_s();
        if (g_verbose) logf("connect %s", c->label().c_str());
        clients.push_back(std::move(c));
    }

    void on_tcp(Client* c)
    {
        char buf[65536];
        const int k = recv(c->s, buf, sizeof buf, 0);
        if (k <= 0) { drop(c, "connection closed"); return; }
        c->last_rx = now_s();
        c->rx.append(buf, (size_t)k);
        while (c->rx.size() >= 3 && alive(c)) {
            const unsigned typ = (uint8_t)c->rx[0], n = (uint8_t)c->rx[1] << 8 | (uint8_t)c->rx[2];
            if (c->rx.size() < 3 + n) break;
            const std::string p = c->rx.substr(3, n);
            c->rx.erase(0, 3 + n);
            if (n < 4) { logf("%s: short frame type %02X", c->label().c_str(), typ); continue; }
            const uint32_t req = g32(p, 0);
            const std::string body = p.substr(4);
            if (g_verbose && typ != HEARTBEAT && typ != COOP_GET) logf("REQ %s type %02X req %u len %u", c->label().c_str(), typ, req, (unsigned)body.size());
            try {
                handle(c, typ, req, body);
            } catch (const Bad& e) {
                std::string b; p32(b, (uint32_t)e.code);
                if (alive(c)) c->reply(ERROR_, req, b);
            }
        }
    }

    void drop(Client* c, const char* why)
    {
        if (!alive(c)) return;
        if (c->id) logf("%s gone (%s)", c->label().c_str(), why);
        std::vector<uint64_t> ids;
        for (auto& kv : rooms) ids.push_back(kv.first);
        for (uint64_t id : ids) {
            auto it = rooms.find(id);
            if (it == rooms.end()) continue;
            if (Member* m = it->second.member_of(c)) remove_member(it->second, m->mid, false);
        }
        if (host_client == c) {
            host_client = nullptr;
            std::lock_guard<std::mutex> lk(hs().mu);
            hs().host_name.clear();
        }
        close_sock(c->s);
        for (size_t i = 0; i < clients.size(); i++)
            if (clients[i].get() == c) { clients.erase(clients.begin() + (long)i); break; }
    }

    /* probes: "PSNR" 01 | user u32 | token u32 | local ip [4]  ->  "PSNR" 81 | ip [4] | port u16 */
    void on_udp()
    {
        static unsigned char d[65536];
        sockaddr_in a{};
        socklen_t al = sizeof a;
        const int n = recvfrom(udp, (char*)d, sizeof d, 0, (sockaddr*)&a, &al);
        if (n < 5 || memcmp(d, "PSNR", 4)) return;
        /* The relay: "PSNR" 03 | from u32 | token u32 | to u32 | payload, sent from the sender's P2P socket, goes on
         * to the other player's P2P socket as "PSNR" 03 | from u32 | payload (psnr.c psnr_relay_wrap / _unwrap).
         * np_psnr.c switches a peer to it when nothing came directly 3 s after punching: a guest behind a carrier
         * NAT (phone hotspot, CGNAT) gets a new outside port for every destination, so the host's game datagrams
         * to the port the probe showed are dropped, while this server's replies come back on that very path.
         * In the host's own game the relay costs nothing extra: it is the same machine. */
        if (d[4] == 0x03 && n >= 17) {
            const uint32_t from = (uint32_t)d[5] << 24 | d[6] << 16 | d[7] << 8 | d[8];
            const uint32_t token = (uint32_t)d[9] << 24 | d[10] << 16 | d[11] << 8 | d[12];
            const uint32_t to = (uint32_t)d[13] << 24 | d[14] << 16 | d[15] << 8 | d[16];
            Client* src = nullptr; Client* dst = nullptr;
            for (auto& c : clients) {
                if (c->id == from && c->token == token) src = c.get();
                if (c->id == to && to) dst = c.get();
            }
            if (!src || !dst || !dst->has_udp || src == dst) {
                static int said[4];   /* why a relayed datagram was dropped, once each */
                const int why = !src ? 0 : !dst ? 1 : !dst->has_udp ? 2 : 3;
                if (!said[why]++) {
                    char ip[32]; inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
                    static const char* const reason[4] = { "unknown sender or wrong token", "unknown receiver",
                                                           "receiver's P2P socket not seen yet", "sender = receiver" };
                    logf("relay datagram from %s:%u (user %u -> %u) dropped: %s", ip, (unsigned)ntohs(a.sin_port),
                         from, to, reason[why]);
                }
                return;
            }
            src->relayed_n++;
            if (now_s() - src->relay_said > 30) {
                src->relay_said = now_s();
                logf("relay: %s has sent %llu datagram(s)", src->label().c_str(), (unsigned long long)src->relayed_n);
            }
            if (!src->has_udp || memcmp(&src->udp_ep, &a, sizeof a)) { src->has_udp = true; src->udp_ep = a; }
            if (!src->relayed) {
                src->relayed = true;
                logf("%s: game datagrams to %s go through this server (relay)", src->label().c_str(), dst->label().c_str());
            }
            memmove(d + 9, d + 17, (size_t)n - 17);   /* "PSNR" 03 | from (already in place) | payload */
            sendto(udp, (const char*)d, n - 8, 0, (sockaddr*)&dst->udp_ep, sizeof dst->udp_ep);
            return;
        }
        if (d[4] == 0x01 && n >= 17) {
            const uint32_t user = (uint32_t)d[5] << 24 | d[6] << 16 | d[7] << 8 | d[8];
            const uint32_t token = (uint32_t)d[9] << 24 | d[10] << 16 | d[11] << 8 | d[12];
            for (auto& c : clients)
                if (c->id == user && c->token == token) {
                    if (!c->has_udp || memcmp(&c->udp_ep.sin_addr, &a.sin_addr, 4) || c->udp_ep.sin_port != a.sin_port) {
                        char ip[32]; inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
                        logf("%s: P2P socket at %s:%u", c->label().c_str(), ip, (unsigned)ntohs(a.sin_port));
                    }
                    c->has_udp = true; c->udp_ep = a;
                    unsigned char r[11] = {'P', 'S', 'N', 'R', 0x81};
                    memcpy(r + 5, &a.sin_addr, 4);
                    memcpy(r + 9, &a.sin_port, 2);   /* already big-endian */
                    sendto(udp, (const char*)r, sizeof r, 0, (sockaddr*)&a, sizeof a);
                    return;
                }
        }
    }

    void need_hello(Client* c) { if (!c->id) throw Bad{E_NO_HELLO}; }
    std::pair<Room*, Member*> room_of(Client* c, uint64_t rid)
    {
        auto it = rooms.find(rid);
        if (it == rooms.end()) throw Bad{E_NOT_FOUND};
        Member* m = it->second.member_of(c);
        if (!m) throw Bad{E_NOT_IN_ROOM};
        return {&it->second, m};
    }
    bool name_taken(const Client* c, const std::string& name) const
    {
        for (auto& o : clients) if (o.get() != c && o->id && o->name == name) return true;
        return false;
    }

    void handle(Client* c, unsigned typ, uint32_t req, const std::string& body)
    {
        switch (typ) {
        case HELLO: {   /* comm_id [12] | online_id [16] | p2p_port u16  ->  user u32 | ip [4] | token u32 | flags u8 */
            if (body.size() < 30) throw Bad{E_BAD_REQUEST};
            std::string comm = body.substr(0, 12), name = body.substr(12, 16);
            comm.erase(comm.find_last_not_of('\0') + 1);
            if (name.find('\0') != std::string::npos) name.erase(name.find('\0'));
            const uint16_t port = (uint16_t)g16(body, 28);
            if (name_taken(c, name)) {
                if (!g_rename) { logf("HELLO '%s' -- name taken", name.c_str()); throw Bad{E_NAME_TAKEN}; }
                const std::string base = name.substr(0, 14);
                for (int i = 2; i < 100 && name_taken(c, name); i++) name = base + "-" + std::to_string(i);
            }
            if (!c->id) {
                /* The host's own game (from 127.0.0.1) is always user 1, whoever says HELLO first. In the one
                 * test where the guest's game got there first (user 1, host 2) it joined and left every 6 s for
                 * the whole run; in every run with the host as user 1 the join held. Others count from 2.
                 * COOP_TEST_HOST_ID=<n> (dev) gives the host another id, to reproduce that. */
                const bool host = !host_client && ((const uint8_t*)&c->addr.sin_addr)[0] == 127;
                const uint32_t want = host_user_id();
                bool taken = false;
                for (auto& o : clients) if (o->id == want) taken = true;
                if (host && !taken) c->id = want;
                else {
                    for (;;) {
                        const uint32_t id = next_id++;
                        bool used = id == want;
                        for (auto& o : clients) if (o->id == id) used = true;
                        if (!used) { c->id = id; break; }
                    }
                }
                c->token = (0x5A5A0000u ^ (uint32_t)(c->id * 0x9E3779B1u));
            }
            c->name = name; c->comm = comm; c->p2p_port = port;
            if (!host_client && ((const uint8_t*)&c->addr.sin_addr)[0] == 127) host_client = c;
            if (host_client == c) { std::lock_guard<std::mutex> lk(hs().mu); hs().host_name = name; }
            logf("HELLO '%s' p2p port %u from %s -> user %u", name.c_str(), (unsigned)port, c->ip().c_str(), c->id);
            std::string b;
            p32(b, c->id); b.append((const char*)&c->addr.sin_addr, 4); p32(b, c->token); p8(b, 1);   /* 1: relay */
            c->reply(HELLO_ACK, req, b);
            break;
        }
        case HEARTBEAT:
            c->reply(OK, req);
            break;
        case CREATE_ROOM: {   /* max u8 | flags u32 | ext blob | int blob | member data blob */
            need_hello(c);
            unsigned mx = g8(body, 0);
            const uint32_t flags = g32(body, 1);
            size_t o = 5;
            std::string ext = gblob(body, o), internal = gblob(body, o), mine = gblob(body, o);
            mx = mx ? mx : MEMBER_MAX;
            mx = mx < 1 ? 1 : mx > (unsigned)MEMBER_MAX ? (unsigned)MEMBER_MAX : mx;
            const uint64_t rid = ROOM_ID_BASE + next_room++;
            Room& r = rooms[rid];
            r.id = rid; r.comm = c->comm; r.max = mx; r.flags = flags; r.ext = ext; r.internal = internal;
            const uint16_t mid = r.next_mid++;
            r.members[mid] = Member{mid, c, mine};
            r.owner = mid;
            logf("room %llx created by %s", (unsigned long long)rid, c->label().c_str());
            c->reply(ROOM_JOINED, req, r.joined(mid));
            break;
        }
        case SEARCH_ROOMS: {   /* start u16 | max u16  ->  total u16 | count u16 | entries | 2 pad bytes */
            need_hello(c);
            const unsigned start = g16(body, 0), want = g16(body, 2);
            std::vector<Room*> same;
            for (auto& kv : rooms) if (kv.second.comm == c->comm) same.push_back(&kv.second);
            std::string entries;
            unsigned count = 0;
            size_t size = 4 + 4 + 2;
            for (size_t i = start; i < same.size() && count < want; i++) {
                Room* r = same[i];
                auto om = r->members.find(r->owner);
                std::string e;
                p64(e, r->id); pname16(e, om != r->members.end() ? om->second.c->name : std::string());
                p8(e, (unsigned)r->members.size()); p8(e, r->max); p32(e, r->flags); pblob(e, r->ext);
                if (size + e.size() > 0xFFFF) break;
                size += e.size();
                entries += e;
                count++;
            }
            std::string b;
            p16(b, (unsigned)same.size()); p16(b, count); b += entries; p16(b, 0);
            c->reply(ROOM_LIST, req, b);
            break;
        }
        case JOIN_ROOM: {   /* room u64 | member data blob */
            need_hello(c);
            const uint64_t rid = g64(body, 0);
            size_t o = 8;
            const std::string mine = gblob(body, o);
            auto it = rooms.find(rid);
            if (it == rooms.end() || it->second.comm != c->comm) throw Bad{E_NOT_FOUND};
            Room& r = it->second;
            if (Member* m = r.member_of(c)) { c->reply(ROOM_JOINED, req, r.joined(m->mid)); return; }
            if (r.members.size() >= r.max) throw Bad{E_ROOM_FULL};
            const uint16_t mid = r.next_mid++;
            r.members[mid] = Member{mid, c, mine};
            logf("room %llx: %s joined as member %u", (unsigned long long)rid, c->label().c_str(), (unsigned)mid);
            c->reply(ROOM_JOINED, req, r.joined(mid));
            std::string b;
            p64(b, r.id);
            b += r.entry(r.members[mid]);
            for (auto& kv : r.members) if (kv.second.c != c) kv.second.c->push(MEMBER_JOINED, b);
            break;
        }
        case LEAVE_ROOM: {   /* room u64 */
            need_hello(c);
            auto rm = room_of(c, g64(body, 0));
            c->reply(OK, req);
            remove_member(*rm.first, rm.second->mid, false);
            break;
        }
        case KICK_MEMBER: {   /* room u64 | target member u16 */
            need_hello(c);
            const uint64_t rid = g64(body, 0);
            const uint16_t target = (uint16_t)g16(body, 8);
            auto rm = room_of(c, rid);
            if (rm.second->mid != rm.first->owner) throw Bad{E_NOT_OWNER};
            auto t = rm.first->members.find(target);
            if (t == rm.first->members.end()) throw Bad{E_NOT_FOUND};
            if (t->second.c == c) throw Bad{E_BAD_REQUEST};
            c->reply(OK, req);
            remove_member(*rm.first, target, true);
            break;
        }
        case SET_ROOM_DATA: {   /* room u64 | which u8 (0 ext, 1 internal, 2 flags) | data blob */
            need_hello(c);
            const uint64_t rid = g64(body, 0);
            const unsigned which = g8(body, 8);
            size_t o = 9;
            const std::string data = gblob(body, o);
            auto rm = room_of(c, rid);
            Room& r = *rm.first;
            if (which == 0) r.ext = data;
            else if (which == 1) r.internal = data;
            else if (which == 2) { if (data.size() != 4) throw Bad{E_BAD_REQUEST}; r.flags = g32(data, 0); }
            else throw Bad{E_BAD_REQUEST};
            c->reply(OK, req);
            std::string b;
            p64(b, r.id); p8(b, which); pblob(b, data);
            for (auto& kv : r.members) if (kv.second.c != c) kv.second.c->push(ROOM_DATA, b);
            break;
        }
        case ROOM_MESSAGE: {   /* room u64 | to u16 (0 = everyone) | len u16 | msg */
            need_hello(c);
            const uint64_t rid = g64(body, 0);
            const uint16_t to = (uint16_t)g16(body, 8);
            const unsigned n = g16(body, 10);
            if (12 + n > body.size()) throw Bad{E_BAD_REQUEST};
            const std::string msg = body.substr(12, n);
            auto rm = room_of(c, rid);
            Room& r = *rm.first;
            if (to && !r.members.count(to)) throw Bad{E_NOT_FOUND};
            c->reply(OK, req);
            std::string b;
            p64(b, r.id); p16(b, rm.second->mid); p16(b, to); p16(b, n); b += msg;
            if (to) r.members[to].c->push(ROOM_MSG, b);
            else for (auto& kv : r.members) if (kv.second.c != c) kv.second.c->push(ROOM_MSG, b);
            break;
        }
        case COOP_GET: {
            std::string b;
            {
                std::lock_guard<std::mutex> lk(hs().mu);
                if (body.size() >= 18) {   /* the guest's names */
                    std::string id = body.substr(0, 16);
                    if (id.find('\0') != std::string::npos) id.erase(id.find('\0'));
                    size_t o = 16;
                    const std::string chr = gblob(body, o);
                    if (!id.empty() && chr.size() <= 64) hs().chr_names[id] = chr;
                }
                p32(b, hs().key.empty() ? 0 : hs().key_ver); pblob(b, hs().key);
                p8(b, hs().have_pos ? 1 : 0); p32(b, (uint32_t)hs().blk);
                for (float f : hs().xyz) p32(b, fbits(f));
                const double age = hs().have_pos ? (now_s() - hs().pos_t) * 1000.0 : 0;
                p32(b, (uint32_t)(age > 4e9 ? 4e9 : age));
                pblob(b, hs().host_name);
                /* the host's own first, then up to 15 others (the table is never pruned: a long session with
                 * many guests must still carry the host's) */
                std::vector<const std::pair<const std::string, std::string>*> out;
                auto own = hs().chr_names.find(hs().host_name);
                if (own != hs().chr_names.end()) out.push_back(&*own);
                for (auto& kv : hs().chr_names) if (out.size() < 16 && &kv != (own != hs().chr_names.end() ? &*own : nullptr)) out.push_back(&kv);
                p8(b, (unsigned)out.size());
                for (auto* kv : out) { pname16(b, kv->first); pblob(b, kv->second); }
            }
            c->reply(COOP_INFO, req, b);
            break;
        }
        case STREAM_CONNECT: case STREAM_ACCEPT:
            throw Bad{E_NO_RELAY};
        default:
            throw Bad{E_NOT_FOUND};
        }
    }

    /* leave, kick, or disconnect: KICKED to the one kicked; MEMBER_LEFT (room u64 | gone u16 | owner u16) to the rest */
    void remove_member(Room& r, uint16_t mid, bool kicked)
    {
        Client* gone = r.members[mid].c;
        r.members.erase(mid);
        if (kicked) { std::string b; p64(b, r.id); gone->push(KICKED, b); }
        if (r.members.empty()) { logf("room %llx empty -> deleted", (unsigned long long)r.id); rooms.erase(r.id); return; }
        if (r.owner == mid) r.owner = r.members.begin()->first;
        logf("room %llx: %s %s", (unsigned long long)r.id, gone->label().c_str(), kicked ? "kicked" : "left");
        std::string b;
        p64(b, r.id); p16(b, mid); p16(b, r.owner);
        for (auto& kv : r.members) kv.second.c->push(MEMBER_LEFT, b);
    }
};

Server* g_server = nullptr;

bool net_init()
{
#ifdef _WIN32
    WSADATA w;
    return WSAStartup(MAKEWORD(2, 2), &w) == 0;
#else
    return true;
#endif
}

}  // namespace

/* Host: start the server on its own thread. 1 when it listens, 0 when the port is taken or sockets fail. */
extern "C" int ds_coop_server_start(int port)
{
    if (g_server) return 1;
    if (!net_init()) return 0;
    g_rename = 1;
    std::unique_ptr<Server> s(new Server);
    if (!s->open(port)) { logf("cannot listen on port %d (taken, or blocked)", port); return 0; }
    g_server = s.release();
    std::thread([] { g_server->run(); }).detach();
    return 1;
}

extern "C" void ds_coop_server_set_key(const unsigned char* p, unsigned n)
{
    std::lock_guard<std::mutex> lk(hs().mu);
    hs().key.assign((const char*)p, n);
    if (!hs().key_ver) {   /* a random start: a restarted host's key 1 must not look like the last run's key 1 */
        const uint64_t t = (uint64_t)std::chrono::system_clock::now().time_since_epoch().count() ^
                           (uint64_t)std::chrono::steady_clock::now().time_since_epoch().count() * 0x9E3779B97F4A7C15ull;
        hs().key_ver = (uint32_t)(t ^ (t >> 32)) | 1;
    } else if (!++hs().key_ver) hs().key_ver = 1;
}

extern "C" void ds_coop_server_set_pos(int blk, const float* xyz)
{
    std::lock_guard<std::mutex> lk(hs().mu);
    hs().have_pos = true;
    hs().blk = blk;
    memcpy(hs().xyz, xyz, sizeof hs().xyz);
    hs().pos_t = now_s();
}

/* ---- the guest's side of COOP_GET -------------------------------------------------------------------------------
 * A thread keeps one connection to the host's game (the PSNR_SERVER the guest joined with) and asks four times a
 * second; ds_coop.cpp reads the latest answer without waiting on the network. */
namespace {
struct ClientShared {
    std::mutex mu;
    std::string key;
    uint32_t ver = 0;
    int have_pos = 0;
    int32_t blk = 0;
    float xyz[3] = {0, 0, 0};
    uint32_t age_ms = 0;
    double t = -1;           /* when the last answer came (now_s), -1 = never */
    std::string host_name;
    std::map<std::string, std::string> chr_names;   /* from the host's game */
    std::string my_id, my_chr;                      /* sent with every COOP_GET */
};
ClientShared& cs() { static ClientShared& c = *new ClientShared; return c; }

bool recv_all(sock_t s, char* p, int n)
{
    while (n > 0) {
        fd_set rd; FD_ZERO(&rd); FD_SET(s, &rd);
        timeval tv{3, 0};
        if (select((int)s + 1, &rd, nullptr, nullptr, &tv) <= 0) return false;
        const int k = recv(s, p, n, 0);
        if (k <= 0) return false;
        p += k; n -= k;
    }
    return true;
}

void client_loop(std::string host, std::string port)
{
    int was_up = -1;
    uint32_t req = 1;
    for (;;) {
        addrinfo hints{}, *ai = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        sock_t s = BAD_SOCK;
        if (!getaddrinfo(host.c_str(), port.c_str(), &hints, &ai) && ai) {
            s = socket(AF_INET, SOCK_STREAM, 0);
            if (s != BAD_SOCK) no_sigpipe(s);
            if (s != BAD_SOCK && connect(s, ai->ai_addr, (socklen_t)ai->ai_addrlen)) { close_sock(s); s = BAD_SOCK; }
            freeaddrinfo(ai);
        }
        if (s == BAD_SOCK) {
            if (was_up != 0) logf("cannot reach the host's game at %s:%s yet (retrying)", host.c_str(), port.c_str());
            was_up = 0;
            std::this_thread::sleep_for(std::chrono::seconds(2));
            continue;
        }
        if (was_up != 1) logf("connected to the host's game at %s:%s", host.c_str(), port.c_str());
        was_up = 1;
        for (;;) {
            std::string f, body;
            p32(body, req++);
            {
                std::lock_guard<std::mutex> lk(cs().mu);
                if (!cs().my_id.empty()) { pname16(body, cs().my_id); pblob(body, cs().my_chr); }
            }
            p8(f, COOP_GET); p16(f, (unsigned)body.size()); f += body;
            if (::send(s, f.data(), (int)f.size(), SEND_FLAGS) != (int)f.size()) break;
            char h[3];
            bool ok = false;
            while (recv_all(s, h, 3)) {            /* skip anything that isn't the answer */
                const unsigned typ = (uint8_t)h[0], n = (uint8_t)h[1] << 8 | (uint8_t)h[2];
                std::string p(n, '\0');
                if (n && !recv_all(s, &p[0], (int)n)) break;
                if (typ != COOP_INFO) continue;
                try {
                    const uint32_t ver = g32(p, 4);
                    size_t o = 8;
                    const std::string key = gblob(p, o);
                    const int have = (int)g8(p, o);
                    const int32_t blk = (int32_t)g32(p, o + 1);
                    float xyz[3];
                    for (int i = 0; i < 3; i++) { const uint32_t u = g32(p, o + 5 + 4 * i); memcpy(&xyz[i], &u, 4); }
                    const uint32_t age = g32(p, o + 17);
                    size_t o2 = o + 21;
                    const std::string hn = o2 < p.size() ? gblob(p, o2) : std::string();
                    std::map<std::string, std::string> names;
                    if (o2 < p.size()) {
                        const unsigned n = g8(p, o2++);
                        for (unsigned i = 0; i < n; i++) {
                            std::string id = p.substr(o2, 16);
                            if (id.size() < 16) throw Bad{E_BAD_REQUEST};
                            if (id.find('\0') != std::string::npos) id.erase(id.find('\0'));
                            o2 += 16;
                            names[id] = gblob(p, o2);
                        }
                    }
                    std::lock_guard<std::mutex> lk(cs().mu);
                    cs().host_name = hn;
                    cs().chr_names = names;
                    cs().ver = ver; cs().key = key; cs().have_pos = have; cs().blk = blk;
                    memcpy(cs().xyz, xyz, sizeof xyz); cs().age_ms = age; cs().t = now_s();
                    ok = true;
                } catch (const Bad&) {}
                break;
            }
            if (!ok) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        close_sock(s);
        {   /* no stale key while the host is away: a restarted host brings a new one */
            std::lock_guard<std::mutex> lk(cs().mu);
            cs().ver = 0; cs().key.clear(); cs().have_pos = 0;
        }
        logf("lost the connection to the host's game (retrying)");
        was_up = 0;
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}
}  // namespace

/* Guest: ask the host's game at "host[:port]" (default port 36100) for its key and position from now on. */
extern "C" int ds_coop_client_start(const char* server)
{
    static int started;
    if (started || !server || !*server) return started;
    if (!net_init()) return 0;
    std::string h = server, port = "36100";
    const size_t c = h.rfind(':');
    if (c != std::string::npos) { port = h.substr(c + 1); h.erase(c); }
    started = 1;
    std::thread(client_loop, h, port).detach();
    return 1;
}

/* Character names (UTF-16BE bytes) by online name. The host's own goes straight into the server's table; a guest's
 * goes out with its next COOP_GET. */
extern "C" void ds_coop_set_my_names(const char* online_id, const unsigned char* chr, unsigned n)
{
    const std::string id(online_id ? online_id : ""), c((const char*)chr, n);
    if (g_server) { std::lock_guard<std::mutex> lk(hs().mu); hs().chr_names[id] = c; }
    std::lock_guard<std::mutex> lk(cs().mu);
    cs().my_id = id; cs().my_chr = c;
}

/* The character name of the player with this online name (the server's table on the host, the last COOP_INFO on
 * a guest). Returns its length in bytes, 0 when unknown. */
extern "C" unsigned ds_coop_chr_name(const char* online_id, unsigned char* out, unsigned cap)
{
    std::string c;
    if (g_server) {
        std::lock_guard<std::mutex> lk(hs().mu);
        auto it = hs().chr_names.find(online_id);
        if (it != hs().chr_names.end()) c = it->second;
    } else {
        std::lock_guard<std::mutex> lk(cs().mu);
        auto it = cs().chr_names.find(online_id);
        if (it != cs().chr_names.end()) c = it->second;
    }
    if (c.empty() || c.size() > cap) return 0;
    memcpy(out, c.data(), c.size());
    return (unsigned)c.size();
}

/* Guest, at start-up: wait up to `ms` for the host's game to answer once; copies the host's online name ("" when
 * unknown). 1 when it answered. */
extern "C" int ds_coop_client_host_name(char* out, unsigned cap, unsigned ms)
{
    for (unsigned waited = 0;; waited += 50) {
        {
            std::lock_guard<std::mutex> lk(cs().mu);
            if (cs().t >= 0) { snprintf(out, cap, "%s", cs().host_name.c_str()); return 1; }
        }
        if (waited >= ms) { if (cap) out[0] = 0; return 0; }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

/* The host's key (version 0 = none yet) and, when it is known, its block and position with their age in ms
 * (counted to now). Returns 1 when the host answered within the last 4 s. */
extern "C" int ds_coop_client_info(unsigned char* key, unsigned cap, unsigned* key_len, unsigned* ver,
                                   int* blk, float* xyz, unsigned* age_ms)
{
    std::lock_guard<std::mutex> lk(cs().mu);
    const double since = cs().t < 0 ? 1e9 : now_s() - cs().t;
    if (key_len) {
        *key_len = 0;
        if (key && cs().key.size() <= cap) { memcpy(key, cs().key.data(), cs().key.size()); *key_len = (unsigned)cs().key.size(); }
    }
    if (ver) *ver = cs().ver;
    if (blk) *blk = cs().have_pos ? cs().blk : -1;
    if (xyz) memcpy(xyz, cs().xyz, sizeof cs().xyz);
    if (age_ms) {
        const double a = !cs().have_pos ? 1e12 : cs().age_ms + since * 1000.0;
        *age_ms = a > 4e9 ? 4000000000u : (unsigned)a;
    }
    return since < 4.0;
}

#ifdef DS_COOP_SERVER_MAIN
/* native test build: ds_coop_server <logfile> [--port N] [--coop-test]   (tools/coop/psnr_selftest.py) */
#include <stdlib.h>
int main(int argc, char** argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <logfile> [--port N] [--coop-test] | --client host[:port]\n", argv[0]); return 2; }
    if (!strcmp(argv[1], "--client") && argc > 2) {   /* the guest's side: print what the host's game answers */
        ds_coop_client_start(argv[2]);
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        unsigned char k[512]; unsigned n = 0, ver = 0, age = 0; int blk = 0; float xyz[3];
        const int up = ds_coop_client_info(k, sizeof k, &n, &ver, &blk, xyz, &age);
        printf("up %d key v%u %u bytes first %02X, block %#x at %.2f %.2f %.2f, age %u ms\n",
               up, ver, n, n ? k[0] : 0, (unsigned)blk, xyz[0], xyz[1], xyz[2], age);
        return up ? 0 : 1;
    }
    int port = 36100, coop_test = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--coop-test")) coop_test = 1;
    }
    g_log = fopen(argv[1], "a");
    if (!g_log) g_log = stderr;
    g_verbose = 1;
    if (!net_init()) return 1;
    if (coop_test) {   /* a known key and position for the COOP_GET check */
        const unsigned char k[5] = {1, 2, 3, 4, 5};
        const float xyz[3] = {1.5f, -2.25f, 300.0f};
        ds_coop_server_set_key(k, 5);
        ds_coop_server_set_pos(0x0200, xyz);
    }
    Server s;
    if (!s.open(port)) { fprintf(stderr, "cannot listen on %d\n", port); return 1; }
    printf("ds_coop_server listening on 127.0.0.1:%d\n", port);
    fflush(stdout);
    s.run();
}
#endif
