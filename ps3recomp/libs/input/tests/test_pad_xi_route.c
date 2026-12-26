/* cellPad's XInput slots -> PS3 ports (Demon's Souls NOTES fix 204, GitHub #47): a pad that XInput put
 * in slot 1-3 drives port 0 (the one a single-player game reads) when it is the pad in use or the only
 * one; a pad in use takes port 0 from an idle one (a receiver or virtual pad in slot 0); every pad keeps
 * exactly one port; rumble reaches the pad behind the port; PAD_PORT0_FOLLOW=0 is the old slot = port.
 *
 * Windows only (the XInput backend). From the ps3recomp root:
 *   clang -std=gnu17 -I include -D_CRT_SECURE_NO_WARNINGS libs/input/tests/test_pad_xi_route.c \
 *         -o test_pad_xi_route.exe -luser32 && test_pad_xi_route.exe
 *
 * No controller is opened: XInputGetState / XInputSetState are fakes over four slots.
 */
#include "../cellPad.c"
#include <assert.h>
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
u32 cellGcm_flip_request_count(void) { return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
volatile long g_osk_host_window_open;   /* the Windows keyboard / mouse layer's links */
int ps3_host_client_to_guest(int cx, int cy, int cw, int ch, float* gx, float* gy)
{ (void)cx; (void)cy; (void)cw; (void)ch; (void)gx; (void)gy; return 0; }

/* ---- the fake XInput ---------------------------------------------------------- */
static int s_plugged[4];
static XINPUT_GAMEPAD s_gp[4];
static int s_rumble_slot = -1, s_rumble_calls;
static WORD s_rumble_lo, s_rumble_hi;
static DWORD WINAPI fake_get(DWORD i, XINPUT_STATE* st)
{
    if (i >= 4 || !s_plugged[i]) return ERROR_DEVICE_NOT_CONNECTED;
    st->Gamepad = s_gp[i];
    return ERROR_SUCCESS;
}
static WORD s_motor_lo[4], s_motor_hi[4];   /* what each slot's motors were last set to */
static DWORD WINAPI fake_set(DWORD i, XINPUT_VIBRATION* v)
{
    s_rumble_slot = (int)i; s_rumble_calls++;
    s_rumble_lo = v->wLeftMotorSpeed; s_rumble_hi = v->wRightMotorSpeed;
    if (i < 4) { s_motor_lo[i] = v->wLeftMotorSpeed; s_motor_hi[i] = v->wRightMotorSpeed; }
    return ERROR_SUCCESS;
}

static void reset(int follow)
{
    memset(s_plugged, 0, sizeof s_plugged);
    memset(s_gp, 0, sizeof s_gp);
    memset(s_pad_empty_until, 0, sizeof s_pad_empty_until);
    s_xi_port0_slot = -1;
    for (int i = 0; i < 4; i++) s_xi_slot_of_port[i] = i;
    _putenv(follow ? "PAD_PORT0_FOLLOW=" : "PAD_PORT0_FOLLOW=0");
    s_xi_follow = -1;   /* read the variable again */
}
/* One poll; empty slots are looked at again at once (the 1 s recheck is a separate concern). */
static void poll(void) { memset(s_pad_empty_until, 0, sizeof s_pad_empty_until); pad_poll_xinput(); }
/* Which slot's pad a port shows: each slot's pad holds a distinct right trigger (10 + slot). */
static int shows(int port)
{
    if (!s_host_state[port].connected) return -1;
    return s_host_state[port].trigger_r2 - 10;
}
static void plug(int slot) { s_plugged[slot] = 1; s_gp[slot].bRightTrigger = (BYTE)(10 + slot); }

static void test_pure(void)
{
    int ok[4] = {0, 1, 0, 0}, act[4] = {0};
    assert(pad_xi_pick_port0(-1, ok, act) == 1);           /* only pad in slot 1 */
    int ok2[4] = {1, 1, 0, 0};
    assert(pad_xi_pick_port0(-1, ok2, act) == 0);          /* lowest when nobody is in use */
    int act1[4] = {0, 1, 0, 0};
    assert(pad_xi_pick_port0(0, ok2, act1) == 1);          /* the pad in use takes it */
    assert(pad_xi_pick_port0(1, ok2, act) == 1);           /* and keeps it when idle */
    int act01[4] = {1, 1, 0, 0};
    assert(pad_xi_pick_port0(1, ok2, act01) == 1);         /* both in use: the holder keeps it */
    int none[4] = {0};
    assert(pad_xi_pick_port0(2, none, act) == -1);
    int map[4];
    pad_xi_port_map(2, map);  assert(map[0] == 2 && map[1] == 1 && map[2] == 0 && map[3] == 3);
    pad_xi_port_map(0, map);  assert(map[0] == 0 && map[1] == 1 && map[2] == 2 && map[3] == 3);
    pad_xi_port_map(-1, map); assert(map[0] == 0 && map[3] == 3);
    /* resting / drifting sticks are not "in use"; half a push is */
    assert(!pad_xi_active(0, 0, 0, 128, 128, 128, 128));
    assert(!pad_xi_active(0, 30, 0, 128 + 64, 128 - 64, 128, 128));
    assert(pad_xi_active(0, 0, 0, 128 + 65, 128, 128, 128));
    assert(pad_xi_active(0, 31, 0, 128, 128, 128, 128));
    assert(pad_xi_active(CELL_PAD_CTRL_CROSS, 0, 0, 128, 128, 128, 128));
}

static void test_poll(void)
{
    p_xi_get_state = fake_get;
    p_xi_set_state = fake_set;
    s_xi_tried = 1;

    /* #47: the 360 pad alone in slot 1 (the MSI pad, slot 0, unplugged): it is port 0. */
    reset(1);
    plug(1);
    poll();
    assert(shows(0) == 1 && shows(1) == -1 && shows(2) == -1 && shows(3) == -1);

    /* Its buttons and sticks come through on port 0. */
    s_gp[1].wButtons = XINPUT_GAMEPAD_A;
    s_gp[1].sThumbLY = 32767;
    poll();
    assert(shows(0) == 1 && (s_host_state[0].buttons & CELL_PAD_CTRL_CROSS));
    assert(s_host_state[0].analog_ly < 10);

    /* Rumble on port 0 reaches slot 1. */
    vm_base = (uint8_t*)VirtualAlloc(NULL, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    assert(vm_base);
    s_pad_initialized = 1;
    CellPadActParam* ap = (CellPadActParam*)(vm_base + 0x100);
    ap->motor[CELL_PAD_ACTUATOR_PARAM_SMALL] = 1;
    ap->motor[CELL_PAD_ACTUATOR_PARAM_LARGE] = 0;
    s_rumble_calls = 0;   /* port 0 moving to slot 1 already sent it the port's level (0) */
    assert(cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)0x100) == CELL_OK);
    assert(s_rumble_calls == 1 && s_rumble_slot == 1);

    /* A receiver / virtual pad sitting idle in slot 0, the real pad in slot 1: at first port 0 is the
     * lowest (slot 0); the moment the real pad is used it takes port 0, and keeps it once idle. The
     * slot-0 pad moves to port 1: one port each. */
    reset(1);
    plug(0); plug(1);
    poll();
    assert(shows(0) == 0 && shows(1) == 1);
    s_gp[1].wButtons = XINPUT_GAMEPAD_START;
    poll();
    assert(shows(0) == 1 && shows(1) == 0 && (s_host_state[0].buttons & CELL_PAD_CTRL_START));
    s_gp[1].wButtons = 0;
    poll();
    assert(shows(0) == 1 && shows(1) == 0);
    /* a slightly drifting stick on the idle pad does not take it back */
    s_gp[0].sThumbLX = 12000;
    poll();
    assert(shows(0) == 1);
    /* pressing on the other pad does */
    s_gp[0].wButtons = XINPUT_GAMEPAD_B;
    poll();
    assert(shows(0) == 0 && shows(1) == 1);
    s_gp[0].wButtons = 0; s_gp[0].sThumbLX = 0;

    /* The port-0 pad unplugged: port 0 falls back to the remaining one. */
    s_gp[1].wButtons = XINPUT_GAMEPAD_X;
    poll();
    assert(shows(0) == 1);
    s_plugged[1] = 0;
    poll();
    assert(shows(0) == 0 && shows(1) == -1);

    /* Everything unplugged: port 0 is not connected (the keyboard / virtual pad take over later in the
     * poll, as before); plugging a pad into slot 3 makes it port 0 again. */
    s_plugged[0] = 0;
    poll();
    assert(shows(0) == -1 && shows(1) == -1 && shows(2) == -1 && shows(3) == -1);
    plug(3);
    poll();
    assert(shows(0) == 3 && shows(3) == -1);

    /* A rumble running when port 0 moves: the pad that gave it up stops, the pad that took it rumbles; the
     * game's later stop reaches the new pad. Two pads in slots 0 and 1, then slots 0 and 2 (other ports
     * keep theirs). */
    for (int other = 1; other <= 2; other++) {
        reset(1);
        memset(s_rumble, 0, sizeof s_rumble);
        memset(s_motor_lo, 0, sizeof s_motor_lo); memset(s_motor_hi, 0, sizeof s_motor_hi);
        plug(0); plug(other);
        poll();
        assert(shows(0) == 0);
        ap->motor[CELL_PAD_ACTUATOR_PARAM_SMALL] = 0;
        ap->motor[CELL_PAD_ACTUATOR_PARAM_LARGE] = 200;
        assert(cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)0x100) == CELL_OK);
        assert(s_motor_lo[0] == 200 * 257 && s_motor_lo[other] == 0);
        s_gp[other].wButtons = XINPUT_GAMEPAD_A;
        poll();
        assert(shows(0) == other && shows(other) == 0);
        assert(s_motor_lo[0] == 0 && s_motor_hi[0] == 0);           /* the old pad stopped */
        assert(s_motor_lo[other] == 200 * 257);                     /* the new one rumbles */
        ap->motor[CELL_PAD_ACTUATOR_PARAM_LARGE] = 0;
        assert(cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)0x100) == CELL_OK);
        assert(s_motor_lo[other] == 0 && s_motor_lo[0] == 0);       /* the stop reaches it */
        s_gp[other].wButtons = 0;
        /* no needless sends while nothing moves */
        const int calls = s_rumble_calls;
        poll(); poll();
        assert(s_rumble_calls == calls);
    }

    /* PAD_PORT0_FOLLOW=0: slot = port, as before the fix. */
    reset(0);
    plug(1);
    poll();
    assert(shows(0) == -1 && shows(1) == 1);
    s_rumble_calls = 0;
    s_rumble[1].lo = s_rumble[1].hi = 0;
    ap->motor[CELL_PAD_ACTUATOR_PARAM_SMALL] = 1;
    assert(cellPadSetActDirect(1, (CellPadActParam*)(uintptr_t)0x100) == CELL_OK);
    assert(s_rumble_calls == 1 && s_rumble_slot == 1);
    _putenv("PAD_PORT0_FOLLOW=");
}

int main(void)
{
    test_pure();
    test_poll();
    printf("test_pad_xi_route: ok\n");
    return 0;
}
