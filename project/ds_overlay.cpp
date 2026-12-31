/* ds_overlay.cpp -- the one image slot arbiter behind ds_overlay.h (see that header).
 *
 * Owners: boss rush timer (DS_OV_BOSSRUSH), mod menu panel (DS_OV_MODMENU), trophy popup (DS_OV_TROPHY, reserved
 * for ds_trophies; the current trophy popup is still ps3recomp's own ps3_overlay_image path, so this slot stays
 * empty for it). Nothing is allocated until an owner posts a picture: with DES_MODMENU unset and boss rush off, the
 * arbiter is never called and its storage stays empty ("lazy ovi_init"). */
#include <atomic>
#include <thread>
#include <vector>
#include <cstddef>
#include "ds_overlay.h"

extern "C" void ps3_overlay_image(const void* rgba, int w, int h, float cx, float bottom, float height);

namespace {
/* A spin lock, not std::mutex (see ds_boss_rush.cpp). */
struct Spin {
    std::atomic_flag f = ATOMIC_FLAG_INIT;
    void lock() { while (f.test_and_set(std::memory_order_acquire)) std::this_thread::yield(); }
    void unlock() { f.clear(std::memory_order_release); }
};
struct Hold {
    Spin& s;
    explicit Hold(Spin& x) : s(x) { s.lock(); }
    ~Hold() { s.unlock(); }
};
struct OvImage { std::vector<unsigned char> px; int w = 0, h = 0; float cx = 0, bottom = 0, height = 0; };
Spin g_ov_mu;
OvImage g_ov[DS_OV_COUNT];
}   // namespace

extern "C" void ds_overlay_image(int owner, const void* rgba, int w, int h, float cx, float bottom, float height)
{
    if (owner < 0 || owner >= DS_OV_COUNT) return;
    Hold l(g_ov_mu);
    OvImage& o = g_ov[owner];
    if (!rgba || w <= 0 || h <= 0) { o.px.clear(); o.w = o.h = 0; }
    else {
        o.px.assign((const unsigned char*)rgba, (const unsigned char*)rgba + (size_t)w * h * 4);
        o.w = w; o.h = h; o.cx = cx; o.bottom = bottom; o.height = height;
    }
    const OvImage& top = !g_ov[DS_OV_TROPHY].px.empty() ? g_ov[DS_OV_TROPHY]
                         : !g_ov[DS_OV_MODMENU].px.empty() ? g_ov[DS_OV_MODMENU] : g_ov[DS_OV_BOSSRUSH];
    if (top.px.empty()) ps3_overlay_image(nullptr, 0, 0, 0, 0, 0);
    else ps3_overlay_image(top.px.data(), top.w, top.h, top.cx, top.bottom, top.height);
}
