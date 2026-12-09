// RefImage's own arithmetic and clipboard pixel parsing: no windows, no SAI state, so the unit
// tests in tools/unit run this very code.
#include <string.h>
#include <algorithm>
#include <cmath>
#include "board.h"

void RefImage::set_rot(double degrees) {
    degrees = std::fmod(degrees, 360.0);
    rot = degrees < 0 ? degrees + 360 : degrees;
    // Exact for right angles, so a turned ref's box stays pixel-identical.
    const long quarter = std::lround(rot / 90);
    if (std::abs(rot - quarter * 90.0) < 1e-9) {
        static const double C[4] = {1, 0, -1, 0}, S[4] = {0, 1, 0, -1};
        cos_r = C[quarter % 4]; sin_r = S[quarter % 4];
    } else {
        cos_r = std::cos(rot * 3.14159265358979323846 / 180);
        sin_r = std::sin(rot * 3.14159265358979323846 / 180);
    }
}

void RefImage::set_crop(int l, int t, int r, int b, const sai::View& v) {
    const RefFrame f = frame(v);
    double iu = (l + r) / 2.0, iv = (t + b) / 2.0, s, u;
    local_of(iu, iv, &s, &u);
    const bool whole = !l && !t && r == w && b == h;
    double cx, cy;
    place_of(v, f.cx + s * f.ax + u * f.bx, f.cy + s * f.ay + u * f.by, &cx, &cy);
    crop[0] = whole ? 0 : l; crop[1] = whole ? 0 : t;
    crop[2] = whole ? 0 : r; crop[3] = whole ? 0 : b;
    set_center(cx, cy);
}

sai::View flat_view(const sai::View& now, const sai::View* seen, double flat[2], bool* turned) {
    const double zoom = sai::view_zoom(now);
    const bool mirrored = now.m[0] * now.m[3] - now.m[1] * now.m[2] < 0;
    *turned = mirrored || std::abs(now.m[1]) + std::abs(now.m[2]) > zoom * 1e-9 || now.m[0] < 0 || now.m[3] < 0;
    sai::View out = now;
    // SAI mirrors the screen's horizontal axis. Remove that reflection, retaining its turn.
    // A mirror toggle keeps the layer still; panning while mirrored keeps the old screen direction.
    if (mirrored) {
        out.m[0] = -out.m[0]; out.m[2] = -out.m[2];
        if (!seen) { flat[0] = now.center[0]; flat[1] = now.center[1]; }
        else if (seen->m[0] * seen->m[3] - seen->m[1] * seen->m[2] < 0) {
            // Keep a zoom-independent screen offset between the reference layer and the
            // host's canvas center. Recover it from the preceding absolute transforms,
            // then reconstruct this frame; integrating center deltas across turns drifts.
            const double previous_zoom = sai::view_zoom(*seen);
            const double px = seen->doc_w / 2.0, py = seen->doc_h / 2.0;
            const double lx = flat[0] - px, ly = flat[1] - py;
            const double hx = seen->center[0] - px, hy = seen->center[1] - py;
            // The previous mirror-free matrix is (-a, b, -c, d).
            const double offset_x = (-seen->m[0] * lx - seen->m[2] * ly - seen->m[0] * hx - seen->m[2] * hy) / previous_zoom;
            const double offset_y = ( seen->m[1] * lx + seen->m[3] * ly - seen->m[1] * hx - seen->m[3] * hy) / previous_zoom;
            const double cx = now.doc_w / 2.0, cy = now.doc_h / 2.0;
            const double dx = now.center[0] - cx, dy = now.center[1] - cy;
            const double sx = (now.m[0] * dx + now.m[2] * dy) / zoom + offset_x;
            const double sy = (now.m[1] * dx + now.m[3] * dy) / zoom + offset_y;
            flat[0] = cx + (out.m[0] * sx + out.m[1] * sy) / zoom;
            flat[1] = cy + (out.m[2] * sx + out.m[3] * sy) / zoom;
        }
    } else {
        flat[0] = now.center[0]; flat[1] = now.center[1];
    }
    out.center[0] = flat[0]; out.center[1] = flat[1];
    return out;
}

RefFrame RefImage::frame_of(const sai::View& v, const double box[4]) const {
    const RefFrame f = frame(v);
    auto at = [&](double iu, double iv, double* x, double* y) {
        double s, t;
        local_of(iu, iv, &s, &t);
        *x = f.cx + s * f.ax + t * f.bx;
        *y = f.cy + s * f.ay + t * f.by;
    };
    double x0, y0, x1, y1, x2, y2;
    at(box[0], box[1], &x0, &y0);
    at(box[2], box[1], &x1, &y1);
    at(box[0], box[3], &x2, &y2);
    return {(x1 + x2) / 2, (y1 + y2) / 2, x1 - x0, y1 - y0, x2 - x0, y2 - y0};
}

