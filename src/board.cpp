#include "board.h"
#include "input.h"
#include "perf.h"
#include "workers.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwchar>
#include <thread>

std::recursive_mutex boards_lock;
std::map<HWND, std::unique_ptr<Board>> boards;
HWND active_canvas;

int next_ref_id() {
    static std::atomic<int> id{0};
    return ++id;
}

bool is_floating_window(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    wchar_t cls[32]{};
    if (!GetClassNameW(hwnd, cls, 32)) return false;
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (!wcscmp(cls, L"sflRootWindow"))
        return !(style & WS_CHILD);
    // Defensive fallback if any floating view hosts an sflChildWindow inside an owned/tool secondary root.
    if (!wcscmp(cls, L"sflChildWindow")) {
        HWND root = GetAncestor(hwnd, GA_ROOT);
        if (root && root != hwnd) {
            if (GetWindow(root, GW_OWNER) != nullptr) return true;
            if (GetWindowLongPtrW(root, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return true;
        }
    }
    return false;
}

// Deepest visible SAI window under a screen point, walking SAI's own window tree from its root,
// so other applications covering SAI and stacked document tabs are resolved correctly.
static HWND sai_window_at(POINT screen) {
    if (boards.empty()) return nullptr;
    // Floating views are top-level windows of their own, outside the main window's tree.
    HWND top = WindowFromPoint(screen);
    if (board_for(top)) return top;
    HWND main_canvas = nullptr;
    for (auto& [hwnd, b] : boards)
        if (!b->floating) { main_canvas = hwnd; break; }
    HWND h = GetAncestor(main_canvas ? main_canvas : boards.begin()->first, GA_ROOT);
    RECT r;
    if (!h || !GetWindowRect(h, &r) || !PtInRect(&r, screen)) return nullptr;
    for (;;) {
        POINT c = screen;
        ScreenToClient(h, &c);
        HWND next = ChildWindowFromPointEx(h, c, CWP_SKIPINVISIBLE | CWP_SKIPDISABLED | CWP_SKIPTRANSPARENT);
        if (!next || next == h) return h;
        h = next;
    }
}

Board* board_at(POINT screen, double* dx, double* dy, bool* outside_canvas) {
    HWND h = sai_window_at(screen);
    Board* b = board_for(h);
    sai::View v;
    if (!b || !b->ref_view(&v)) return nullptr;
    POINT c = screen;
    ScreenToClient(h, &c);
    sai::to_doc(v, c.x, c.y, dx, dy);
    *outside_canvas = !b->on_canvas_at(c.x, c.y) || b->hit(v, c.x, c.y);
    return b;
}

Board* board_for(HWND hwnd) {
    auto it = boards.find(hwnd);
    return it == boards.end() ? nullptr : it->second.get();
}

Board* board_for_doc(uintptr_t doc) {
    Board* fallback = nullptr;
    for (auto& entry : boards) {
        auto& b = entry.second;
        if (doc && sai::view_doc(b->view_obj) == doc) {
            if (!b->floating) return b.get();
            if (!fallback) fallback = b.get();
        }
    }
    return fallback;
}

Board* board_for_pick(uintptr_t doc) {
    double dx, dy;
    bool outside;
    Board* b = board_at(pointer_pos(), &dx, &dy, &outside);
    return b && sai::view_doc(b->view_obj) == doc ? b : board_for_doc(doc);
}

Board::~Board() {
    if (spare_dc) DeleteDC(spare_dc);
    if (spare_bmp) DeleteObject(spare_bmp);
    if (back_dc) DeleteDC(back_dc);
    if (back_bmp) DeleteObject(back_bmp);
    if (cache_dc) DeleteDC(cache_dc);
    if (cache_bmp) DeleteObject(cache_bmp);
    if (clean_dc) DeleteDC(clean_dc);
    if (clean_bmp) DeleteObject(clean_bmp);
}

RefImage* Board::find(int id) {
    for (auto& r : refs)
        if (r->id == id) return r.get();
    return nullptr;
}

const RefImage* Board::find(int id) const {
    for (auto& r : refs)
        if (r->id == id) return r.get();
    return nullptr;
}

RefImage* Board::hit(const sai::View& v, double cx, double cy) {
    for (auto it = refs.rbegin(); it != refs.rend(); ++it) {
        if (!shows(**it)) continue;
        const RefFrame f = (*it)->frame(v);
        double s, t;
        RefImage::local_at(f, cx, cy, &s, &t);
        if (RefImage::inside(s, t)) return it->get();
    }
    return nullptr;
}

RefImage* Board::hit_doc(const sai::View& v, double dx, double dy) {
    double cx, cy;
    sai::to_client_d(v, dx, dy, &cx, &cy);
    return hit(v, cx, cy);
}

bool Board::pick_doc(const sai::View& v, double dx, double dy, uint32_t* argb) {
    double cx, cy;
    sai::to_client_d(v, dx, dy, &cx, &cy);
    RefImage* r = hit(v, cx, cy);
    if (!r) return false;
    double s, t, iu, iv;
    RefImage::local_at(r->frame(v), cx, cy, &s, &t);
    r->image_at(s, t, &iu, &iv);
    return r->pick(iu, iv, argb);
}

void Board::changed() {
    ++version;
    for (auto& [h, b] : boards)
        if (b->doc == doc) InvalidateRect(h, nullptr, FALSE);
}

bool Board::is_selected(int id) const {
    return std::find(selected.begin(), selected.end(), id) != selected.end();
}

bool Board::raise(int id) {
    auto it = std::find_if(refs.begin(), refs.end(), [&](auto& r) { return r->id == id; });
    if (it == refs.end() || it + 1 == refs.end()) return false;
    std::rotate(it, it + 1, refs.end());
    return true;
}

void Board::add(std::vector<std::unique_ptr<RefImage>> items, const double* at) {
    sai::View v;
    if (!ref_view(&v)) return;
    double left = 0;
    for (auto& r : refs) if (shows(*r)) left = std::min(left, r->left());
    double offset = 0;
    selected.clear();
    for (auto& r : items) {
        r->id = next_ref_id();
        // Large photos start no taller than the document.
        r->scale = std::min(1.0, double(v.doc_h) / r->h);
        if (at) {
            r->x = at[0] - r->w * r->scale / 2 + offset;
            r->y = at[1] - r->h * r->scale / 2 + offset;
            const bool on_doc = at[0] >= 0 && at[1] >= 0 && at[0] < v.doc_w && at[1] < v.doc_h;
            if (!on_doc && !turned) keep_off_canvas(*r, v);
            offset += 32 / sai::view_zoom(v);  // 32 screen px
        } else {
            left -= r->w * r->scale + 64;
            r->x = left;
            r->y = 0;
        }
        if (!floating) r->set_fixed_size(default_fixed_size(), v);
        selected.push_back(r->id);
        refs.push_back(std::move(r));
    }
    edited();
    changed();
}

bool Board::remove(int id) {
    auto it = std::find_if(refs.begin(), refs.end(), [&](auto& r) { return r->id == id; });
    if (it == refs.end()) return false;
    refs.erase(it);
    selected.erase(std::remove(selected.begin(), selected.end(), id), selected.end());
    edited();
    changed();
    return true;
}

bool Board::remove_selected() {
    const std::vector<int> ids = selected;
    bool any = false;
    for (int id : ids)
        if (RefImage* r = find(id); r && shows(*r) && !r->locked) any |= remove(id);
    return any;
}

bool push_off_canvas(const RefImage& r, const sai::View& v, double* dx, double* dy) {
    const double W = v.doc_w, H = v.doc_h;
    *dx = *dy = 0;
    if (!r.overlaps_canvas(v)) return false;
    const double left = r.right(), right = W - r.left(), up = r.bottom(), down = H - r.top();
    const double best = std::min({left, right, up, down});
    if (best == left) *dx = -left;
    else if (best == right) *dx = right;
    else if (best == up) *dy = -up;
    else *dy = down;
    return true;
}

void Board::keep_off_canvas(RefImage& r, const sai::View& v) {
    double dx, dy;
    if (push_off_canvas(r, v, &dx, &dy)) { r.x += dx; r.y += dy; }
}

bool snap_to_canvas(const RefImage& r, const sai::View& v, double tol, double* dx, double* dy) {
    const double W = v.doc_w, H = v.doc_h;
    *dx = *dy = 0;
    if (r.bottom() > 0 && r.top() < H) {  // beside the canvas
        if (const double gap = -r.right(); gap > 0 && gap < tol) *dx = gap;
        if (const double gap = r.left() - W; gap > 0 && gap < tol) *dx = -gap;
    }
    if (r.right() > 0 && r.left() < W) {  // above / below the canvas
        if (const double gap = -r.bottom(); gap > 0 && gap < tol) *dy = gap;
        if (const double gap = r.top() - H; gap > 0 && gap < tol) *dy = -gap;
    }
    return *dx || *dy;
}

// Client corners of a ref's box: top-left, top-right, bottom-left, bottom-right on the ref itself.
static void corners(const sai::View& v, const RefImage& r, POINT p[4]) {
    const RefFrame f = r.frame(v);
    const int sign[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    for (int i = 0; i < 4; ++i) {
        const double s = sign[i][0] * 0.5, t = sign[i][1] * 0.5;
        p[i] = {sai::client_int(f.cx + s * f.ax + t * f.bx), sai::client_int(f.cy + s * f.ay + t * f.by)};
    }
}

void Board::touch(const RECT& area) {
    if (version == cache_version) {
        cache_dirty = area;
        dirty_from = cache_version;
    } else if (dirty_from == cache_version && dirty_to == version) {
        UnionRect(&cache_dirty, &cache_dirty, &area);
    } else {
        dirty_from = ~0ull;  // other changes pending: the next paint renders everything
    }
    dirty_to = ++version;
}

void Board::refine() {
    KillTimer(hwnd, REFINE_TIMER);
    if (!rough) return;
    last_render = 0;  // not part of a burst
    cache_version = 0;
    RECT client;
    GetClientRect(hwnd, &client);
    redraw(client);
}

// One ref as the rasterizer sees it: client point q maps to level pixel (u, v) =
// (u0 + qx * ux_dx + qy * ux_dy, v0 + qx * vx_dx + qy * vx_dy). Only [ulo, uhi) x [vlo, vhi) of the
// level is shown (the crop).
struct Raster {
    const Level* l;
    double u0, du_dx, du_dy, v0, dv_dx, dv_dy;
    double ulo, uhi, vlo, vhi;
    unsigned opacity;
    RECT box;
};

static bool raster_for(const RefImage& r, const Level& l, const sai::View& v, Raster* out) {
    const double ku = double(l.w) / r.w, kv = double(l.h) / r.h;
    const double ulo = r.crop_l() * ku, uhi = r.crop_r() * ku, vlo = r.crop_t() * kv, vhi = r.crop_b() * kv;
    const RefFrame f = r.frame(v);
    // Client position of level pixel (u, v): P0 + U u + V v.
    const double su = (r.flip_h ? -1 : 1) / (uhi - ulo), sv = (r.flip_v ? -1 : 1) / (vhi - vlo);
    const double s0 = (r.flip_h ? 0.5 : -0.5) - ulo * su, t0 = (r.flip_v ? 0.5 : -0.5) - vlo * sv;
    const double px = f.cx + s0 * f.ax + t0 * f.bx, py = f.cy + s0 * f.ay + t0 * f.by;
    const double ux = f.ax * su, uy = f.ay * su, vx = f.bx * sv, vy = f.by * sv;
    const double det = ux * vy - vx * uy;
    if (std::abs(det) < 1e-12) return false;
    out->l = &l;
    out->du_dx = vy / det; out->du_dy = -vx / det;
    out->dv_dx = -uy / det; out->dv_dy = ux / det;
    out->u0 = -(px * out->du_dx + py * out->du_dy);
    out->v0 = -(px * out->dv_dx + py * out->dv_dy);
    out->ulo = ulo; out->uhi = uhi; out->vlo = vlo; out->vhi = vhi;
    out->opacity = r.opacity;
    return true;
}

// c over dst, both premultiplied; c is opaque and gets scaled by a (1..254) first.
static inline uint32_t blend(uint32_t c, uint32_t dst, unsigned a) {
    if (!dst) {  // nothing below: most half-transparent pixels on the gray area
        uint32_t rb = (c & 0xff00ffu) * a + 0x800080u, g = (c & 0xff00u) * a + 0x8000u;
        rb = ((rb + ((rb >> 8) & 0xff00ffu)) >> 8) & 0xff00ffu;
        g = ((g + ((g >> 8) & 0xff00u)) >> 8) & 0xff00u;
        return (a << 24) | g | rb;
    }
    const unsigned ia = 255 - a;
    uint32_t rb = (c & 0xff00ffu) * a + (dst & 0xff00ffu) * ia + 0x800080u;
    uint32_t g = ((c >> 8) & 0xffu) * a + ((dst >> 8) & 0xffu) * ia + 0x80u;
    uint32_t al = 255 * a + (dst >> 24) * ia + 0x80u;
    rb = ((rb + ((rb >> 8) & 0xff00ffu)) >> 8) & 0xff00ffu;
    g = ((g + (g >> 8)) >> 8) & 0xffu;
    al = ((al + (al >> 8)) >> 8) & 0xffu;
    return (al << 24) | (g << 8) | rb;
}

// Draw one ref's part of rows [y0, y1) clipped to `area`. Cache pixels are premultiplied: covered
// pixels get alpha 255, or less under a half-transparent ref with nothing opaque below it.
static void raster_rows(const Raster& t, uint32_t* dst, int stride, const RECT& area, int y0, int y1, bool fast, int* span_lo, int* span_hi) {
    const Level& level = *t.l;
    const uint32_t* bits = level.bits.get();
    const int lw = level.w;
    const int min_u = int(t.ulo), max_u = std::clamp(int(std::ceil(t.uhi)) - 1, min_u, lw - 1);
    const int min_v = int(t.vlo), max_v = std::clamp(int(std::ceil(t.vhi)) - 1, min_v, level.h - 1);
    const unsigned opacity = t.opacity;
    const int top = std::max<int>({y0, int(area.top), int(t.box.top)}), bottom = std::min<int>({y1, int(area.bottom), int(t.box.bottom)});
    for (int y = top; y < bottom; ++y) {
        const double qy = y + 0.5;
        // u(x), v(x) along the row; keep x where 0 <= u < lw and 0 <= v < lh.
        double lo = std::max<double>(area.left, t.box.left), hi = std::min<double>(area.right, t.box.right);
        const double ua = t.u0 + qy * t.du_dy + 0.5 * t.du_dx, va = t.v0 + qy * t.dv_dy + 0.5 * t.dv_dx;
        auto limit = [&](double a, double d, double min, double max) {  // a + d x in [min, max)
            if (std::abs(d) < 1e-12) { if (a < min || a >= max) hi = lo; return; }
            double x0 = (min - a) / d, x1 = (max - a) / d;
            if (x0 > x1) std::swap(x0, x1);
            lo = std::max(lo, std::ceil(x0 - 1e-9));
            hi = std::min(hi, std::ceil(x1 - 1e-9));
        };
        limit(ua, t.du_dx, t.ulo, t.uhi);
        limit(va, t.dv_dx, t.vlo, t.vhi);
        uint32_t* row = dst + size_t(y) * stride;
        if (lo < hi) {
            span_lo[y] = std::min(span_lo[y], int(lo));
            span_hi[y] = std::max(span_hi[y], int(hi));
        }
        // u, v straight from x (not accumulated), so a shifted view samples the same pixels.
        if (fast) {
            for (int x = int(lo); x < int(hi); ++x) {
                const double u = ua + x * t.du_dx, v = va + x * t.dv_dx;
                const int iu = std::clamp(int(u), min_u, max_u), iv = std::clamp(int(v), min_v, max_v);
                const uint32_t c = bits[size_t(iv) * lw + iu] | 0xff000000u;
                row[x] = opacity == 255 ? c : blend(c, row[x], opacity);
            }
            continue;
        }
        for (int x = int(lo); x < int(hi); ++x) {
            // Bilinear between the four nearest level pixels.
            const double fu = ua + x * t.du_dx - 0.5, fv = va + x * t.dv_dx - 0.5;
            const int iu = int(std::floor(fu)), iv = int(std::floor(fv));
            const unsigned wu = unsigned((fu - iu) * 256), wv = unsigned((fv - iv) * 256);
            const int u0 = std::clamp(iu, min_u, max_u), u1 = std::clamp(iu + 1, min_u, max_u);
            const int v0 = std::clamp(iv, min_v, max_v), v1 = std::clamp(iv + 1, min_v, max_v);
            const uint32_t a = bits[size_t(v0) * lw + u0], b = bits[size_t(v0) * lw + u1];
            const uint32_t c = bits[size_t(v1) * lw + u0], d = bits[size_t(v1) * lw + u1];
            auto mix = [&](int s) {
                const unsigned top = ((a >> s) & 255) * (256 - wu) + ((b >> s) & 255) * wu;
                const unsigned bot = ((c >> s) & 255) * (256 - wu) + ((d >> s) & 255) * wu;
                return ((top * (256 - wv) + bot * wv + 32768) >> 16) << s;
            };
            const uint32_t px = 0xff000000u | mix(16) | mix(8) | mix(0);
            row[x] = opacity == 255 ? px : blend(px, row[x], opacity);
        }
    }
}

// Re-render the refs inside `area` of the cache (client coords): cleared, then every ref that
// reaches into it, bottom to top. Large areas are split into row bands over a few threads.
static void render(Board& b, const sai::View& v, const RECT& area, bool fast) {
    if (IsRectEmpty(&area)) return;
    const int stride = b.cache_w;
    for (int y = area.top; y < area.bottom; ++y) {
        memset(b.cache_bits + size_t(y) * stride + area.left, 0, size_t(area.right - area.left) * 4);
        if (area.left == 0 && area.right == stride) { b.span_lo[y] = stride; b.span_hi[y] = 0; }  // whole row cleared
    }
    const double zoom = sai::view_zoom(v);
    std::vector<Raster> work;
    double pixels = 0;
    for (auto& r : b.refs) {
        if (!b.shows(*r)) continue;
        RECT box = b.bounds(*r, v), hit;
        if (!IntersectRect(&hit, &box, &area)) continue;  // off the window or outside the area
        // A turned image is read across its rows, which costs far more than along them: during a
        // burst take the next coarser level; the refine pass after it restores full quality.
        const bool turned = r->sin_r != 0 && r->cos_r != 0;
        const Level& l = r->source_for(r->scale * (r->fixed_size ? 1 : zoom) * (fast && turned ? 0.5 : 1));
        Raster t;
        if (!l.bits || !raster_for(*r, l, v, &t)) continue;
        t.box = hit;
        work.push_back(t);
        pixels += double(hit.right - hit.left) * (hit.bottom - hit.top);
    }
    if (work.empty()) return;
    GdiFlush();
    const int rows = area.bottom - area.top;
    const int threads = pixels > 200000 ? std::clamp<int>(int(std::thread::hardware_concurrency()) / 2, 1, 8) : 1;
    auto band = [&](int i) {
        const int y0 = area.top + rows * i / threads, y1 = area.top + rows * (i + 1) / threads;
        for (const Raster& t : work) raster_rows(t, b.cache_bits, stride, area, y0, y1, fast, b.span_lo.data(), b.span_hi.data());
    };
    // A band whose thread could not be started is drawn here, once; started threads are always joined.
    Workers pool;
    int started = 1;
    while (started < threads && pool.start(band, started)) ++started;
    for (int i = started; i < threads; ++i) band(i);
    band(0);
    pool.join();
}

bool Board::covered(const RECT& r) const {
    for (int y = r.top; y < r.bottom; ++y) {
        const uint32_t* row = cache_bits + size_t(y) * cache_w;
        for (int x = std::max<int>(r.left, span_lo[y]), end = std::min<int>(r.right, span_hi[y]); x < end; ++x)
            if (row[x]) return true;
    }
    return false;
}

// Client-pixel shift between two views that differ only by panning, if it is whole pixels.
static bool pan_shift(const sai::View& from, const sai::View& to, int* dx, int* dy) {
    if (memcmp(from.m, to.m, sizeof to.m) || from.half[0] != to.half[0] || from.half[1] != to.half[1] ||
        from.doc_w != to.doc_w || from.doc_h != to.doc_h)
        return false;
    const double ex = from.center[0] - to.center[0], ey = from.center[1] - to.center[1];
    const double sx = to.m[0] * ex + to.m[2] * ey, sy = to.m[1] * ex + to.m[3] * ey;
    if (std::abs(sx - std::round(sx)) > 0.01 || std::abs(sy - std::round(sy)) > 0.01) return false;
    *dx = int(std::lround(sx));
    *dy = int(std::lround(sy));
    return true;
}

// Premultiplied cache pixel over a frame pixel.
static inline uint32_t over(uint32_t c, uint32_t dst) {
    const unsigned ia = 255 - (c >> 24);
    if (!ia) return c;
    uint32_t rb = (dst & 0xff00ffu) * ia + 0x800080u;
    uint32_t g = ((dst >> 8) & 0xffu) * ia + 0x80u;
    rb = ((rb + ((rb >> 8) & 0xff00ffu)) >> 8) & 0xff00ffu;
    g = ((g + (g >> 8)) >> 8) & 0xffu;
    return c + (rb | (g << 8));
}

static HBITMAP view_bitmap(HDC like, int w, int h, uint32_t** bits) {
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    void* p = nullptr;
    HBITMAP bmp = CreateDIBSection(like, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
    *bits = static_cast<uint32_t*>(p);
    return bmp;
}

bool Board::update_cache(HDC like, const sai::View& v, int cw, int ch) {
    const bool resized = !cache_dc || cw != cache_w || ch != cache_h;
    if (!resized && v == cache_view && version == cache_version) return true;
    PERF_SCOPE(rebuild);
    if (resized) {
        if (!cache_dc) { cache_dc = CreateCompatibleDC(like); spare_dc = CreateCompatibleDC(like); }
        uint32_t *bits, *spare_px;
        HBITMAP bmp = view_bitmap(like, cw, ch, &bits), spare = view_bitmap(like, cw, ch, &spare_px);
        if (!bmp || !spare) {
            if (bmp) DeleteObject(bmp);
            if (spare) DeleteObject(spare);
            return false;
        }
        SelectObject(cache_dc, bmp);
        SelectObject(spare_dc, spare);
        if (cache_bmp) DeleteObject(cache_bmp);
        if (spare_bmp) DeleteObject(spare_bmp);
        cache_bmp = bmp; spare_bmp = spare;
        cache_bits = bits; spare_bits = spare_px;
        cache_w = cw; cache_h = ch;
        span_lo.assign(ch, 0);
        span_hi.assign(ch, cw);
    }
    // Renders following each other closely are a drag / pan / rotate / zoom in progress: fast
    // sampling now, full quality once it settles.
    const DWORD now = GetTickCount();
    const bool fast = last_render && now - last_render < 150;
    last_render = now;
    if (fast) SetTimer(hwnd, REFINE_TIMER, 160, nullptr);
    const RECT all{0, 0, cw, ch};
    int dx, dy;
    if (!resized && v == cache_view && dirty_from == cache_version && dirty_to == version) {
        RECT area;
        IntersectRect(&area, &cache_dirty, &all);
        render(*this, v, area, fast);
        rough |= fast;
    } else if (!resized && version == cache_version && !pinned() && pan_shift(cache_view, v, &dx, &dy) && std::abs(dx) < cw && std::abs(dy) < ch) {
        // Shift the old pixels into the spare buffer, which becomes the cache.
        GdiFlush();
        for (int y = 0; y < ch; ++y) {
            uint32_t* to = spare_bits + size_t(y) * cw;
            const int sy = y - dy;
            if (sy < 0 || sy >= ch) { memset(to, 0, size_t(cw) * 4); continue; }
            const uint32_t* from = cache_bits + size_t(sy) * cw;
            const int x0 = std::max(0, dx), x1 = std::min(cw, cw + dx);
            memset(to, 0, size_t(x0) * 4);
            memcpy(to + x0, from + x0 - dx, size_t(x1 - x0) * 4);
            memset(to + x1, 0, size_t(cw - x1) * 4);
        }
        std::swap(cache_dc, spare_dc);
        std::swap(cache_bmp, spare_bmp);
        std::swap(cache_bits, spare_bits);
        // The spans move with the pixels.
        std::vector<int> lo(ch, cw), hi(ch, 0);
        for (int y = 0; y < ch; ++y) {
            const int sy = y - dy;
            if (sy < 0 || sy >= ch || span_lo[sy] >= span_hi[sy]) continue;
            lo[y] = std::clamp(span_lo[sy] + dx, 0, cw);
            hi[y] = std::clamp(span_hi[sy] + dx, 0, cw);
        }
        span_lo.swap(lo);
        span_hi.swap(hi);
        if (dx) render(*this, v, dx > 0 ? RECT{0, 0, dx, ch} : RECT{cw + dx, 0, cw, ch}, fast);
        if (dy) render(*this, v, dy > 0 ? RECT{0, 0, cw, dy} : RECT{0, ch + dy, cw, ch}, fast);
        rough |= fast;
    } else {
        render(*this, v, all, fast);
        rough = fast;
    }
    cache_view = v;
    cache_version = version;
    trim_ref_memory();
    return true;
}

bool Board::ref_view(sai::View* out) {
    sai::View now;
    if (!sai::read_view(view_obj, hwnd, &now)) return false;
    *out = flat_view(now, seen_valid ? &seen_view : nullptr, flat_center, &turned);
    seen_view = now;
    seen_valid = true;
    return true;
}

bool Board::on_canvas_at(int cx, int cy) const {
    sai::View v;
    double x, y;
    if (!sai::read_view(view_obj, hwnd, &v)) return false;
    sai::to_doc(v, cx, cy, &x, &y);
    return x >= 0 && y >= 0 && x < v.doc_w && y < v.doc_h;
}

RECT Board::selection_bounds(const sai::View& v) const {
    RECT out{};
    for (int id : selected)
        for (auto& r : refs)
            if (r->id == id && shows(*r)) { RECT b = outline_bounds(*r, v); UnionRect(&out, &out, &b); }
    if (hover_id && !is_selected(hover_id))
        for (auto& r : refs)
            if (r->id == hover_id && shows(*r)) { RECT b = outline_bounds(*r, v); UnionRect(&out, &out, &b); }
    if (crop_id)
        for (auto& r : refs)
            if (r->id == crop_id && shows(*r)) { RECT b = crop_bounds(*r, v); UnionRect(&out, &out, &b); }
    return out;
}

RECT Board::bounds(const RefImage& r, const sai::View& v) const {
    POINT p[4];
    corners(v, r, p);
    RECT b{p[0].x, p[0].y, p[0].x, p[0].y};
    for (auto& q : p) {
        b.left = std::min(b.left, q.x); b.top = std::min(b.top, q.y);
        b.right = std::max(b.right, q.x); b.bottom = std::max(b.bottom, q.y);
    }
    InflateRect(&b, 4, 4);
    return b;
}

// SAI's own interface colors, so what is drawn over the canvas looks like part of it.
static constexpr COLORREF SAI_ACCENT = RGB(174, 174, 255);  // border of what is selected
static constexpr COLORREF SAI_FACE = RGB(248, 248, 248);    // buttons
static constexpr COLORREF SAI_PANEL = RGB(240, 240, 240);
static constexpr COLORREF SAI_EDGE = RGB(160, 160, 160);
static constexpr COLORREF SAI_INK = RGB(64, 64, 64);        // text, marks
static constexpr COLORREF SAI_GRAY = RGB(176, 176, 176);    // the area around the canvas

// A line that shows on any picture: the accent on a dark edge.
static void draw_outline(HDC dc, const POINT* points, int count, int dpi) {
    HPEN edge = CreatePen(PS_SOLID, MulDiv(3, dpi, 96), SAI_INK), accent = CreatePen(PS_SOLID, MulDiv(1, dpi, 96), SAI_ACCENT);
    HGDIOBJ old = SelectObject(dc, edge);
    Polyline(dc, points, count);
    SelectObject(dc, accent);
    Polyline(dc, points, count);
    SelectObject(dc, old);
    DeleteObject(edge);
    DeleteObject(accent);
}

static void draw_button(HDC dc, const RECT& b) {
    HPEN pen = CreatePen(PS_SOLID, 1, SAI_EDGE);
    HBRUSH fill = CreateSolidBrush(SAI_FACE);
    HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, fill);
    const int round = (b.bottom - b.top) / 3;
    RoundRect(dc, b.left, b.top, b.right, b.bottom, round, round);
    HBRUSH dot = CreateSolidBrush(SAI_INK);
    const int cx = (b.left + b.right) / 2, cy = (b.top + b.bottom) / 2, step = (b.right - b.left) / 4, d = std::max<int>(1, (b.bottom - b.top) / 8);
    for (int i = -1; i <= 1; ++i) {
        const RECT p{cx + i * step - d, cy - d, cx + i * step + d + 1, cy + d + 1};
        FillRect(dc, &p, dot);
    }
    DeleteObject(dot);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(pen);
    DeleteObject(fill);
}

// Crop mode: the image outside the frame washed out, the frame, its eight handles, its size.
static void draw_crop(Board& b, const sai::View& v, const RefImage& ref) {
    HDC dc = b.back_dc;
    const int dpi = GetDpiForWindow(b.hwnd);
    const RefFrame f = ref.frame_of(v, b.crop_box);
    POINT p[4], box[4];
    corners(v, ref, p);
    POINT handle[9];
    for (int i = 1; i <= 8; ++i) {
        double x, y;
        handle_pos(f, i, &x, &y);
        handle[i] = {sai::client_int(x), sai::client_int(y)};
    }
    memcpy(box, handle + 1, sizeof box);
    POINT rings[8] = {p[0], p[1], p[3], p[2], box[0], box[1], box[2], box[3]};
    const INT counts[2] = {4, 4};
    if (HRGN rgn = CreatePolyPolygonRgn(rings, counts, 2, ALTERNATE)) {
        HDC wash = CreateCompatibleDC(dc);
        HBITMAP one = CreateCompatibleBitmap(dc, 1, 1);
        HGDIOBJ old = SelectObject(wash, one);
        SetPixel(wash, 0, 0, SAI_GRAY);
        const int saved = SaveDC(dc);
        ExtSelectClipRgn(dc, rgn, RGN_AND);
        RECT area;
        GetRgnBox(rgn, &area);
        GdiAlphaBlend(dc, area.left, area.top, area.right - area.left, area.bottom - area.top, wash, 0, 0, 1, 1, {AC_SRC_OVER, 0, 180, 0});
        RestoreDC(dc, saved);
        SelectObject(wash, old);
        DeleteObject(one);
        DeleteDC(wash);
        DeleteObject(rgn);
    }
    const POINT frame[5] = {box[0], box[1], box[2], box[3], box[0]};
    draw_outline(dc, frame, 5, dpi);
    HPEN line = CreatePen(PS_SOLID, 1, SAI_INK);
    HBRUSH fill = CreateSolidBrush(SAI_FACE), panel = CreateSolidBrush(SAI_PANEL);
    HGDIOBJ op = SelectObject(dc, line), ob = SelectObject(dc, fill);
    const int half = MulDiv(4, dpi, 96);
    for (int i = 1; i <= 8; ++i) Rectangle(dc, handle[i].x - half, handle[i].y - half, handle[i].x + half + 1, handle[i].y + half + 1);

    wchar_t text[32];
    const int len = swprintf(text, 32, L"%d \u00d7 %d", int(b.crop_box[2] - b.crop_box[0] + 0.5), int(b.crop_box[3] - b.crop_box[1] + 0.5));
    HFONT font = CreateFontW(-MulDiv(12, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, font);
    SIZE size{};
    GetTextExtentPoint32W(dc, text, len, &size);
    LONG left = box[0].x, right = box[0].x, low = box[0].y;
    for (const POINT& q : box) { left = std::min(left, q.x); right = std::max(right, q.x); low = std::max(low, q.y); }
    const int pad_x = MulDiv(7, dpi, 96), pad_y = MulDiv(3, dpi, 96), gap = MulDiv(10, dpi, 96);
    const int tag_w = size.cx + 2 * pad_x, tag_h = size.cy + 2 * pad_y;
    const int tag_x = int((left + right) / 2 - tag_w / 2);
    int tag_y = int(low) + gap;
    if (tag_y + tag_h > b.back_h) tag_y = int(low) - gap - tag_h;  // no room under it: inside the frame
    SelectObject(dc, panel);
    const int round = MulDiv(3, dpi, 96);
    RoundRect(dc, tag_x, tag_y, tag_x + tag_w, tag_y + tag_h, round, round);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, SAI_INK);
    TextOutW(dc, tag_x + pad_x, tag_y + pad_y, text, len);
    SelectObject(dc, of);
    DeleteObject(font);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(fill);
    DeleteObject(panel);
    DeleteObject(line);
}

// Everything drawn over the composed frame in window pixels: never part of the picture.
static void draw_overlays(Board& b, const sai::View& v) {
    HDC dc = b.back_dc;
    for (int id : b.selected) {
        RefImage* ref = b.find(id);
        if (!ref || !b.shows(*ref) || id == b.crop_id) continue;
        POINT p[4];
        corners(v, *ref, p);
        POINT outline[5] = {p[0], p[1], p[3], p[2], p[0]};
        draw_outline(dc, outline, 5, GetDpiForWindow(b.hwnd));
    }
    if (b.crop_id) {
        if (RefImage* ref = b.find(b.crop_id); ref && b.shows(*ref)) {
            draw_crop(b, v, *ref);
        }
        return;
    }
    if (sai::edit_mode()) return;
    for (auto& r : b.refs) {
        RECT btn;
        if (b.shows_button(*r) && b.button_rect(*r, v, &btn)) draw_button(dc, btn);
    }
}

bool Board::shows_button(const RefImage& r) const {
    return shows(r) && !crop_id && (r.id == hover_id || is_selected(r.id));
}

// Inside the corner nearest the window's top right, past the corner's resize spot, so the mouse
// gets there without leaving the ref. Moves along with the part of the ref that is in the window.
// A ref too small to hold it has it just above that corner.
bool Board::button_rect(const RefImage& r, const sai::View& v, RECT* out) const {
    const RefFrame f = r.frame(v);
    const int dpi = GetDpiForWindow(hwnd);
    const double b_len = std::hypot(f.bx, f.by), a_len = std::hypot(f.ax, f.ay);
    if (b_len < 1 || a_len < 1) return false;
    double x = 0, y = 0, sx = 1, sy = 1, best = -HUGE_VAL;
    for (const double i : {1.0, -1.0})
        for (const double j : {-1.0, 1.0}) {
            const double px = f.cx + i * f.ax / 2 + j * f.bx / 2, py = f.cy + i * f.ay / 2 + j * f.by / 2;
            if (px - py > best + 0.01) { best = px - py; x = px; y = py; sx = i; sy = j; }
        }
    const int hw = MulDiv(14, dpi, 96), hh = MulDiv(9, dpi, 96);
    if (std::min(a_len, b_len) >= MulDiv(64, dpi, 96)) {
        const double inset = MulDiv(26, dpi, 96);
        x -= sx * f.ax / a_len * inset + sy * f.bx / b_len * inset;
        y -= sx * f.ay / a_len * inset + sy * f.by / b_len * inset;
        RECT client;
        GetClientRect(hwnd, &client);
        const double fit_x = std::clamp<double>(x, hw + 2, std::max<double>(hw + 2, client.right - hw - 2));
        const double fit_y = std::clamp<double>(y, hh + 2, std::max<double>(hh + 2, client.bottom - hh - 2));
        double s, t;
        RefImage::local_at(f, fit_x, fit_y, &s, &t);
        if (RefImage::inside(s, t)) { x = fit_x; y = fit_y; }
    } else {
        x -= hw;
        y -= hh + MulDiv(10, dpi, 96);
    }
    const LONG bx = sai::client_int(x), by = sai::client_int(y);
    *out = {bx - hw, by - hh, bx + hw, by + hh};
    return true;
}

RECT Board::outline_bounds(const RefImage& r, const sai::View& v) const {
    RECT b = bounds(r, v), btn;
    if (button_rect(r, v, &btn)) { InflateRect(&btn, 2, 2); UnionRect(&b, &b, &btn); }
    return b;
}

RECT Board::crop_bounds(const RefImage& r, const sai::View& v) const {
    RECT b = bounds(r, v);
    const int margin = MulDiv(44, GetDpiForWindow(hwnd), 96);
    InflateRect(&b, margin, margin);
    return b;
}

// The view with the focus is presented whole, gray area included. Any other view of the document
// gets 256 px tiles of the canvas, and SAI fills the gray area by other means: put the refs over
// what is on the window now, only where this paint did not compose. Never on a whole-frame view:
// its refs are on the window already, and half-transparent ones would be blended twice.
void Board::repair(HRGN updated) {
    RECT client, area, r;
    GetClientRect(hwnd, &client);
    GetRgnBox(updated, &area);
    if (!tiled || !IntersectRect(&r, &area, &client) || !has_visible_refs()) return;
    for (const RECT& p : painted) {
        RECT done;
        if (IntersectRect(&done, &p, &r) && EqualRect(&done, &r)) return;
    }
    sai::View v;
    if (!ref_view(&v)) return;
    HDC wdc = GetDC(hwnd);
    const RECT sel = selection_bounds(v);
    RECT any;
    if (update_cache(wdc, v, client.right, client.bottom) && (covered(r) || IntersectRect(&any, &sel, &r))) {
        if (!back_dc) back_dc = CreateCompatibleDC(wdc);
        if (back_w != client.right || back_h != client.bottom) {
            uint32_t* bits;
            if (HBITMAP bmp = view_bitmap(wdc, client.right, client.bottom, &bits)) {
                SelectObject(back_dc, bmp);
                if (back_bmp) DeleteObject(back_bmp);
                back_bmp = bmp;
                back_bits = bits;
                back_w = client.right; back_h = client.bottom;
            }
        }
        if (back_w == client.right && back_h == client.bottom) {
            composing = true;
            BitBlt(back_dc, r.left, r.top, r.right - r.left, r.bottom - r.top, wdc, r.left, r.top, SRCCOPY);
            GdiFlush();
            for (int y = r.top; y < r.bottom; ++y) {
                const uint32_t* from = cache_bits + size_t(y) * cache_w;
                uint32_t* to = back_bits + size_t(y) * back_w;
                for (int x = std::max<int>(r.left, span_lo[y]), end = std::min<int>(r.right, span_hi[y]); x < end; ++x)
                    if (const uint32_t c = from[x]) to[x] = over(c, to[x]);
            }
            // What this paint composed already has its refs: back to the window's pixels there.
            for (const RECT& p : painted)
                BitBlt(back_dc, p.left, p.top, p.right - p.left, p.bottom - p.top, wdc, p.left, p.top, SRCCOPY);
            const int saved = SaveDC(back_dc);
            IntersectClipRect(back_dc, r.left, r.top, r.right, r.bottom);
            draw_overlays(*this, v);
            RestoreDC(back_dc, saved);
            // Only what SAI just refreshed: anywhere else the window has its refs from before.
            const int window_state = SaveDC(wdc);
            SelectClipRgn(wdc, updated);
            BitBlt(wdc, r.left, r.top, r.right - r.left, r.bottom - r.top, back_dc, r.left, r.top, SRCCOPY);
            RestoreDC(wdc, window_state);
            composing = false;
        }
    }
    ReleaseDC(hwnd, wdc);
}

void Board::redraw(const RECT& area) {
    if (!clean_valid || !clean_bits || clean_dirty.hits(area)) {
        PERF_ADD(redraw_fallback, 0);
        InvalidateRect(hwnd, &area, FALSE);  // no frame of ours for this area: let SAI repaint
        return;
    }
    PERF_ADD(redraw_own, 0);
    Blit from;
    from.kind = Blit::DC;
    from.x = area.left; from.y = area.top;
    from.w = area.right - area.left; from.h = area.bottom - area.top;
    from.src = clean_dc; from.sx = area.left; from.sy = area.top;
    HDC wdc = GetDC(hwnd);
    compose(wdc, area, from);
    ReleaseDC(hwnd, wdc);
}

void Board::passed_through(const RECT& area) {
    clean_dirty.add(area);
}

int Board::compose(HDC target, const RECT& area, const Blit& b) {
    RECT client, r;
    GetClientRect(hwnd, &client);
    sai::View v;
    if (!IntersectRect(&r, &area, &client) || !ref_view(&v) ||
        !update_cache(target, v, client.right, client.bottom)) {
        passed_through(area);
        return b.draw(target);
    }
    const RECT sel = selection_bounds(v);
    RECT hit;
    if (!covered(r) && !IntersectRect(&hit, &sel, &r)) {
        // Nothing of ours in this area (e.g. a brush stroke away from the refs): straight through.
        PERF_SCOPE(passthrough);
        passed_through(r);
        return b.draw(target);
    }
    PERF_SCOPE(compose);
    if (!back_dc) back_dc = CreateCompatibleDC(target);
    if (back_w != client.right || back_h != client.bottom) {
        uint32_t* bits;
        HBITMAP bmp = view_bitmap(target, client.right, client.bottom, &bits);
        if (!bmp) return b.draw(target);
        SelectObject(back_dc, bmp);
        if (back_bmp) DeleteObject(back_bmp);
        back_bmp = bmp;
        back_bits = bits;
        back_w = client.right; back_h = client.bottom;
    }
    if (clean_w != back_w || clean_h != back_h) {
        if (!clean_dc) clean_dc = CreateCompatibleDC(target);
        uint32_t* bits = nullptr;
        HBITMAP clean = view_bitmap(target, back_w, back_h, &bits);
        if (clean) SelectObject(clean_dc, clean);
        if (clean_bmp) DeleteObject(clean_bmp);
        clean_bmp = clean;
        clean_bits = bits;
        clean_w = back_w; clean_h = back_h;
        clean_valid = false;
        clean_dirty.list.clear();
    }
    // SAI's pixels, then ours on top where the cache has refs, then the selection outlines.
    int saved = SaveDC(back_dc);
    IntersectClipRect(back_dc, r.left, r.top, r.right, r.bottom);
    const int result = b.draw(back_dc);
    RestoreDC(back_dc, saved);
    GdiFlush();
    if (b.src != clean_dc && clean_bits) {  // keep the frame as SAI drew it, before the refs go on
        for (int y = r.top; y < r.bottom; ++y)
            memcpy(clean_bits + size_t(y) * back_w + r.left, back_bits + size_t(y) * back_w + r.left, size_t(r.right - r.left) * 4);
        if (frame_whole && !clean_valid && covers_view(r, back_w, back_h)) {
            clean_valid = true;
            clean_dirty.list.clear();
        }
        clean_dirty.remove(r);
    }
    for (int y = r.top; y < r.bottom; ++y) {
        const uint32_t* from = cache_bits + size_t(y) * cache_w;
        uint32_t* to = back_bits + size_t(y) * back_w;
        for (int x = std::max<int>(r.left, span_lo[y]), end = std::min<int>(r.right, span_hi[y]); x < end; ++x)
            if (const uint32_t c = from[x]) to[x] = over(c, to[x]);
    }
    if (IntersectRect(&hit, &sel, &r) && (!selected.empty() || hover_id || crop_id)) {
        saved = SaveDC(back_dc);
        IntersectClipRect(back_dc, r.left, r.top, r.right, r.bottom);
        draw_overlays(*this, v);
        RestoreDC(back_dc, saved);
    }
    if (painting) painted.push_back(r);
    composing = true;
    BitBlt(target, r.left, r.top, r.right - r.left, r.bottom - r.top, back_dc, r.left, r.top, SRCCOPY);
    composing = false;
    return result;
}
