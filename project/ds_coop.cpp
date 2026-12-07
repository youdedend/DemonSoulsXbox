/* Demon's Souls co-op, step 1 (DES_COOP=host|guest): a white-phantom summon between two copies of the game with
 * FROM's sign server gone (docs/NOTES.md, co-op).
 *
 * The game's own session code does the work at both ends; this module only carries the host's session key from
 * one copy to the other through a file (the "mailbox", DES_COOP_MAILBOX, default <PS3_HDD0_ROOT>\..\..\coop):
 *   host   the per-step hook (func_0001B8D0, patches/lifted-code.patch) serialises the host's session key the way
 *          the sign-summon branch of func_003A1700 does (join type -1, then func_00DFE2F0's key) and hands the bytes
 *          to coop_export(), which writes host_key.bin when they change.
 *   guest  the hook reads them back with coop_import() and runs the guest branch of func_003A1700: SetJoinType,
 *          func_00DFF0D0 rebuilds the key, func_0053CFE8 joins the host's room.
 * When: F6 (host: write the key now) / F7 (guest: join now), or by themselves with DES_COOP_AUTO=1 (host: every
 * second; guest: when a new key appears, again every 3 s until a join is under way).
 * The login is skipped while DES_COOP is set (login state 6 goes straight to "logged in", func_00199EF8) and
 * IsLoggedIn (func_00568400) answers yes; coop_logged_in_from() logs who asks. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <time.h>
#include <chrono>
#include <thread>
#include "ds_joincode.h"
#ifdef _WIN32
#include <windows.h>
#define COOP_SEP "\\"
#else
#include <sys/stat.h>
#define COOP_SEP "/"
#endif

extern "C" unsigned long long ps3_qpc_us(void);
/* ds_coop_server.cpp: the host's built-in server and the guest's line to it (launcher Host / Join) */
extern "C" int ds_coop_server_start(int port);
extern "C" void ds_coop_server_set_key(const unsigned char* p, unsigned n);
extern "C" void ds_coop_server_set_pos(int blk, const float* xyz);
extern "C" int ds_coop_client_start(const char* server);
extern "C" int ds_coop_client_host_name(char* out, unsigned cap, unsigned ms);
/* ds_upnp.cpp: ask the router to forward ports to this machine (UPnP IGD, else NAT-PMP) */
extern "C" int ds_upnp_open(const unsigned short* tcp_ports, int ntcp, const unsigned short* udp_ports, int nudp,
                            unsigned lease_s, char* why, unsigned why_cap);
extern "C" void ds_upnp_close(void);
extern "C" int ds_coop_client_info(unsigned char* key, unsigned cap, unsigned* key_len, unsigned* ver,
                                   int* blk, float* xyz, unsigned* age_ms);