void crop_edge(double box[4], int handle, double iu, double iv, int w, int h) {
    const double hu = HANDLE_UV[handle][0], hv = HANDLE_UV[handle][1];
    iu = std::round(iu);
    iv = std::round(iv);
    if (hu == 0) box[0] = std::clamp(iu, 0.0, std::max(0.0, box[2] - CROP_MIN));
    if (hu == 1) box[2] = std::clamp(iu, std::min(double(w), box[0] + CROP_MIN), double(w));
    if (hv == 0) box[1] = std::clamp(iv, 0.0, std::max(0.0, box[3] - CROP_MIN));
    if (hv == 1) box[3] = std::clamp(iv, std::min(double(h), box[1] + CROP_MIN), double(h));
}

void crop_shift(double box[4], const double from[4], double du, double dv, int w, int h) {
    const double bw = from[2] - from[0], bh = from[3] - from[1];
    box[0] = std::clamp(std::round(from[0] + du), 0.0, w - bw);
    box[1] = std::clamp(std::round(from[1] + dv), 0.0, h - bh);
    box[2] = box[0] + bw;
    box[3] = box[1] + bh;
}

bool RefImage::pick(double iu, double iv, uint32_t* out) const {
    const double u = iu / w, v = iv / h;  // 0..1 across the image
    if (u < 0 || v < 0 || u >= 1 || v >= 1) return false;
    uint32_t c = 0;
    if (!argb.empty()) {
        c = argb[size_t(std::clamp(int(v * h), 0, h - 1)) * w + std::clamp(int(u * w), 0, w - 1)];
    } else {
        // Finest level present: full size unless it was dropped to save memory.
        auto it = std::find_if(levels.begin(), levels.end(), [](const Level& l) { return l.bits != nullptr; });
        if (it == levels.end()) return false;
        c = it->bits[size_t(std::clamp(int(v * it->h), 0, it->h - 1)) * it->w + std::clamp(int(u * it->w), 0, it->w - 1)] | 0xff000000u;
    }
    if ((c >> 24) == 0) return false;  // fully transparent: nothing to pick
    *out = c | 0xff000000u;
    return true;
}

const double HANDLE_UV[9][2] = {{0, 0}, {0, 0}, {1, 0}, {1, 1}, {0, 1}, {0.5, 0}, {1, 0.5}, {0.5, 1}, {0, 0.5}};

void handle_pos(const RefFrame& f, int i, double* x, double* y) {
    const double s = HANDLE_UV[i][0] - 0.5, t = HANDLE_UV[i][1] - 0.5;
    *x = f.cx + s * f.ax + t * f.bx;
    *y = f.cy + s * f.ay + t * f.by;
}

static double segment_distance(double px, double py, double ax, double ay, double bx, double by) {
    const double vx = bx - ax, vy = by - ay, wx = px - ax, wy = py - ay;
    const double len = vx * vx + vy * vy;
    const double t = len > 0 ? std::clamp((wx * vx + wy * vy) / len, 0.0, 1.0) : 0;
    return std::hypot(wx - t * vx, wy - t * vy);
}

int handle_hit(const RefFrame& f, double px, double py, double tol) {
    double x[9], y[9];
    for (int i = 1; i <= 8; ++i) handle_pos(f, i, &x[i], &y[i]);
    for (int i = 1; i <= 4; ++i)
        if (std::hypot(px - x[i], py - y[i]) <= tol * 1.5) return i;
    static const int EDGE[4][3] = {{5, 1, 2}, {6, 2, 3}, {7, 3, 4}, {8, 4, 1}};
    for (auto& e : EDGE)
        if (segment_distance(px, py, x[e[1]], y[e[1]], x[e[2]], y[e[2]]) <= tol) return e[0];
    return 0;
}

void RectSet::add(const RECT& r) {
    if (IsRectEmpty(&r)) return;
    RECT both;
    for (const RECT& o : list)
        if (IntersectRect(&both, &o, &r) && EqualRect(&both, &r)) return;  // already in
    list.erase(std::remove_if(list.begin(), list.end(), [&](const RECT& o) { return IntersectRect(&both, &o, &r) && EqualRect(&both, &o); }), list.end());
    list.push_back(r);
    if (list.size() > 8) {
        RECT all = list[0];
        for (const RECT& o : list) UnionRect(&all, &all, &o);
        list = {all};
    }
}

