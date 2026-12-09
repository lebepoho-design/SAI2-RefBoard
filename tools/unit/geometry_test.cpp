// Checks of the ref geometry and DIB parsing that need no SAI. Runs the product code in src/refgeom.cpp.
// Build and run on Windows, no desktop needed:
//   zig c++ -std=c++17 -target x86_64-windows-gnu -O1 -w -Isrc tools\unit\geometry_test.cpp src\refgeom.cpp -o build\geometry_test.exe -lgdi32 -luser32
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include "board.h"

RefImage::~RefImage() {}

static int failed = 0;
static void same(const char* what, double got, double want) {
    if (!(fabs(got - want) <= 1e-6)) { printf("FAIL %s: %.6f, expected %.6f\n", what, got, want); ++failed; }  // NaN fails too
    else printf("PASS %s\n", what);
}
static void yes(const char* what, bool ok) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failed += !ok;
}

static std::vector<uint8_t> dib(int size, int w, int h, int bits, unsigned comp, std::vector<uint32_t> extra, std::vector<uint8_t> pixels) {
    BITMAPINFOHEADER b{};
    b.biSize = 40; b.biWidth = w; b.biHeight = h; b.biPlanes = 1; b.biBitCount = WORD(bits); b.biCompression = comp;
    b.biSize = size;
    std::vector<uint8_t> out;
    out.resize(size_t(size));
    memcpy(out.data(), &b, 40);
    if (size > 40) memcpy(out.data() + 40, extra.data(), std::min<size_t>(extra.size() * 4, size - 40));
    else out.insert(out.end(), reinterpret_cast<uint8_t*>(extra.data()), reinterpret_cast<uint8_t*>(extra.data() + extra.size()));
    out.insert(out.end(), pixels.begin(), pixels.end());
    return out;
}

static sai::View view(double zoom, double deg, bool mirror) {
    const double c = cos(deg * 3.14159265358979323846 / 180) * zoom, s = sin(deg * 3.14159265358979323846 / 180) * zoom;
    sai::View v{};
    v.m[0] = mirror ? -c : c; v.m[1] = s; v.m[2] = mirror ? s : -s; v.m[3] = c;
    v.center[0] = 800; v.center[1] = 500;
    v.half[0] = 1000; v.half[1] = 700;
    v.doc_w = 1600; v.doc_h = 1000;
    return v;
}