namespace {
int g_mode = -1;          /* 0 off, 1 host, 2 guest */
int g_auto = 0;
std::string g_dir;
unsigned char g_last[0x200];
unsigned g_last_n = 0;
unsigned long long g_next_us = 0;
unsigned long long g_key_mtime = 0;    /* guest: the key file's time when it was last used */
int g_join_state = 0;                  /* guest: 0 waiting, 1 join called (rc 1), 2 failed (retry) */
int g_net = 0;                         /* 1: key and position go through the host's game (Host / Join), not files */

/* Host / Join from the launcher (no DES_COOP_MAILBOX): the host's game is the server, so it has to listen
 * before the runtime's own client connects to it during boot -- this runs when the program starts. The guest
 * opens its line to the host's game (PSNR_SERVER) at the same time. Dev runs set DES_COOP_MAILBOX and keep the
 * files and their own test server. */
struct NetStart {
    NetStart()
    {
        const char* m = getenv("DES_COOP");
        const char* d = getenv("DES_COOP_MAILBOX");
        if (!m || !*m || (d && *d)) return;
        const char* srv = getenv("PSNR_SERVER");
        if (m[0] == 'h' || m[0] == 'H') {
            int port = 36100;
            if (srv && strchr(srv, ':')) port = atoi(strchr(srv, ':') + 1);
            if (!ds_coop_server_start(port))
                fprintf(stderr, "[coop] could not start the co-op server on port %d: is another copy hosting?\n", port);
            else open_router_ports((unsigned short)port);
        } else if (m[0] == 'g' || m[0] == 'G' || m[0] == 'j' || m[0] == 'J') {
            /* A join code ("amber-tiger-lake-moon", ds_joincode.h) becomes the host's address here, before the
             * runtime's psnr client reads PSNR_SERVER; an address or a host name is used as it is. */
            char ip[32];
            const int jc = srv ? ds_joincode_decode(srv, ip, sizeof ip) : 0;
            if (jc == 1) {
                fprintf(stderr, "[coop] join code \"%s\" -> the host's address\n", srv);
#ifdef _WIN32
                _putenv_s("PSNR_SERVER", ip);
#else
                setenv("PSNR_SERVER", ip, 1);
#endif
                srv = getenv("PSNR_SERVER");
            } else if (jc < 0) {
                fprintf(stderr, "[coop] \"%s\" looks like a join code but a word is not one of the code words"
                                " (check the spelling)\n", srv);
            }
            ds_coop_client_start(srv);
            unique_name();
        }
        /* Both games' datagrams go through the host's own server (the relay), from the first one. The server is the
         * host's game, so that costs nothing, and it is the one path known to work through a carrier NAT (phone
         * hotspot) or a router that rewrites the guest's address: the probes come back on it. Tested 2026-11-29
         * from a phone hotspot: with direct packets first the host's game saw the guest at two addresses (the
         * router's port 59018, then its member address :3658) and no join completed. */
        {
            const char* fr = getenv("PSNR_FORCE_RELAY");
            if (!fr || !*fr) {
#ifdef _WIN32
                _putenv_s("PSNR_FORCE_RELAY", "1");
#else
                setenv("PSNR_FORCE_RELAY", "1", 1);
#endif
            }
        }
#ifdef _WIN32
        _putenv_s("PSNR_RECONNECT", "1");   /* the runtime keeps trying the server: the host may start later */
#else
        setenv("PSNR_RECONNECT", "1", 1);
#endif
    }

    /* No port forwarding by hand: the host's game asks the router to forward the server's port (TCP + UDP) and the
     * game's P2P port (UDP) to this machine (ds_upnp.cpp: UPnP, else NAT-PMP), on its own thread since discovery
     * takes seconds. ds_upnp renews the lease (30 minutes, so a game killed outright leaves nothing open for long)
     * and a normal exit removes them. Until the router has said yes this retries every 2 minutes. DES_COOP_UPNP=0
     * turns it off (ports forwarded by hand, or a VPN). */
    static void open_router_ports(unsigned short srv_port)
    {
        const char* e = getenv("DES_COOP_UPNP");
        if (e && e[0] == '0') { fprintf(stderr, "[coop] router ports: not asked (DES_COOP_UPNP=0)\n"); return; }
        const char* pp = getenv("PS3_NET_P2P_PORT");
        const unsigned short p2p = (unsigned short)(pp && atoi(pp) > 0 ? atoi(pp) : 3658);
        atexit(ds_upnp_close);   /* safe when nothing was opened; removes what a partly failed attempt did open */
        std::thread([srv_port, p2p] {
            for (std::string said;;) {
                const unsigned short tcp[1] = { srv_port }, udp[2] = { srv_port, p2p };
                char why[256] = "";
                const char* le = getenv("DES_COOP_UPNP_LEASE");   /* dev: a short lease renews sooner */
                const unsigned lease = le && atoi(le) >= 30 ? (unsigned)atoi(le) : 1800u;
                const int ok = ds_upnp_open(tcp, 1, udp, 2, lease, why, sizeof why);
                const std::string line = std::string(ok ? "open -- " : "not opened -- ") + why;
                if (line != said)
                    fprintf(stderr, "[coop] router ports TCP %u, UDP %u + %u: %s\n", srv_port, srv_port, p2p, line.c_str());
                said = line;
                if (ok) return;   /* ds_upnp keeps them renewed from here */
                std::this_thread::sleep_for(std::chrono::minutes(2));
            }
        }).detach();
    }

