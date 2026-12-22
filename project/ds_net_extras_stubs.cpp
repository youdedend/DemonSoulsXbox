/* Offline fallbacks for optional PC patch hooks in externally supplied lifts.
 * They must preserve the original hook contracts when co-op/boss rush is off. */
extern "C" {
void br_lua_line(const char*) {}
#ifdef PS3RECOMP_UWP
/* UWP has no boss rush, but the per-step hook still reaches the mod menu (DES_MODMENU; zero work when off). */
void dsmod_step_here(void);
void br_step(void) { dsmod_step_here(); }
#else
void br_step(void) {}
#endif
int br_take_souls(void) { return 0; }
void br_souls_done(int) {}
void br_mark(int) {}
int br_on(void) { return 0; }
int coop_mode(void) { return 0; }
int coop_poll(void) { return 0; }
void coop_export(const unsigned char*, unsigned, unsigned, unsigned) {}
unsigned coop_import(unsigned char*, unsigned) { return 0; }
void coop_join_result(int) {}
void coop_host_pos(int, const float*) {}
void coop_guest_blk(int) {}
unsigned coop_pad_inject(void) { return ~0u; }
int coop_souls_fix(int) { return -1; }
int coop_guest_host_pos(int*, float*) { return 0; }
double coop_lua_query(const char*) { return 0; }
void coop_logged_in_from(unsigned) {}
void coop_my_name(const unsigned short*) {}
int coop_name_map(const unsigned short*, unsigned short*) { return 0; }
}