int main() {
    RefImage r;
    r.w = 600; r.h = 400; r.x = -700; r.y = 100; r.scale = 1;

    // The product receives a mirror-free reference view; nonfixed axes follow its turn.
    for (double deg : {0.0, 33.0, 90.0, 200.0})
        for (bool mirror : {false, true}) {
            double flat[2]{};bool turned;
            const sai::View v = flat_view(view(2, deg, mirror), nullptr, flat, &turned);
            const RefFrame f = r.frame(v);
            same("view rotates the width axis x", f.ax, 1200 * cos(deg * acos(-1) / 180));
            same("view rotates the width axis y", f.ay, 1200 * sin(deg * acos(-1) / 180));
            same("view rotates the height axis y", f.by, 800 * cos(deg * acos(-1) / 180));
            same("view rotates the height axis x", f.bx, -800 * sin(deg * acos(-1) / 180));
            double cx, cy, dx, dy;
            sai::to_client_d(v, r.center_x(), r.center_y(), &cx, &cy);
            sai::to_doc(v, f.cx, f.cy, &dx, &dy);
            same("center on the doc point x", dx, r.center_x());
            same("center on the doc point y", dy, r.center_y());
        }

    // Local <-> image, with flips and crop
    const sai::View v = view(1, 0, false);
    double s, t, iu, iv;
    r.crop[0] = 100; r.crop[1] = 50; r.crop[2] = 500; r.crop[3] = 350;
    r.x = 0; r.y = 0;
    same("crop width", r.box_w(), 400);
    r.image_at(-0.5, -0.5, &iu, &iv);
    same("crop corner u", iu, 100);
    same("crop corner v", iv, 50);
    r.flip_h = true;
    r.image_at(-0.5, -0.5, &iu, &iv);
    same("flipped corner u", iu, 500);
    r.local_of(iu, iv, &s, &t);
    same("local_of inverts image_at s", s, -0.5);
    same("local_of inverts image_at t", t, -0.5);
    r.flip_h = false;

    // Rotation: box and hit
    r.crop[0] = r.crop[1] = r.crop[2] = r.crop[3] = 0;
    r.x = 0; r.y = 0;
    r.set_rot(90);
    same("90 degrees: box width is the height", r.right() - r.left(), 400);
    same("90 degrees: box height is the width", r.bottom() - r.top(), 600);
    r.set_rot(45);
    same("45 degrees box", r.right() - r.left(), (600 + 400) * sqrt(0.5));
    same("center unmoved", r.center_x(), 300);
    r.set_rot(90);
    RefFrame f = r.frame(v);
    RefImage::local_at(f, f.cx + 150, f.cy, &s, &t);
    same("90 degrees clockwise: screen right is local up", t, -0.375);
    same("90 degrees: screen right is not local across", s, 0);

    // The real set_rot: exact at right angles, wraps, keeps negative angles in range
    RefImage q;
    q.w = 600; q.h = 400;
    q.set_rot(450);
    same("set_rot wraps", q.rot, 90);
    same("right angle is exact: sin", q.sin_r, 1);
    same("right angle is exact: cos", q.cos_r, 0);
    q.set_rot(-90);
    same("negative angle", q.rot, 270);
    same("270 degrees exact", q.sin_r, -1);
    yes("90 degrees has no rounding error", (q.set_rot(90), q.cos_r == 0));
    q.set_rot(0);

    // The real set_crop: the pixels stay where they are on screen, also on a rotated, mirrored view
    for (double deg : {0.0, 33.0, 90.0}) for (bool mirror : {false, true}) for (double rot : {0.0, 30.0}) {
        const sai::View vv = view(1.5, deg, mirror);
        RefImage c;
        c.w = 600; c.h = 400; c.x = 100; c.y = 50; c.scale = 1.25;
        c.set_rot(rot);
        c.flip_h = rot != 0;
        double u, t2;
        const RefFrame before = c.frame(vv);
        c.local_of(450, 300, &u, &t2);
        const double px = before.cx + u * before.ax + t2 * before.bx, py = before.cy + u * before.ay + t2 * before.by;
        c.set_crop(300, 200, 600, 400, vv);
        const RefFrame after = c.frame(vv);
        c.local_of(450, 300, &u, &t2);
        same("crop keeps the pixel x", after.cx + u * after.ax + t2 * after.bx, px);
        same("crop keeps the pixel y", after.cy + u * after.ay + t2 * after.by, py);
        c.set_crop(0, 0, 600, 400, vv);
        yes("full crop is stored as none", !c.cropped());
    }

    // Picking takes image coordinates and never reads outside
    RefImage pk;
    pk.w = 2; pk.h = 2;
    pk.argb = {0xff112233, 0x00445566, 0x80778899, 0xffaabbcc};
    uint32_t got = 0;
    yes("pick opaque", pk.pick(0.5, 0.5, &got) && got == 0xff112233);
    yes("pick transparent finds nothing", !pk.pick(1.5, 0.5, &got));
    yes("pick half transparent gives the color", pk.pick(0.5, 1.5, &got) && got == 0xff778899);
    yes("pick left of the image", !pk.pick(-0.1, 0.5, &got));
    yes("pick past the image", !pk.pick(2.0, 0.5, &got));

    // Coordinates far off the window never overflow a LONG
    yes("huge coordinate saturates", sai::client_int(3e9) == 1000000000 && sai::client_int(-3e9) == -1000000000);
    yes("NaN coordinate stays finite", sai::client_int(std::nan("")) == -1000000000);
    yes("normal coordinate rounds", sai::client_int(10.4) == 10 && sai::client_int(10.6) == 11 && sai::client_int(-10.6) == -11);

    // F6: hit testing with coordinates no LONG can hold
    { const RefFrame distant{2.56e9, 500, 16000, 0, 0, 8000};
      yes("far ref is not hit", handle_hit(distant, 100, 100, 9) == 0);
      const RefFrame near_edge{1000, 500, 400, 0, 0, 200};
      yes("corner hit", handle_hit(near_edge, 800, 400, 9) == 1);
      yes("edge hit", handle_hit(near_edge, 1000, 400, 9) == 5);
      yes("right edge hit", handle_hit(near_edge, 1200, 500, 9) == 6);
      yes("inside hits nothing", handle_hit(near_edge, 1000, 500, 9) == 0);
      const RefFrame big{1.5e9, 500, 3e9, 0, 0, 3e9};  // reaches back over the window from far away
      yes("edge of a huge ref still computes", handle_hit(big, 0, 500, 9) == 8);
      const RefFrame turned{1000, 500, 0, 400, -200, 0};
      yes("rotated corner hit", handle_hit(turned, 1100, 300, 9) == 1); }

    // The refs' flat layer under a rotated or mirrored view
    { sai::View v{};
      v.doc_w = 1600; v.doc_h = 1000; v.half[0] = 500; v.half[1] = 400;
      v.m[0] = v.m[3] = 2; v.center[0] = 300; v.center[1] = 200;
      double flat[2] = {};
      bool turned = true;
      sai::View f = flat_view(v, nullptr, flat, &turned);
      yes("unturned: the view itself", !turned && f.m[0] == 2 && f.center[0] == 300 && f.center[1] == 200);
      sai::View r = v;
      const double c = std::cos(0.5), s = std::sin(0.5);
      r.m[0] = 2 * c; r.m[1] = 2 * s; r.m[2] = -2 * s; r.m[3] = 2 * c;
      sai::View fr = flat_view(r, &v, flat, &turned);
      yes("rotation retained", turned && fr.m[0] == r.m[0] && fr.m[1] == r.m[1] && fr.center[0] == 300 && fr.center[1] == 200);
      // A turn around another point retains the actual host center
      sai::View around = r;
      const double c2 = std::cos(0.7), s2 = std::sin(0.7);
      around.m[0] = 2 * c2; around.m[1] = 2 * s2; around.m[2] = -2 * s2; around.m[3] = 2 * c2;
      around.center[0] += 90; around.center[1] += 40;
      sai::View fa = flat_view(around, &r, flat, &turned);
      yes("turning around another point: center follows", turned && fa.center[0] == around.center[0] && fa.center[1] == around.center[1]);
      fr = flat_view(r, &around, flat, &turned);
      // Pan while rotated: canvas and layer go the same way on screen
      double x0, y0, x1, y1, fx0, fy0, fx1, fy1;
      sai::to_client_d(r, 100, 100, &x0, &y0);
      sai::to_client_d(fr, 700, 50, &fx0, &fy0);
      sai::View r2 = r;
      r2.center[0] += 30; r2.center[1] -= 12;
      sai::View fr2 = flat_view(r2, &r, flat, &turned);
      sai::to_client_d(r2, 100, 100, &x1, &y1);
      sai::to_client_d(fr2, 700, 50, &fx1, &fy1);
      yes("pan while rotated: same way as the canvas", std::abs((x1 - x0) - (fx1 - fx0)) < 1e-6 && std::abs((y1 - y0) - (fy1 - fy0)) < 1e-6);
      // Zoom around a window point while rotated: that point stays for the layer too
      const double px = 650, py = 300;
      double dx, dy, lx, ly;
      sai::to_doc(r2, px, py, &dx, &dy);
      sai::to_doc(fr2, px, py, &lx, &ly);
      sai::View r3 = r2;
      for (double& m : r3.m) m *= 1.5;
      double ax, ay;
      sai::to_client_d(r3, dx, dy, &ax, &ay);
      const double ex = px - ax, ey = py - ay;  // pan that puts the point back
      r3.center[0] -= (r3.m[3] * ex - r3.m[2] * ey) / (r3.m[0] * r3.m[3] - r3.m[1] * r3.m[2]);
      r3.center[1] -= (-r3.m[1] * ex + r3.m[0] * ey) / (r3.m[0] * r3.m[3] - r3.m[1] * r3.m[2]);
      sai::View fr3 = flat_view(r3, &r2, flat, &turned);
      double qx, qy;
      sai::to_client_d(fr3, lx, ly, &qx, &qy);
      yes("zoom while rotated: the layer keeps the same point", std::abs(qx - px) < 1e-6 && std::abs(qy - py) < 1e-6);
      sai::View back = v;
      back.center[0] = 310;
      sai::View fb = flat_view(back, &r3, flat, &turned);
      yes("back at 0: the view itself again", !turned && fb.center[0] == 310 && fb.center[1] == 200);
      sai::View mir = back;
      mir.m[0] = -2;
      sai::View fm = flat_view(mir, &back, flat, &turned);
      yes("mirrored counts as turned, not flipped", turned && fm.m[0] == 2 && fm.center[0] == 310); }

    // Snapped flush to the border, then a hair over by rounding: still beside the canvas, not on it
    { RefImage r;
      r.w = 600; r.h = 400; r.scale = 1;
      sai::View v{};
      v.doc_w = 1600; v.doc_h = 1000;
      r.x = 1600 - 1e-12; r.y = 100;
      yes("flush right, a hair over: not on the canvas", !r.overlaps_canvas(v));
      r.x = -600 + 1e-12;
      yes("flush left, a hair over: not on the canvas", !r.overlaps_canvas(v));
      r.x = 1599;
      yes("one pixel over: on the canvas", r.overlaps_canvas(v)); }

    // A pinned ref keeps its size and place on screen whatever the view does
    { RefImage r;
      r.w = 600; r.h = 400; r.scale = 0.5;
      r.set_center(1000, 700);
      sai::View a{}, c{};
      a.doc_w = c.doc_w = 1600; a.doc_h = c.doc_h = 1000;
      a.half[0] = c.half[0] = 500; a.half[1] = c.half[1] = 400;
      a.center[0] = 800; a.center[1] = 500; c.center[0] = 300; c.center[1] = 900;
      a.m[0] = a.m[3] = 2; c.m[0] = c.m[3] = 0.25;
      const RefFrame before = r.frame(a);
      r.set_fixed_size(true, a);
      const RefFrame on = r.frame(a), moved = r.frame(c);
      yes("pinning keeps the size and place on screen", std::abs(on.ax - before.ax) < 1e-9 && std::abs(on.cx - before.cx) < 1e-9 && std::abs(on.cy - before.cy) < 1e-9);
      yes("pinned: same size and place after pan and zoom", std::abs(moved.ax - on.ax) < 1e-9 && std::abs(moved.cx - on.cx) < 1e-9 && std::abs(moved.cy - on.cy) < 1e-9);
      double px, py;
      r.place_of(c, 123, 456, &px, &py);
      yes("pinned: placed in client pixels", px == 123 && py == 456);
      r.set_fixed_size(false, c);
      const RefFrame off = r.frame(c);
      yes("releasing keeps what is on screen now", std::abs(off.ax - moved.ax) < 1e-9 && std::abs(off.cx - moved.cx) < 1e-9 && std::abs(off.cy - moved.cy) < 1e-9); }

    // Crop frame: sides pulled in, corners, limits
    { double c[4] = {0, 0, 600, 400};
      crop_edge(c, 6, 450.4, 999, 600, 400);
      yes("right edge moves only the right side", c[0] == 0 && c[1] == 0 && c[2] == 450 && c[3] == 400);
      crop_edge(c, 1, 100, 50, 600, 400);
      yes("corner moves two sides", c[0] == 100 && c[1] == 50 && c[2] == 450 && c[3] == 400);
      crop_edge(c, 8, 9000, 0, 600, 400);
      yes("left stops short of right", c[0] == 450 - CROP_MIN);
      crop_edge(c, 8, -50, 0, 600, 400);
      yes("left stops at the image", c[0] == 0);
      crop_edge(c, 7, 0, -50, 600, 400);
      yes("bottom stops short of top", c[3] == 50 + CROP_MIN);
      crop_edge(c, 3, 9000, 9000, 600, 400);
      yes("corner stops at the image", c[2] == 600 && c[3] == 400);
      double tiny[4] = {0, 0, 5, 5};
      crop_edge(tiny, 3, 0, 0, 5, 5);
      yes("image under the minimum stays whole", tiny[2] == 5 && tiny[3] == 5);
      const double from[4] = {100, 50, 300, 250};
      double m[4];
      crop_shift(m, from, 40.2, -10, 600, 400);
      yes("frame moves whole", m[0] == 140 && m[1] == 40 && m[2] == 340 && m[3] == 240);
      crop_shift(m, from, 9000, -9000, 600, 400);
      yes("frame stays on the image, size kept", m[0] == 400 && m[1] == 0 && m[2] == 600 && m[3] == 200); }

    // R2: a part of the window is not a frame of it
    yes("whole view", covers_view({0, 0, 3211, 1881}, 3211, 1881));
    yes("one column short is not", !covers_view({0, 0, 999, 800}, 1000, 800));
    yes("64 short both ways is not", !covers_view({0, 0, 936, 736}, 1000, 800));
    yes("a 256 block in a small view is not", !covers_view({0, 0, 256, 256}, 300, 300));
    yes("left top block is not", !covers_view({0, 0, 256, 256}, 3233, 1903));
    yes("large block short of the window is not", !covers_view({0, 0, 2000, 1881}, 3211, 1881));
    yes("block not at the origin is not", !covers_view({100, 0, 3233, 1903}, 3233, 1903));

    // The two scroll bar strips must not add up to the whole window
    { RectSet d;
      d.add({3211, 0, 3233, 1881});
      d.add({0, 1881, 3211, 1903});
      yes("strips stay two", d.list.size() == 2);
      yes("the view's middle is clean", !d.hits({1000, 500, 1400, 800}));
      yes("a strip is not", d.hits({3200, 500, 3220, 600}));
      d.add({3211, 0, 3233, 1881});
      yes("same area twice counts once", d.list.size() == 2);
      d.remove({0, 0, 3233, 1903});
      yes("covered by a compose: gone", d.list.empty());
      d.add({0, 0, 100, 100});
      d.remove({0, 0, 50, 100});
      yes("partly covered: the rest stays", d.list.size() == 1 && d.list[0].left == 50);
      for (int i = 0; i < 30; ++i) d.add({i * 20, 500, i * 20 + 5, 505});
      yes("many rectangles stay few, all still covered", d.list.size() <= 9 && d.hits({0, 500, 2, 502}) && d.hits({581, 501, 583, 503})); }

    // Clipboard DIBs
    int w, h;
    std::vector<uint32_t> px;
    yes("24 bit bottom-up", parse_dib(dib(40, 1, 2, 24, BI_RGB, {}, {1, 2, 3, 0, 4, 5, 6, 0}), &w, &h, &px) && w == 1 && h == 2 && px[0] == 0xff060504 && px[1] == 0xff030201);
    yes("32 bit zero alpha means opaque", parse_dib(dib(40, 1, 1, 32, BI_RGB, {}, {1, 2, 3, 0}), &w, &h, &px) && px[0] == 0xff030201);
    yes("32 bit top-down keeps alpha", parse_dib(dib(40, 1, -1, 32, BI_RGB, {}, {1, 2, 3, 128}), &w, &h, &px) && px[0] == 0x80030201);
    yes("BITFIELDS channel order", parse_dib(dib(40, 1, 1, 32, BI_BITFIELDS, {0xff, 0xff00, 0xff0000}, {9, 8, 7, 0}), &w, &h, &px) && px[0] == 0xff090807);
    yes("V5 with an alpha mask keeps full transparency", parse_dib(dib(124, 1, 1, 32, BI_BITFIELDS, {0xff0000, 0xff00, 0xff, 0xff000000}, {1, 2, 3, 0}), &w, &h, &px) && px[0] == 0x00030201);
    yes("short file refused", !parse_dib({1, 2, 3}, &w, &h, &px));
    yes("pixels past the end refused", !parse_dib(dib(40, 100, 100, 32, BI_RGB, {}, {1, 2, 3, 4}), &w, &h, &px));
    yes("lowest int height refused", !parse_dib(dib(40, 1, INT_MIN, 32, BI_RGB, {}, {1, 2, 3, 4}), &w, &h, &px));
    yes("huge width refused", !parse_dib(dib(40, INT_MAX, 1, 32, BI_RGB, {}, {1, 2, 3, 4}), &w, &h, &px));
    yes("unknown header refused", !parse_dib(dib(44, 1, 1, 32, BI_RGB, {}, {1, 2, 3, 4}), &w, &h, &px));
    printf(failed ? "%d failed\n" : "all passed\n", failed);
    return failed != 0;
}