    /* Two players with the same online name (both left at a default, two Steam Decks' "deck") are one player to
     * the game: the guest joined and dropped every 15 s in that test. The game reads its own name once, early in
     * boot, so it has to be settled here, before main: if the host's game is up, ask its name and add "-2" to ours
     * when they match; if it is not up yet (the guest started first), add "-2" anyway -- a renamed guest is
     * harmless, a clash is not. The same rules as np_psnr.c clean_online_id: 3-16 letters, digits, '-' and '_',
     * starting with a letter; else the OS login name. */
    static void unique_name()
    {
        char host[64] = "";
        const int known = ds_coop_client_host_name(host, sizeof host, 2000) && host[0];
        /* read past the runtime's getenv cache (it keeps the first answer it sees, and the rename below must be
         * what np_psnr_setup reads later) */
        static char env[3][128];
        const char* names[3] = { "PS3_NP_ONLINE_ID", "USERNAME", "USER" };
        const char* cand[3];
        for (int i = 0; i < 3; i++) {
#ifdef _WIN32
            const DWORD n = GetEnvironmentVariableA(names[i], env[i], sizeof env[i]);
            cand[i] = n && n < sizeof env[i] ? env[i] : nullptr;
#else
            const char* v = getenv(names[i]);
            cand[i] = v ? (snprintf(env[i], sizeof env[i], "%s", v), env[i]) : nullptr;
#endif
        }
        char mine[17] = "";
        for (int i = 0; i < 3 && !mine[0]; i++) {
            int n = 0;
            for (const char* c = cand[i]; c && *c && n < 16; c++)
                if ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_')
                    mine[n++] = *c;
            mine[n] = 0;
            if (n < 3 || !((mine[0] >= 'a' && mine[0] <= 'z') || (mine[0] >= 'A' && mine[0] <= 'Z'))) mine[0] = 0;
        }
        if (!mine[0]) strcpy(mine, "PS3Player");   /* np_psnr_setup's own last resort */
        if (known && strcmp(mine, host)) return;
        mine[14] = 0;
        strcat(mine, "-2");
        if (known) fprintf(stderr, "[coop] the host is also \"%s\": joining as \"%s\"\n", host, mine);
        else fprintf(stderr, "[coop] the host's game is not up yet: joining as \"%s\" so the names cannot clash\n", mine);
#ifdef _WIN32
        _putenv_s("PS3_NP_ONLINE_ID", mine);
#else
        setenv("PS3_NP_ONLINE_ID", mine, 1);
#endif
    }
} g_net_start;

void init()
{
    if (g_mode >= 0) return;
    const char* m = getenv("DES_COOP");
    g_mode = !m || !*m ? 0 : (m[0] == 'h' || m[0] == 'H') ? 1
           : (m[0] == 'g' || m[0] == 'G' || m[0] == 'j' || m[0] == 'J') ? 2 : 0;   /* "join" = guest */
    const char* a = getenv("DES_COOP_AUTO");
    g_auto = a && *a == '1';
    const char* d = getenv("DES_COOP_MAILBOX");
    g_net = !(d && *d);
    if (g_net) {
        g_auto = 1;
        if (g_mode)
            fprintf(stderr, "[coop] %s, %s\n", g_mode == 1 ? "host (Host / Join: this game is the server)" : "guest",
                    g_mode == 1 ? "waiting for a player to join" : getenv("PSNR_SERVER") ? getenv("PSNR_SERVER") : "(no host address)");
        return;
    }
    if (d && *d) g_dir = d;
    else {
        const char* h = getenv("PS3_HDD0_ROOT");
        g_dir = std::string(h && *h ? h : ".") + COOP_SEP ".." COOP_SEP ".." COOP_SEP "coop";
    }
#ifdef _WIN32
    CreateDirectoryA(g_dir.c_str(), NULL);
#else
    mkdir(g_dir.c_str(), 0755);
#endif
    if (g_mode)
        fprintf(stderr, "[coop] %s, mailbox %s%s\n", g_mode == 1 ? "host" : "guest", g_dir.c_str(),
                g_auto ? ", automatic (DES_COOP_AUTO=1)" : ", F6 = host writes its key, F7 = guest joins");
}

std::string key_path() { return g_dir + COOP_SEP "host_key.bin"; }

int key_edge(int vk)
{
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    static unsigned short was[256];
    const unsigned short now = (GetAsyncKeyState(vk) & 0x8000) ? 1 : 0;
    const int edge = now && !was[vk & 255];
    was[vk & 255] = now;
    return edge;
#else
    (void)vk;
    return 0;
#endif
}

unsigned long long file_time(const std::string& p)
{
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(p.c_str(), GetFileExInfoStandard, &a)) return 0;
    return ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
#else
    struct stat st;
    if (stat(p.c_str(), &st)) return 0;
    return (unsigned long long)st.st_mtime;   /* seconds: a new key a second later is still seen on the next poll */
#endif
}
}  // namespace