void RectSet::remove(const RECT& r) {
    for (size_t i = 0; i < list.size();) {
        RECT left, both;
        if (IntersectRect(&both, &list[i], &r) && EqualRect(&both, &list[i])) {
            list.erase(list.begin() + i);
            continue;
        }
        if (SubtractRect(&left, &list[i], &r)) list[i] = left;
        ++i;
    }
}

bool RectSet::hits(const RECT& r) const {
    RECT both;
    for (const RECT& o : list)
        if (IntersectRect(&both, &o, &r)) return true;
    return false;
}

bool covers_view(const RECT& area, int w, int h) {
    return area.left <= 0 && area.top <= 0 && area.right >= w && area.bottom >= h;
}

// Channel from a mask, scaled to 8 bits.
static uint32_t channel(uint32_t px, uint32_t mask) {
    if (!mask) return 0;
    int shift = 0;
    while (!((mask >> shift) & 1)) ++shift;
    const uint32_t top = mask >> shift;
    return uint32_t(uint64_t((px & mask) >> shift) * 255 / top);
}

bool parse_dib(const std::vector<uint8_t>& dib, int* w, int* h, std::vector<uint32_t>* px) {
    BITMAPINFOHEADER b;
    if (dib.size() < sizeof b) return false;
    memcpy(&b, dib.data(), sizeof b);
    const bool known = b.biSize == 40 || b.biSize == 52 || b.biSize == 56 || b.biSize == 108 || b.biSize == 124;
    constexpr int MAX_SIDE = 1 << 16;
    constexpr DWORD ALPHA_BITFIELDS = 6;
    if (!known || b.biPlanes != 1 || b.biWidth <= 0 || b.biWidth > MAX_SIDE || b.biHeight == 0 || b.biHeight < -MAX_SIDE || b.biHeight > MAX_SIDE) return false;
    if (b.biBitCount != 24 && b.biBitCount != 32) return false;
    if (b.biCompression != BI_RGB && b.biCompression != BI_BITFIELDS && b.biCompression != ALPHA_BITFIELDS) return false;
    if (b.biCompression != BI_RGB && b.biBitCount != 32) return false;
    if (b.biClrUsed > 256) return false;
    const int rows = std::abs(int(b.biHeight));
    const int bytes_per = b.biBitCount / 8;
    uint32_t mr = 0xff0000, mg = 0xff00, mb = 0xff, ma = b.biBitCount == 32 ? 0xff000000u : 0;
    bool alpha_declared = false;  // otherwise an all-zero alpha byte is just unused
    uint64_t off = b.biSize;
    if (b.biCompression != BI_RGB) {
        const size_t masks = b.biCompression == ALPHA_BITFIELDS ? 16 : 12;
        // Header V2 and later hold the masks; a plain BITMAPINFOHEADER is followed by them.
        if (b.biSize == 40) off += masks;
        if (dib.size() < 40 + masks) return false;
        memcpy(&mr, dib.data() + 40, 4); memcpy(&mg, dib.data() + 44, 4); memcpy(&mb, dib.data() + 48, 4);
        ma = 0;
        if (b.biCompression == ALPHA_BITFIELDS || b.biSize >= 56) memcpy(&ma, dib.data() + 52, 4);
        alpha_declared = ma != 0;
        if (!mr || !mg || !mb) return false;
    }
    off += uint64_t(b.biClrUsed) * 4;
    const uint64_t stride = (uint64_t(b.biWidth) * bytes_per + 3) & ~uint64_t(3);
    if (off > dib.size() || stride * rows > dib.size() - off) return false;
    px->resize(size_t(b.biWidth) * rows);
    bool any_alpha = false;
    for (int y = 0; y < rows; ++y) {
        const uint8_t* src = dib.data() + off + stride * (b.biHeight < 0 ? y : rows - 1 - y);
        for (int x = 0; x < b.biWidth; ++x) {
            uint32_t v = 0;
            memcpy(&v, src + size_t(x) * bytes_per, bytes_per);
            const uint32_t a = ma ? channel(v, ma) : 255;
            any_alpha |= a != 0;
            (*px)[size_t(y) * b.biWidth + x] = (a << 24) | (channel(v, mr) << 16) | (channel(v, mg) << 8) | channel(v, mb);
        }
    }
    if (!any_alpha && !alpha_declared)  // plain CF_DIB usually leaves alpha at 0: treat as opaque
        for (auto& p : *px) p |= 0xff000000u;
    *w = b.biWidth;
    *h = rows;
    return true;
}
