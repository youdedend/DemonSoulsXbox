/* Which XInput slot plays as PS3 port 0 (cellPad.c pad_poll_xinput, Demon's Souls NOTES fix 204).
 * Plain functions over plain arrays, so tests/test_pad_xi_route.c checks them without a pad. */
#ifndef PAD_XI_ROUTE_H
#define PAD_XI_ROUTE_H

/* A pad counts as in use while a button or trigger is down or a stick is pushed past about halfway
 * (after the deadzone): a resting or slightly drifting stick never takes port 0 from the pad in use. */
#define PAD_XI_ACTIVE_STICK 64
static int pad_xi_axis_out(unsigned char v) { return v < 128 - PAD_XI_ACTIVE_STICK || v > 128 + PAD_XI_ACTIVE_STICK; }
static int pad_xi_active(unsigned buttons, unsigned char l2, unsigned char r2,
                         unsigned char lx, unsigned char ly, unsigned char rx, unsigned char ry)
{
    return buttons != 0 || l2 > 30 || r2 > 30 ||
           pad_xi_axis_out(lx) || pad_xi_axis_out(ly) || pad_xi_axis_out(rx) || pad_xi_axis_out(ry);
}
#define pad_xi_state_active(hs) \
    pad_xi_active((hs)->buttons, (hs)->trigger_l2, (hs)->trigger_r2, \
                  (hs)->analog_lx, (hs)->analog_ly, (hs)->analog_rx, (hs)->analog_ry)

/* prev: the slot port 0 had (-1: none yet). ok/active: per slot (4). Returns the slot for port 0, -1
 * if no slot is connected. The pad in use keeps it; another pad in use takes it (lowest first);
 * nobody in use: the slot it had while still connected, else the lowest connected one. */
static int pad_xi_pick_port0(int prev, const int ok[4], const int active[4])
{
    const int have_prev = prev >= 0 && prev < 4 && ok[prev];
    if (have_prev && active[prev]) return prev;
    for (int i = 0; i < 4; i++) if (ok[i] && active[i]) return i;
    if (have_prev) return prev;
    for (int i = 0; i < 4; i++) if (ok[i]) return i;
    return -1;
}

/* map[port] = slot: port 0 and the port numbered like p0 swap, the rest stay. p0 < 0 or 0: identity. */
static void pad_xi_port_map(int p0, int map[4])
{
    for (int i = 0; i < 4; i++) map[i] = i;
    if (p0 > 0 && p0 < 4) { map[0] = p0; map[p0] = 0; }
}

#endif