namespace {
extern int g_guest_blk;
extern int g_keep_state;
extern int g_press;
int host_fresh(int* blk, float* xyz);
int same_map(int a, int b);
}

extern "C" int coop_mode(void)
{
    init();
    return g_mode;
}

/* 1 when the step hook should run its part now (host: serialise the key; guest: join). */
extern "C" int coop_poll(void)
{
    init();
    if (!g_mode) return 0;
    const unsigned long long t = ps3_qpc_us();
    if (g_mode == 1) {
        /* F6 / F7 by hand only in dev runs: in Host / Join everything is automatic, and F7 is Easy mode (fix 164) */
        if (!g_net && key_edge(0x75 /* F6 */)) return 1;
        if (g_auto && t >= g_next_us) { g_next_us = t + 1000000ull; return 1; }
        return 0;
    }
    if (!g_net && key_edge(0x76 /* F7 */)) { g_join_state = 0; return 1; }
    if (!g_auto || t < g_next_us) return 0;
    g_next_us = t + 3000000ull;
    { int hb = -1;      /* not while the host is known to be in another map (see "Following the host") */
      if (host_fresh(&hb, 0) && g_guest_blk >= 0 && !same_map(hb, g_guest_blk)) return 0; }
    unsigned long long ft;
    if (g_net) {
        unsigned v = 0;
        ds_coop_client_info(0, 0, 0, &v, 0, 0, 0);
        ft = v;
        if (!v) g_key_mtime = 0;   /* line to the host down: the same key counts as new once it is back */
    }
    else ft = file_time(key_path());
    if (!ft) return 0;
    if (ft != g_key_mtime) { g_key_mtime = ft; g_join_state = 0; }
    return g_join_state != 1;
}

extern "C" void coop_export(const unsigned char* p, unsigned n, unsigned room_hi, unsigned room_lo)
{
    if (n > sizeof g_last) n = sizeof g_last;
    if (n == g_last_n && !memcmp(p, g_last, n)) return;
    memcpy(g_last, p, n);
    g_last_n = n;
    if (g_net) {
        ds_coop_server_set_key(p, n);
        fprintf(stderr, "[coop] host key ready: %u bytes, room %08X%08X\n", n, room_hi, room_lo);
        return;
    }
    const std::string fin = key_path(), tmp = fin + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) { fprintf(stderr, "[coop] cannot write %s\n", tmp.c_str()); return; }
    fwrite(&n, 4, 1, f);
    fwrite(p, 1, n, f);
    fclose(f);
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    MoveFileExA(tmp.c_str(), fin.c_str(), MOVEFILE_REPLACE_EXISTING);
#else
    /* UWP: MoveFileExA is not part of the AppContainer import surface. The
     * UCRT's rename() replaces an existing destination (it is MoveFileExW with
     * MOVEFILE_REPLACE_EXISTING inside), which is exactly what this wants. */
    rename(tmp.c_str(), fin.c_str());
#endif
    fprintf(stderr, "[coop] host key written: %u bytes, room %08X%08X\n", n, room_hi, room_lo);
}

/* the host's key bytes, or 0 when there are none yet */
extern "C" unsigned coop_import(unsigned char* p, unsigned cap)
{
    if (g_net) {
        unsigned n = 0, v = 0;
        ds_coop_client_info(p, cap, &n, &v, 0, 0, 0);
        if (!v || !n) fprintf(stderr, "[coop] no host key yet (the host's game has not made its session)\n");
        return v ? n : 0;
    }
    FILE* f = fopen(key_path().c_str(), "rb");
    if (!f) { fprintf(stderr, "[coop] no host key yet (%s)\n", key_path().c_str()); return 0; }
    unsigned n = 0;
    const size_t got = fread(&n, 4, 1, f) == 1 && n <= cap ? fread(p, 1, n, f) : 0;
    fclose(f);
    if (!got || got != n) { fprintf(stderr, "[coop] host key file unreadable\n"); return 0; }
    return n;
}

