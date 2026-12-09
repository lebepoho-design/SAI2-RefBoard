// View rotation is SAI's own again (0.5.2): the view turns around the middle of the window, at any
// zoom and wherever it was panned to, and the plugin never moves the view back. Runs the real install
// path of src/viewhook.cpp and the real Board / flat_view / hit / eyedropper / raster code that
// interaction_test.cpp pulls in (board.cpp, input.cpp, refmenu.cpp, plus src/refgeom.cpp).
// Simulated, as in interaction_test: SAI's view numbers (host_view), here also SAI's set_rotation
// (turns around the window's middle and leaves the view's center alone, as measured for 0.4.3) and
// SAI's inner pan, reachable the way viewhook.cpp of 0.4.5-0.5.1 found it, so that code would hook.
// Build and run on Windows, no desktop needed (same sources as interaction_test):
//   zig c++ -std=c++17 -target x86_64-windows-gnu -O1 -w -ffunction-sections -fdata-sections -Isrc tools\unit\rotation_test.cpp
//       src\refgeom.cpp src\preferences.cpp -o build\rotation_test.exe -luser32 -lgdi32
//   build\rotation_test.exe <empty scratch folder>     (writes nothing; LOCALAPPDATA as for interaction_test)
#define REFBOARD_REAL_VIEWHOOK
#define main interaction_suite_main
#include "interaction_test.cpp"
#undef main
#include "../../src/viewhook.cpp"
#include <cstdint>
#include <map>
#include <vector>

// A pretend sai2.exe, in this image so a rel32 call from it reaches our code: pan_view carries the
// inner call 0.4.5 looked for, set_rotation and hand_drag are just addresses.
static unsigned char unit_exe[0x400];
static sai::Host unit_host;
static std::map<uintptr_t, void*> unit_hooks;  // rva -> the plugin's detour put there
static unsigned char unit_view[0x800];         // SAI's view object: only the window handle (+0x48) is read from it
static int unit_moves;                         // calls of SAI's inner pan

// SAI's set_rotation: matrix zoom * S * R(angle) (S flips the screen's x when mirrored), center kept,
// so the document point in the window's middle stays there.
static char unit_set_rotation(uintptr_t, int degrees) {
    const double z = sai::view_zoom(host_view);
    const bool mirrored = host_view.m[0] * host_view.m[3] - host_view.m[1] * host_view.m[2] < 0;
    const double a = degrees * acos(-1) / 180, c = cos(a) * z, s = sin(a) * z;
    host_view.m[0] = mirrored ? -c : c; host_view.m[1] = s;
    host_view.m[2] = mirrored ? s : -s; host_view.m[3] = c;
    return 1;
}

// SAI's inner pan: the picture moves (dx, dy) client pixels; only the numbers change.
static void unit_move_only(uintptr_t, int dx, int dy) {
    ++unit_moves;
    const double* m = host_view.m;
    const double det = m[0] * m[3] - m[1] * m[2];
    const double ddx = (m[3] * dx - m[2] * dy) / det, ddy = (-m[1] * dx + m[0] * dy) / det;
    host_view.center[0] -= ddx;
    host_view.center[1] -= ddy;
}

static void unit_hand(uintptr_t) {}

namespace sai {
uintptr_t base;
const Host* host;
void* inline_hook(uintptr_t rva, const unsigned char*, size_t, void* hook) {
    unit_hooks[rva] = hook;
    if (rva == unit_host.set_rotation) return reinterpret_cast<void*>(&unit_set_rotation);
    if (rva == unit_host.hand_drag) return reinterpret_cast<void*>(&unit_hand);
    return nullptr;
}
}  // namespace sai

// SAI turning the view (rotate tool, menu, keys): through whatever is at set_rotation's entry now.
static void unit_turn(int degrees) {
    using Turn = char (*)(uintptr_t, int);
    const auto it = unit_hooks.find(unit_host.set_rotation);
    const Turn entry = it != unit_hooks.end() ? reinterpret_cast<Turn>(it->second) : &unit_set_rotation;
    entry(uintptr_t(unit_view) + 0x350, degrees);
}

// 2000 x 1400 window, canvas 1600 x 1000.
static sai::View unit_view_at(double zoom, double cx, double cy, bool mirrored) {
    sai::View v{{mirrored ? -zoom : zoom, 0, 0, zoom}, {cx, cy}, {1000, 700}, 1600, 1000};
    return v;
}