extern "C" void coop_join_result(int rc)
{
    g_join_state = rc == 1 ? 1 : 2;
    fprintf(stderr, "[coop] join call returned %d%s\n", rc, rc == 1 ? " (join under way)" : " (will retry)");
}

/* Where the guest arrives (the step hook, des_coop_step): the host leaves its map block and position in
 * <mailbox>/host_pos.txt four times a second; the guest reads it while its join is under way. */
extern "C" void coop_host_pos(int blk, const float* xyz)
{
    static unsigned long long next;
    const unsigned long long t = ps3_qpc_us();
    if (g_mode != 1 || t < next) return;
    next = t + 250000ull;
    if (g_net) { ds_coop_server_set_pos(blk, xyz); return; }
    const std::string fin = g_dir + COOP_SEP "host_pos.txt", tmp = fin + ".tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f) return;
    fprintf(f, "%d %.4f %.4f %.4f\n", blk, (double)xyz[0], (double)xyz[1], (double)xyz[2]);
    fclose(f);
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    MoveFileExA(tmp.c_str(), fin.c_str(), MOVEFILE_REPLACE_EXISTING);
#else
    rename(tmp.c_str(), fin.c_str());   /* UWP: see ds_coop_host_key_write above */
#endif
}

/* Following the host between maps. A join only works with both players in the same map (in another one the game's
 * own join fails: OnFailedJoinSession, over and over, and the host re-creates its room each time). So the guest
 * joins only when the host's position file is fresh and names the guest's own map; the co-op script module moves
 * the guest to the host's map first (coop.lua, COOP_Follow*), asking through coop_lua_query:
 *   get follow      0 = wait, 1 = the host is in another map (host_area / host_block say which),
 *                   2 = no sign of the host for a minute since "lost" was set
 *   get host_area, get host_block */
namespace {
int g_guest_blk = -1;                   /* the guest's own map block, from the step hook */
unsigned long long g_lost_us = 0;       /* when the script said the session was lost */

/* the host's block and position, when the host wrote them within the last 4 seconds */
int host_fresh(int* blk, float* xyz)
{
    if (g_net) {
        unsigned age = 0;
        float v[3];
        int b = -1;
        ds_coop_client_info(0, 0, 0, 0, &b, v, &age);
        if (b < 0 || age > 4000) return 0;
        *blk = b;
        if (xyz) memcpy(xyz, v, sizeof v);
        return 1;
    }
    const std::string p = g_dir + COOP_SEP "host_pos.txt";
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA a;
    FILETIME now;
    if (!GetFileAttributesExA(p.c_str(), GetFileExInfoStandard, &a)) return 0;
    GetSystemTimeAsFileTime(&now);
    const unsigned long long t0 = ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
    const unsigned long long t1 = ((unsigned long long)now.dwHighDateTime << 32) | now.dwLowDateTime;
    if (t1 - t0 > 40000000ull) return 0;
#else
    struct stat st;
    if (stat(p.c_str(), &st) || time(NULL) - st.st_mtime > 4) return 0;
#endif
    FILE* f = fopen(p.c_str(), "r");
    if (!f) return 0;
    float v[3];
    const int n = fscanf(f, "%d %f %f %f", blk, &v[0], &v[1], &v[2]);
    fclose(f);
    if (n != 4) return 0;
    if (xyz) memcpy(xyz, v, sizeof v);
    return 1;
}
int same_map(int a, int b) { return (a & 0xFFFF) == (b & 0xFFFF); }
}  // namespace

extern "C" void coop_guest_blk(int blk) { g_guest_blk = blk; }

/* The guest's souls across the map load it makes by itself to follow the host. That load added souls nobody
 * earned (4102 -> 8611 in the tests, 6361 in one; no script of ours ran in between, with or without the switch to
 * soul form; g_Initialize's AddBlockClearBonus, "souls not obtained yet", is the suspect). The script says
 * souls_keep 1 before it starts the warp and 2 once the map is in; the step hook passes the current count and
 * writes back what this returns when it is not -1. */
namespace { int g_keep_state = 0, g_keep = -1, g_regroup = 0; }

/* "<name> has left." on the guest (event text 20001020) is a box that waits for OK, shown every time the host
 * changes map. It is not opened by the scripts (OnLeavePlayer never runs) and proxy:CloseMenu() leaves it up, so
 * the script asks for the button instead: "set press_ok 1" while it sees an info box at the moments it expects
 * that one. The step hook then holds CROSS for a few steps, lets go, and says when it is done.
 * Returns the pad mask to inject, or ~0u when there is nothing to do. */
namespace { int g_press = 0; }
extern "C" unsigned coop_pad_inject(void)
{
    if (g_press <= 0) return ~0u;
    g_press--;
    return g_press >= 12 ? 0x4000u : 0u;     /* 6 steps down (CROSS), 12 steps up */
}
extern "C" int coop_souls_fix(int now)
{
    if (g_keep_state == 1) { g_keep = now; g_keep_state = 3; return -1; }      /* remembered, waiting for the load */
    if (g_keep_state == 2) {
        g_keep_state = 0;
        const int was = g_keep;
        g_keep = -1;
        return was >= 0 && now != was ? was : -1;
    }
    return -1;
}

extern "C" int coop_guest_host_pos(int* blk, float* xyz)
{
    static unsigned long long next;
    const unsigned long long t = ps3_qpc_us();
    if (g_mode != 2 || t < next) return 0;
    if (g_regroup) {             /* "set regroup 1": a guest that went down gets up next to the host (returns 2) */
        next = t + 250000ull;
        if (!host_fresh(blk, xyz) || !same_map(*blk, g_guest_blk)) return 0;
        g_regroup = 0;
        return 2;
    }
    if (g_join_state != 1) return 0;
    next = t + 250000ull;
    if (g_net) return host_fresh(blk, xyz);
    FILE* f = fopen((g_dir + COOP_SEP "host_pos.txt").c_str(), "r");
    if (!f) return 0;
    const int n = fscanf(f, "%d %f %f %f", blk, &xyz[0], &xyz[1], &xyz[2]);
    fclose(f);
    return n == 4;
}

/* What the co-op script module (tools/coop/coop.lua) keeps across map loads: named numbers. Its script globals
 * are gone after every load, and the event flags it could use are rolled back on the guest's way home.
 *   print("COOPQ set <name> <number>")   -> the number
 *   print("COOPQ get <name>")            -> the number, 0 when never set
 * (the scripts' print returns the answer: func_00C02C78 in patches/lifted-code.patch). In memory only: a game
 * closed in the middle of a session loses it. */
extern "C" double coop_lua_query(const char* q)
{
    static struct { char name[40]; double v; } kv[128];
    static int n;
    char op[8] = "", name[40] = "";
    double v = 0;
    const int got = sscanf(q, "%7s %39s %lf", op, name, &v);
    if (got < 2) return 0;
    if (!strcmp(op, "get") && (!strcmp(name, "follow") || !strcmp(name, "host_area") || !strcmp(name, "host_block"))) {
        int hb = -1;
        const int fresh = host_fresh(&hb, 0);
        if (name[0] == 'h') return !fresh ? -1 : name[5] == 'a' ? (double)((hb >> 8) & 0xFF) : (double)(hb & 0xFF);
        if (fresh) { g_lost_us = ps3_qpc_us(); return g_guest_blk >= 0 && !same_map(hb, g_guest_blk) ? 1 : 0; }
        return g_lost_us && ps3_qpc_us() - g_lost_us > 60000000ull ? 2 : 0;
    }
    if (!strcmp(op, "set") && !strcmp(name, "lost") && v == 1) g_lost_us = ps3_qpc_us();
    if (!strcmp(op, "get") && !strcmp(name, "mode")) return g_mode;       /* 1 host, 2 guest */
    if (!strcmp(op, "set") && !strcmp(name, "press_ok")) { if (g_press <= 0) g_press = 18; return v; }   /* coop_pad_inject */
    if (!strcmp(op, "set") && !strcmp(name, "regroup")) { g_regroup = v != 0; return v; }   /* coop_guest_host_pos */
    if (!strcmp(op, "set") && !strcmp(name, "souls_keep")) {            /* see coop_souls_fix */
        if (v == 1 || (v == 2 && g_keep_state == 3)) g_keep_state = (int)v;   /* 2 only after a count was remembered */
        return v;
    }
    if (!strcmp(op, "get") && !strncmp(name, "env_", 4)) {                /* DEV: get env_X = the number in COOP_X */
        const std::string e = std::string("COOP_") + (name + 4);
        const char* x = getenv(e.c_str());
        return x ? atof(x) : 0;
    }
    int i = 0;
    while (i < n && strcmp(kv[i].name, name)) i++;
    if (!strcmp(op, "set") && got == 3) {
        if (i == n) { if (n == 128) return 0; strcpy(kv[n++].name, name); }
        kv[i].v = v;
        return v;
    }
    return i < n ? kv[i].v : 0;
}