// 80 x 40, left half red, right half green; on the doc point (x, y), or client point when pinned.
static RefImage* unit_ref(Board& b, double x, double y, bool pinned) {
    auto r = std::make_unique<RefImage>();
    r->id = next_ref_id(); r->w = 80; r->h = 40;
    Level px; px.w = 80; px.h = 40; px.bits = std::make_unique<uint32_t[]>(80 * 40);
    r->argb.resize(80 * 40);
    for (int yy = 0; yy < 40; ++yy)
        for (int xx = 0; xx < 80; ++xx) px.bits[yy * 80 + xx] = r->argb[yy * 80 + xx] = xx < 40 ? 0xffff0000 : 0xff00ff00;
    r->levels.push_back(std::move(px));
    r->fixed_size = pinned;
    r->set_center(x, y);
    RefImage* out = r.get();
    b.refs.push_back(std::move(r));
    return out;
}

static bool same_view(const sai::View& a, const sai::View& b) {
    for (int i = 0; i < 4; ++i) if (a.m[i] != b.m[i]) return false;
    return a.center[0] == b.center[0] && a.center[1] == b.center[1];
}

int main(int, char**) {
    unit_host.name = "unit";
    unit_host.hand_drag = 0x10; unit_host.pan_view = 0x100; unit_host.set_rotation = 0x200;
    unit_host.press_x = 0x300; unit_host.press_y = 0x304;
    sai::base = uintptr_t(unit_exe);
    sai::host = &unit_host;
    unsigned char* pan = unit_exe + unit_host.pan_view;
    memcpy(pan + 0x1b, "\x48\x8b\xd9\x48\x81\xc1\x50\x03\x00\x00\xe8", 11);
    const intptr_t rel = reinterpret_cast<intptr_t>(&unit_move_only) - reinterpret_cast<intptr_t>(pan + 0x2a);
    check("fixture: SAI's inner pan reachable from the pretend exe", rel == intptr_t(int32_t(rel)));
    const int32_t rel32 = int32_t(rel);
    memcpy(pan + 0x26, &rel32, 4);

    HWND window = CreateWindowExW(0, L"STATIC", L"SAI2 rotation unit hidden", WS_POPUP, 0, 0, 2000, 1400, nullptr, nullptr, nullptr, nullptr);
    memcpy(unit_view + 0x48, &window, sizeof window);
    auto owned = std::make_unique<Board>(window, uintptr_t(unit_view), std::make_shared<DocRefs>());
    Board& b = *owned;
    boards[window] = std::move(owned);

    install_view_hooks();
    check("hand tool hook stays (panning past the scroll bars)", unit_hooks.count(unit_host.hand_drag) == 1);
    check("SAI's set_rotation is not hooked", unit_hooks.count(unit_host.set_rotation) == 0);

    struct Case { const char* name; double zoom, cx, cy; bool mirrored; };
    const Case cases[] = {
        {"200%, panned, canvas middle on screen", 2, 700, 450, false},
        {"400%, panned, canvas middle on screen", 4, 760, 480, false},
        {"400%, zoomed in on a corner, canvas middle off screen", 4, 300, 200, false},
        {"200% mirrored, canvas middle on screen", 2, 760, 480, true},
        {"400% mirrored, canvas middle on screen", 4, 780, 490, true},
    };
    const int angles[] = {30, -45, 90, -135, 0};
    std::vector<uint32_t> pixels(size_t(2000) * 1400);
    std::vector<int> lo(1400), hi(1400);
    for (const Case& k : cases) {
        // 0.5.1's hook kept one pivot for all turns within a second: let each case start its own, so
        // against 0.5.1 exactly the cases with the canvas's middle on screen fail.
        Sleep(1100);
        // Start unmirrored, then mirror if asked: the layer starts on SAI's center either way.
        sai::View v;
        host_view = unit_view_at(k.zoom, k.cx, k.cy, false);
        b.ref_view(&v);
        host_view = unit_view_at(k.zoom, k.cx, k.cy, k.mirrored);
        b.ref_view(&v);
        b.refs.clear();
        RefImage* follows = unit_ref(b, 800, 500, false);     // on the canvas's middle
        RefImage* pinned = unit_ref(b, 300, 200, true);       // fixed to the window
        RefImage* middle = unit_ref(b, k.cx, k.cy, false);    // on the document point in the window's middle; topmost
        const sai::View start = host_view;
        const RefFrame follows0 = follows->frame(v), pinned0 = pinned->frame(v), middle0 = middle->frame(v);
        double off_x, off_y;  // mirrored: the layer's canvas middle against SAI's, on screen
        { double hx, hy, lx, ly; sai::to_client_d(host_view, 800, 500, &hx, &hy); sai::to_client_d(v, 800, 500, &lx, &ly); off_x = lx - hx; off_y = ly - hy; }
        bool pivot = true, kept = true, no_pan = true, layer = true, canvas_ref = true, middle_ref = true, mirror = true, pin = true;
        bool hit = true, pick = true, raster = true;
        for (int angle : angles) {
            const sai::View before = host_view;
            double mx, my;
            sai::to_doc(before, before.half[0], before.half[1], &mx, &my);  // what is in the window's middle
            unit_moves = 0;
            unit_turn(angle);
            double px, py;
            sai::to_client_d(host_view, mx, my, &px, &py);
            pivot &= close_to(px, 1000) && close_to(py, 700);
            kept &= host_view.center[0] == before.center[0] && host_view.center[1] == before.center[1];
            no_pan &= unit_moves == 0;
            b.ref_view(&v);
            if (!k.mirrored) {
                layer &= same_view(v, host_view);  // non-fixed refs: SAI's real view, nothing else
                double ex, ey;
                sai::to_client_d(host_view, 800, 500, &ex, &ey);
                const RefFrame f = follows->frame(v);
                canvas_ref &= close_to(f.cx, ex) && close_to(f.cy, ey) && close_to(f.ax, host_view.m[0] * 80) && close_to(f.ay, host_view.m[1] * 80) &&
                              close_to(f.bx, host_view.m[2] * 40) && close_to(f.by, host_view.m[3] * 40);
                const RefFrame g = middle->frame(v);
                middle_ref &= close_to(g.cx, 1000) && close_to(g.cy, 700);
            } else {
                // 0.5.1's mirror rules, unchanged: refs not flipped, turned by SAI's angle, and a fixed
                // screen offset between their canvas middle and SAI's.
                double hx, hy, lx, ly;
                sai::to_client_d(host_view, 800, 500, &hx, &hy);
                sai::to_client_d(v, 800, 500, &lx, &ly);
                mirror &= close_to(v.m[0], -host_view.m[0]) && close_to(v.m[1], host_view.m[1]) && close_to(v.m[2], -host_view.m[2]) &&
                          close_to(v.m[3], host_view.m[3]) && close_to(lx - hx, off_x) && close_to(ly - hy, off_y);
            }
            pin &= equal(pinned->frame(v), pinned0);
            // A red pixel of the middle ref, at the middle of a screen pixel where the raster samples.
            const RefFrame f = middle->frame(v);
            const int ix = int(std::floor(f.cx - 0.25 * f.ax)), iy = int(std::floor(f.cy - 0.25 * f.ay));
            const double qx = ix + 0.5, qy = iy + 0.5;
            hit &= b.hit(v, qx, qy) == middle;
            double dx, dy;
            sai::to_doc(v, qx, qy, &dx, &dy);
            uint32_t color = 0;
            pick &= b.pick_doc(v, dx, dy, &color) && color == 0xffff0000;
            Raster r{};
            if (ix < 0 || iy < 0 || ix >= 2000 || iy >= 1400 || !raster_for(*middle, middle->levels[0], v, &r)) {
                raster = false;
            } else {
                std::fill(lo.begin(), lo.end(), 2000);
                std::fill(hi.begin(), hi.end(), 0);
                pixels[size_t(iy) * 2000 + ix] = 0;
                r.box = {ix, iy, ix + 1, iy + 1};
                raster_rows(r, pixels.data(), 2000, r.box, iy, iy + 1, true, lo.data(), hi.data());
                raster &= pixels[size_t(iy) * 2000 + ix] == 0xffff0000;
            }
        }
        const bool home = same_view(host_view, start) && equal(follows->frame(v), follows0) && equal(pinned->frame(v), pinned0) && equal(middle->frame(v), middle0);
        char what[200];
        auto say = [&](const char* claim, bool ok) { snprintf(what, sizeof what, "%s: %s", k.name, claim); check(what, ok); };
        say("SAI turns around the window's middle (+30 -45 +90 -135 0)", pivot);
        say("the view's center is not moved back by the plugin", kept);
        say("the plugin never pans the view while it turns", no_pan);
        if (!k.mirrored) {
            say("non-fixed refs use SAI's real view", layer);
            say("a ref on the canvas's middle turns with the canvas", canvas_ref);
            say("a ref in the window's middle stays in the middle", middle_ref);
        } else {
            say("mirrored: refs unflipped, turned, fixed offset to the canvas as in 0.5.1", mirror);
        }
        say("a ref fixed to the window does not move", pin);
        say("hit test finds the ref where it is drawn", hit);
        say("eyedropper picks the drawn pixel", pick);
        say("raster draws that same pixel", raster);
        say("back at 0: view and every ref exactly as before", home);
        if (k.mirrored) {
            host_view = unit_view_at(k.zoom, k.cx, k.cy, false);
            b.ref_view(&v);
            say("unmirrored again: the layer is SAI's view, the middle ref in the middle", same_view(v, host_view) && close_to(middle->frame(v).cx, 1000) && close_to(middle->frame(v).cy, 700));
        }
    }
    boards.clear();
    DestroyWindow(window);
    printf("failures=%d\n", failures);
    return failures ? 1 : 0;
}