/* IsLoggedIn (func_00568400) callers, once each */
extern "C" void coop_logged_in_from(unsigned lr)
{
    static unsigned seen[64];
    static int n;
    for (int i = 0; i < n; i++)
        if (seen[i] == lr) return;
    if (n < 64) seen[n++] = lr;
    fprintf(stderr, "[coop] IsLoggedIn asked from 0x%08X\n", lr);
}

/* Character names over the other players. The game labels a remote player with its NP online name: the session
 * update (func_005277C0, every tick) copies it into that player's PlayerGameData +0x90, which the name plate, the
 * "<name> has left." texts (func_0090EB88 + 0x90) and the game's own joined/left bookkeeping (wide strcmp,
 * func_00571358 / func_00571748) all read. So the swap happens right there (ppu_recomp_036.cpp, after the copy):
 * every write of +0x90 becomes the character name and every reader sees the same one. The step hook passes this
 * player's own name (PlayerGameData +0x90, "RooRoo" in the test save); it goes to the other player keyed by our
 * online name -- the host's straight into its server's table, a guest's with each COOP_GET. The NpId, Matching2 and
 * the server's member names are never touched. Strings are UTF-16 code units, 16 at most. */
extern "C" const char* np_psnr_online_id(void);
extern "C" void ds_coop_set_my_names(const char* online_id, const unsigned char* chr, unsigned n);
extern "C" unsigned ds_coop_chr_name(const char* online_id, unsigned char* out, unsigned cap);

namespace {
int wlen(const unsigned short* w) { int n = 0; while (n < 16 && w[n]) n++; return n; }
std::string wprint(const unsigned short* w)   /* for the log: ASCII as is, the rest as ? */
{
    std::string s;
    for (int i = 0, n = wlen(w); i < n; i++) s += w[i] >= 0x20 && w[i] < 0x7F ? (char)w[i] : '?';
    return s;
}
}  // namespace

extern "C" void coop_my_name(const unsigned short* own)
{
    init();
    if (!g_mode) return;
    const int n = wlen(own);
    for (int i = 0; i < n; i++) if (own[i] < 0x20) return;       /* not a name (yet) */
    const char* id = np_psnr_online_id();
    static unsigned short published[17];
    if (!n || !id || !*id || !memcmp(published, own, sizeof published)) return;
    unsigned char be[32];
    for (int i = 0; i < n; i++) { be[2 * i] = (unsigned char)(own[i] >> 8); be[2 * i + 1] = (unsigned char)own[i]; }
    ds_coop_set_my_names(id, be, (unsigned)(2 * n));
    memset(published, 0, sizeof published);
    memcpy(published, own, 2 * n);
    fprintf(stderr, "[coop] my character \"%s\" (online name \"%s\") goes to the other player\n", wprint(own).c_str(), id);
}

/* in: the online name the game just wrote for a remote player; out: that player's character name. 1 = use out. */
extern "C" int coop_name_map(const unsigned short* in, unsigned short* out)
{
    if (g_mode <= 0) return 0;
    const int n = wlen(in);
    if (!n) return 0;
    char key[17];
    for (int i = 0; i < n; i++) { if (in[i] >= 0x80) return 0; key[i] = (char)in[i]; }   /* online names are ASCII */
    key[n] = 0;
    unsigned char be[34];
    const unsigned m = ds_coop_chr_name(key, be, 32);
    if (!m) return 0;
    memset(out, 0, 17 * sizeof *out);
    for (unsigned i = 0; i < m / 2; i++) out[i] = (unsigned short)(be[2 * i] << 8 | be[2 * i + 1]);
    static std::string said;
    const std::string line = std::string(key) + " -> " + wprint(out);
    if (line != said) { fprintf(stderr, "[coop] shown as its character: %s\n", line.c_str()); said = line; }
    return 1;
}
