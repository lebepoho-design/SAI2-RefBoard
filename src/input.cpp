// Mouse / Windows Ink input on canvas windows:
//   plain left double click body -> remove only that unlocked ref, never its source file.
//   drag a ref                   -> move it. While off the canvas a ref sticks to the canvas border
//                                   and snaps flush to it when close; pushing clearly past the
//                                   border lets it onto the canvas. Once it is fully off again
//                                   (even within the same drag) the border holds it again.
//                                   Distances are shares of the canvas's shorter side.
//   hold Ctrl (before or during) -> no sticking or snapping at all
//   drag a ref's edge / corner   -> resize, aspect ratio kept, opposite side anchored; same rules
//   Shift+click a ref            -> add it to / remove it from the selection; dragging any
//                                   selected ref moves them all, each held by the border the same way
//   drag just outside a corner   -> rotate around the center, Shift for 15 degree steps; on the
//                                   canvas only for a selected ref, so it never takes a brush stroke
//   plain click on the "..." button (shown on a hovered or selected ref) -> the ref's menu
//   Right, Ctrl+right and Shift+right clicks are never taken: they stay SAI's and the user's.
// Anything not starting on a ref or its border passes through to SAI untouched, and so does
// everything while Alt or Space is held, a view tool / the eyedropper is active, or SAI is in a
// modal edit like free transform. Color picking
// is SAI's own eyedropper, which samples refs through the hook in eyedropper.cpp.
#include "input.h"
#include <windowsx.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <memory>
#include <atomic>
#include <cmath>
#include "board.h"
#include "perf.h"
#include "refsfile.h"
#include "management.h"
#include "transfer.h"

namespace {

const wchar_t* PROP = L"refboard.proc";
constexpr UINT_PTR PICK_CURSOR_TIMER = 0x52425043;
constexpr UINT_PTR MENU_HOVER_TIMER = 0x52424d48;
constexpr DWORD PICK_CURSOR_MS = 180;
constexpr DWORD MENU_HOVER_MS = 180;
thread_local HWND pick_cursor_window;
thread_local POINT pick_cursor_point;
thread_local DWORD pick_cursor_at;
thread_local HWND menu_hover_hwnd;
thread_local int menu_hover_id;
thread_local HWND menu_hover_suppressed_hwnd;
thread_local int menu_hover_suppressed_id;
thread_local bool ref_menu_open;
thread_local HWND tracking_leave_hwnd;
std::atomic<int> sim_keys{0};
std::atomic<bool> sim_pointer_on{false};
POINT sim_pointer{};

// Handles: 0 = none, corners then edges. (u, v) = handle position in ref-normalized coords.

enum class Mode { none, move, resize, rotate, button, crop, click };  // click: swallow the press until release
struct Member {
    int id;
    double x0, y0;   // placement at the press
    bool on_canvas;  // allowed to overlap the canvas (was on it, or was pushed in)
};
struct Drag {
    Mode mode = Mode::none;
    HWND hwnd = nullptr;
    int id = 0;                     // ref under the press
    double down_x = 0, down_y = 0;  // doc point of the press
    double x0 = 0, y0 = 0, s0 = 1;  // that ref's placement at the press (resize)
    bool on_canvas = false;         // resize: as Member::on_canvas
    int handle = 0;
    std::vector<Member> group;      // move: every selected ref
    bool moved = false;
    bool narrow = false;  // plain click on a ref of a multi-selection: select just it on release
    bool raised = false;  // the press changed the stacking order
    // resize: client points at the press
    double anchor_x = 0, anchor_y = 0, center_x = 0, center_y = 0, handle_x = 0, handle_y = 0;
    double rot0 = 0, angle0 = 0;  // rotate: the ref's rotation and the pointer's angle at the press
} drag;

// Mouse clicks only: pen/touch input retains its existing drag path. IDs, never RefImage pointers.
struct MouseClick {
    HWND hwnd = nullptr;
    int id = 0;
    POINT point{};
    DWORD at = 0;
} mouse_click, mouse_press;
HWND swallow_mouse_up = nullptr;


// Crop mode: the ref shows its whole image and the frame's sides are pulled in over it.
struct CropEdit {
    HWND hwnd = nullptr;
    int id = 0;
    int old_crop[4] = {};
    double old_x = 0, old_y = 0;
    double from_u = 0, from_v = 0;  // image point where the drag started
    double from_box[4] = {};        // the frame then
    int handle = 0;                 // being dragged; 0: the whole frame
} crop_edit;

#ifdef REFBOARD_PROBE
int down_log[8];
#endif
constexpr double BREAK_IN = 0.08;  // push past the border that means "put it on the canvas"
constexpr int MAGNET_PX = 12;      // screen distance within which a ref snaps flush to the border

bool ctrl_down() { return key_held(VK_CONTROL); }

// Zoom, rotate, hand, eyedropper tools, Space / Alt held (temporary view tools, eyedropper), or a
// modal edit such as free transform.
bool sai_owns_input() {
    const int tool = sai::current_tool();
    return (tool >= 7 && tool <= 10) || GetKeyState(VK_SPACE) < 0 || GetKeyState(VK_MENU) < 0 || sai::edit_mode();
}
int dpi_px(HWND h, int px) { return MulDiv(px, GetDpiForWindow(h), 96); }

Board* locate(HWND h, int cx, int cy, sai::View* v, double* dx, double* dy) {
    Board* b = board_for(h);
    if (!b || !b->ref_view(v)) return nullptr;
    sai::to_doc(*v, cx, cy, dx, dy);
    return b;
}

std::vector<RefImage*> hit_order(Board& b) {
    std::vector<RefImage*> order;
    for (int id : b.selected)
        if (RefImage* s = b.find(id); s && b.shows(*s)) order.push_back(s);
    for (auto it = b.refs.rbegin(); it != b.refs.rend(); ++it)
        if (b.shows(**it)) order.push_back(it->get());
    return order;
}

// Resize handle under a client point, checking the selected ref first, then topmost down.
int handle_at(HWND h, Board& b, const sai::View& v, POINT p, RefImage** out) {
    const double tol = dpi_px(h, 6);
    for (RefImage* r : hit_order(b)) {
        if (r->locked) continue;
        if (const int found = handle_hit(r->frame(v), p.x, p.y, tol)) { *out = r; return found; }
    }
    return 0;
}

// Rotate zone: a ring just outside a corner, past the corner's resize spot. On the canvas it only
// exists for selected refs, and an unselected ref's never reaches over another ref.
RefImage* rotate_at(HWND h, Board& b, const sai::View& v, POINT p, double dx, double dy) {
    const double near_r = dpi_px(h, 12), far_r = dpi_px(h, 24);
    const bool on_canvas = b.on_canvas_at(p.x, p.y);
    const bool on_ref = b.hit(v, p.x, p.y) != nullptr;
    for (RefImage* r : hit_order(b)) {
        if (r->locked) continue;
        const bool sel = b.is_selected(r->id);
        if (!sel && (on_canvas || on_ref)) continue;
        const RefFrame f = r->frame(v);
        double s, t;
        RefImage::local_at(f, p.x, p.y, &s, &t);
        if (RefImage::inside(s, t)) continue;
        for (int i = 1; i <= 4; ++i) {
            double x, y;
            handle_pos(f, i, &x, &y);
            const double d = std::hypot(p.x - x, p.y - y);
            if (d >= near_r && d <= far_r) return r;
        }
    }
    return nullptr;
}

// The button lies on the ref: what SAI's tools and held keys do there stays theirs.
RefImage* button_at(Board& b, const sai::View& v, POINT p) {
    if (sai_owns_input() || b.crop_id) return nullptr;
    for (auto it = b.refs.rbegin(); it != b.refs.rend(); ++it) {
        RECT btn;
        if (b.shows_button(**it) && b.button_rect(**it, v, &btn) && PtInRect(&btn, p)) return it->get();
    }
    return nullptr;
}

template<class Pixel>
HCURSOR make_cursor(int size, POINT hotspot, Pixel pixel) {
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof bi;
    bi.bV5Width = size; bi.bV5Height = -size;
    bi.bV5Planes = 1; bi.bV5BitCount = 32; bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0xff0000; bi.bV5GreenMask = 0xff00; bi.bV5BlueMask = 0xff; bi.bV5AlphaMask = 0xff000000;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color) return nullptr;
    auto* px = static_cast<uint32_t*>(bits);
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x)
            px[size_t(y) * size + x] = pixel(x, y);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO info{FALSE, DWORD(hotspot.x), DWORD(hotspot.y), mask, color};
    HCURSOR cursor = mask ? CreateIconIndirect(&info) : nullptr;
    DeleteObject(mask);
    DeleteObject(color);
    return cursor;
}

HCURSOR ref_eyedropper_cursor(HWND h) {
    static std::map<int, HCURSOR> cursors;
    const int size = std::max(24, dpi_px(h, 24));
    if (auto it = cursors.find(size); it != cursors.end()) return it->second;
    const POINT tip{MulDiv(3, size, 24), MulDiv(20, size, 24)};
    HCURSOR cursor = make_cursor(size, tip, [=](int x, int y) -> uint32_t {
        const double dx = (x - tip.x) * 24.0 / size, dy = (tip.y - y) * 24.0 / size;
        const double length = (dx + dy) * .70710678, side = std::abs(dx - dy) * .70710678;
        const double bulb = (length - 16.0) / 4.8;
        const bool cap = bulb * bulb + side * side / 12.25 <= 1;
        const bool collar = length >= 10 && length <= 13 && side <= 3.2;
        if (cap || collar || (length >= 0 && length <= 12 && side <= std::min(2.4, .55 + length * .48))) {
            if (length >= 1.5 && length < 10 && side < 1.1) return 0xffffffffu;
            if (length >= 14 && length < 18.5 && side < 1.8) return 0xffffffffu;
            return 0xff171717u;
        }
        if ((length >= -.6 && length <= 13.8 && side <= std::min(3.2, 1.3 + length * .48)) ||
            bulb * bulb + side * side / 18.5 <= 1.16)
            return 0xffffffffu;
        return 0;
    });
    if (cursor) cursors.emplace(size, cursor);
    return cursor;
}

// No stock cursor means "rotate": a ring with a gap and an arrow head, sized for the display.
HCURSOR rotate_cursor(HWND h) {
    static HCURSOR cursor;
    static int made = 0;
    const int size = dpi_px(h, 32);
    if (cursor && made == size) return cursor;
    const double c = (size - 1) / 2.0, radius = size * 0.31, line = size / 16.0;
    const double tip_a = -0.6, tip_x = c + radius * std::cos(tip_a), tip_y = c + radius * std::sin(tip_a);
    HCURSOR made_cursor = make_cursor(size, {size / 2, size / 2}, [=](int x, int y) -> uint32_t {
        const double dx = x - c, dy = y - c, ring = std::abs(std::hypot(dx, dy) - radius);
        double a = std::atan2(dy, dx);
        const bool arc = a < -0.6 || a > 0.3;  // the gap is on the right
        const double ax = x - tip_x, ay = y - tip_y;
        const double head = std::max(std::abs(ax), std::abs(ay));
        const bool arrow = head <= line * 3 && ay >= -line * 3 && ax + ay <= line * 1.5 && ay - ax <= line * 3;
        if ((arc && ring <= line) || arrow) return 0xff000000u;
        if ((arc && ring <= line * 2.2) || (head <= line * 4.2 && ay >= -line * 4.2)) return 0xffffffffu;
        return 0;
    });
    if (cursor) DestroyCursor(cursor);
    cursor = made_cursor;
    made = size;
    return cursor;
}

// Resize cursor matching the handle's on-screen direction.
LPCWSTR handle_cursor(const RefFrame& f, int handle) {
    double x, y;
    handle_pos(f, handle, &x, &y);
    double a = std::atan2(y - f.cy, x - f.cx) * 180 / 3.14159265358979;
    a = std::fmod(a + 180 + 22.5, 180.0);
    const int ids[4] = {32644, 32642, 32645, 32643};  // IDC_SIZEWE, SIZENWSE, SIZENS, SIZENESW
    return MAKEINTRESOURCEW(ids[int(a / 45) % 4]);
}

// IDC_* macros are narrow strings in this build, so use the numeric ids.
HCURSOR stock(int id) { return LoadCursorW(nullptr, MAKEINTRESOURCEW(id)); }

HCURSOR cursor_for(HWND h, int cx, int cy, bool pick_only = false) {
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    sai::View v;
    double dx, dy;
    Board* b = locate(h, cx, cy, &v, &dx, &dy);
    if (!b) return nullptr;
    if (drag.mode == Mode::none && !b->crop_id && GetKeyState(VK_SPACE) >= 0 && !sai::edit_mode()) {
        const int tool = sai::current_tool();
        const bool picking = tool == 10 || (GetKeyState(VK_MENU) < 0 && (tool < 7 || tool > 9));
        const bool just_picked = pick_cursor_window == h && GetTickCount() - pick_cursor_at < PICK_CURSOR_MS &&
                                 cx == pick_cursor_point.x && cy == pick_cursor_point.y;
        if (picking || just_picked) {
            uint32_t color;
            return b->pick_doc(v, dx, dy, &color) ? ref_eyedropper_cursor(h) : nullptr;
        }
    }
    if (pick_only) return nullptr;
    if (b->crop_id) {
        RefImage* r = b->find(b->crop_id);
        if (!r || !b->shows(*r)) return nullptr;
        const RefFrame f = r->frame_of(v, b->crop_box);
        const int handle = drag.mode == Mode::crop ? crop_edit.handle : handle_hit(f, cx, cy, dpi_px(h, 6));
        if (handle) return stock(int(reinterpret_cast<uintptr_t>(handle_cursor(f, handle))));
        double s, t;
        RefImage::local_at(f, cx, cy, &s, &t);
        if (drag.mode == Mode::crop || RefImage::inside(s, t)) return stock(32646);
        return b->hit(v, cx, cy) ? stock(32512) : nullptr;
    }
    if (drag.mode == Mode::none && button_at(*b, v, {cx, cy})) return stock(32649);  // IDC_HAND
    if (drag.mode == Mode::none && sai_owns_input()) return nullptr;
    if (drag.mode == Mode::rotate) return rotate_cursor(h);
    RefImage* r = nullptr;
    const int handle = drag.mode == Mode::resize ? drag.handle : drag.mode == Mode::none ? handle_at(h, *b, v, {cx, cy}, &r) : 0;
    if (drag.mode == Mode::resize) r = b->find(drag.id);
    if (handle && r && b->shows(*r)) return stock(int(reinterpret_cast<uintptr_t>(handle_cursor(r->frame(v), handle))));
    if (drag.mode == Mode::move) return stock(32646);
    if (drag.mode == Mode::none && rotate_at(h, *b, v, {cx, cy}, dx, dy)) return rotate_cursor(h);
    if (RefImage* over = b->hit(v, cx, cy)) return stock(over->locked ? 32512 : 32646);
    return nullptr;
}

bool apply_cursor(HWND h, int cx, int cy, bool pick_only = false) {
    HCURSOR c = cursor_for(h, cx, cy, pick_only);
    if (c) SetCursor(c);
    return c != nullptr;
}

void select(Board& b, const sai::View& v, std::vector<int> ids) {
    if (ids == b.selected) return;
    RECT dirty{};
    bool dropped_hidden = false;
    for (int id : b.selected)
        if (std::find(ids.begin(), ids.end(), id) == ids.end())
            if (RefImage* r = b.find(id); r && !b.shows(*r)) dropped_hidden = true;
    for (const auto* list : {&b.selected, &ids})
        for (int id : *list)
            if (RefImage* r = b.find(id); r && b.shows(*r)) { RECT n = b.outline_bounds(*r, v); UnionRect(&dirty, &dirty, &n); }
    b.selected = std::move(ids);
    b.touch({});  // outlines are drawn over the cache; nothing to re-render
    if (!IsRectEmpty(&dirty)) b.redraw(dirty);
    if (dropped_hidden) {
        for (auto& [h, other] : boards)
            if (other.get() != &b && other->doc == b.doc) InvalidateRect(h, nullptr, FALSE);
    }
}

void set_hover(Board& b, const sai::View& v, int id) {
    if (id) {
        RefImage* r = b.find(id);
        if (!r || !b.shows(*r)) id = 0;
    }
    if (b.hover_id == id) return;
    RECT dirty{};
    for (int i : {b.hover_id, id})
        if (RefImage* r = b.find(i); r && b.shows(*r)) { RECT n = b.outline_bounds(*r, v); UnionRect(&dirty, &dirty, &n); }
    b.hover_id = id;
    if (!IsRectEmpty(&dirty)) b.redraw(dirty);
}

void cancel_menu_hover(HWND h = nullptr, bool clear_suppress = false) {
    if (menu_hover_hwnd && (!h || menu_hover_hwnd == h)) {
        KillTimer(menu_hover_hwnd, MENU_HOVER_TIMER);
        menu_hover_hwnd = nullptr;
        menu_hover_id = 0;
    }
    if (clear_suppress && menu_hover_suppressed_hwnd && (!h || menu_hover_suppressed_hwnd == h)) {
        menu_hover_suppressed_hwnd = nullptr;
        menu_hover_suppressed_id = 0;
    }
}

bool menu_hover_input_idle() {
    return !ref_menu_open && drag.mode == Mode::none && !sai_owns_input() &&
           GetKeyState(VK_LBUTTON) >= 0 && GetKeyState(VK_RBUTTON) >= 0 && GetKeyState(VK_MBUTTON) >= 0 &&
           GetKeyState(VK_CONTROL) >= 0 && GetKeyState(VK_SHIFT) >= 0 && GetKeyState(VK_MENU) >= 0 &&
           GetKeyState(VK_SPACE) >= 0;
}

bool pointer_over_menu_button(HWND h, int id) {
    const POINT sp = pointer_pos();
    if (WindowFromPoint(sp) != h) return false;
    POINT cp = sp;
    ScreenToClient(h, &cp);
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    sai::View v;
    double dx, dy;
    Board* b = locate(h, cp.x, cp.y, &v, &dx, &dy);
    if (!b || b->crop_id) return false;
    RefImage* btn_ref = button_at(*b, v, cp);
    return btn_ref && btn_ref->id == id;
}

void clear_hover(HWND h) {
    cancel_menu_hover(h, true);
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    if (Board* b = board_for(h); b && b->hover_id) {
        sai::View v;
        if (b->ref_view(&v)) set_hover(*b, v, 0);
        else b->hover_id = 0;
    }
}

// The ref under the mouse shows its button. The button of a small ref sits outside it, so moving
// over there must not count as leaving.
void update_hover(HWND h, int cx, int cy) {
    if (drag.mode != Mode::none) return;
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    sai::View v;
    double dx, dy;
    Board* b = locate(h, cx, cy, &v, &dx, &dy);
    if (!b || b->crop_id || sai::edit_mode()) {
        cancel_menu_hover(h, true);
        return;
    }
    const HWND root = GetAncestor(h, GA_ROOT);
    const HWND active = GetActiveWindow();
    if (!active) {
        if (IsWindowVisible(root)) {
            cancel_menu_hover(h, true);
            set_hover(*b, v, 0);
            return;
        }
    } else if (active != root) {
        const bool active_has_board = std::any_of(boards.begin(), boards.end(), [&](const auto& pair) {
            return GetAncestor(pair.first, GA_ROOT) == active;
        });
        if (active_has_board || b->floating) {
            cancel_menu_hover(h, true);
            set_hover(*b, v, 0);
            return;
        }
    }
    for (auto& [other_hwnd, other] : boards) {
        if (other_hwnd != h && other->hover_id && GetAncestor(other_hwnd, GA_ROOT) != root) {
            sai::View ov;
            if (other->ref_view(&ov)) set_hover(*other, ov, 0);
            else other->hover_id = 0;
        }
    }
    RefImage* btn_ref = button_at(*b, v, {cx, cy});
    RefImage* r = btn_ref ? btn_ref : b->hit(v, cx, cy);
    if (RefImage* was = r ? nullptr : b->find(b->hover_id); was && b->shows(*was)) {
        const RECT near_it = b->outline_bounds(*was, v);
        if (PtInRect(&near_it, POINT{cx, cy})) r = was;
    }
    set_hover(*b, v, r ? r->id : 0);
    // Keep hover-triggered opening on active, visible windows while pointer rests on the "..." button.
    const bool can_arm = btn_ref && menu_hover_input_idle() && active == root && IsWindowVisible(root);
    if (!can_arm) {
        cancel_menu_hover(h, btn_ref == nullptr);
        return;
    }
    if (menu_hover_suppressed_hwnd == h && menu_hover_suppressed_id == btn_ref->id) return;
    if (menu_hover_hwnd != h || menu_hover_id != btn_ref->id) {
        cancel_menu_hover();
        if (SetTimer(h, MENU_HOVER_TIMER, MENU_HOVER_MS, nullptr)) {
            menu_hover_hwnd = h;
            menu_hover_id = btn_ref->id;
        }
    }
}

void finish_crop(Board& b, const sai::View& v, bool apply) {
    RefImage* r = b.find(crop_edit.id);
    b.crop_id = 0;
    b.doc->previewing = false;
    crop_edit.hwnd = nullptr;
    drag.mode = Mode::none;
    if (r) {
        const double* c = b.crop_box;
        const int l = int(c[0] + 0.5), t = int(c[1] + 0.5), rt = int(c[2] + 0.5), bt = int(c[3] + 0.5);
        if (apply && rt - l >= 8 && bt - t >= 8) {
            r->set_crop(l, t, rt, bt, v);
            b.edited();
        } else {
            memcpy(r->crop, crop_edit.old_crop, sizeof r->crop);
            r->x = crop_edit.old_x;
            r->y = crop_edit.old_y;
        }
    }
    b.changed();
}

// Image point under a client point, kept on the image.
void crop_point(const RefImage& r, const sai::View& v, int cx, int cy, double* iu, double* iv) {
    double s, t;
    RefImage::local_at(r.frame(v), cx, cy, &s, &t);
    r.image_at(std::clamp(s, -0.5, 0.5), std::clamp(t, -0.5, 0.5), iu, iv);
}

// Handles and the frame are dragged; the rest of the image does nothing; a press off the image
// ends the crop, keeping it, and is SAI's.
bool crop_down(Board& b, const sai::View& v, HWND h, int cx, int cy) {
    RefImage* r = b.find(b.crop_id);
    if (!r || !b.shows(*r)) {
        finish_crop(b, v, false);
        return false;
    }
    const RefFrame f = r->frame_of(v, b.crop_box);
    const int handle = handle_hit(f, cx, cy, dpi_px(h, 6));
    double s, t;
    RefImage::local_at(f, cx, cy, &s, &t);
    if (handle || RefImage::inside(s, t)) {
        crop_edit.handle = handle;
        memcpy(crop_edit.from_box, b.crop_box, sizeof crop_edit.from_box);
        crop_point(*r, v, cx, cy, &crop_edit.from_u, &crop_edit.from_v);
        drag = {Mode::crop, h, r->id};
        SetCapture(h);
        return true;
    }
    if (b.hit(v, cx, cy) == r) {
        drag = {Mode::click, h};
        SetCapture(h);
        return true;
    }
    finish_crop(b, v, true);
    return false;
}

void crop_move(Board& b, const sai::View& v, int cx, int cy) {
    RefImage* r = b.find(b.crop_id);
    if (!r || !b.shows(*r)) return;
    double iu, iv;
    crop_point(*r, v, cx, cy, &iu, &iv);
    if (crop_edit.handle) crop_edge(b.crop_box, crop_edit.handle, iu, iv, r->w, r->h);
    else crop_shift(b.crop_box, crop_edit.from_box, iu - crop_edit.from_u, iv - crop_edit.from_v, r->w, r->h);
    const RECT dirty = b.crop_bounds(*r, v);
    b.touch({});
    b.redraw(dirty);
}

// Resize keeps the side opposite the dragged handle fixed (center of it for edge handles).
void anchor_uv(double* au, double* av) {
    const double* hu = HANDLE_UV[drag.handle];
    *au = hu[0] == 0.5 ? 0.5 : 1 - hu[0];
    *av = hu[1] == 0.5 ? 0.5 : 1 - hu[1];
}

bool on_down(HWND h, int cx, int cy) {
    view_press();
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    sai::View v;
    double dx, dy;
    Board* b = locate(h, cx, cy, &v, &dx, &dy);
    if (!b) return false;
#ifdef REFBOARD_PROBE
    down_log[0] = cx; down_log[1] = cy; down_log[2] = b->hover_id; down_log[3] = button_at(*b, v, {cx, cy}) != nullptr;
    down_log[4] = sai_owns_input(); down_log[5]++;
#endif
    if (b->crop_id) return crop_down(*b, v, h, cx, cy);
    // The button takes only a plain left click; with any modifier the press is SAI's, whatever
    // lies under the button.
    if (RefImage* over = button_at(*b, v, {cx, cy})) {
        if (key_held(VK_SHIFT) || ctrl_down() || GetKeyState(VK_MENU) < 0 || GetKeyState(VK_SPACE) < 0) return false;
        drag = {Mode::button, h, over->id};
        SetCapture(h);
        return true;
    }
    if (sai_owns_input()) return false;
    RefImage* r = nullptr;
    const int handle = handle_at(h, *b, v, {cx, cy}, &r);
    bool rotate = false;
    if (!handle) {
        r = rotate_at(h, *b, v, {cx, cy}, dx, dy);
        rotate = r != nullptr;
    }
    if (!handle && !rotate) r = b->hit(v, cx, cy);
    if (!r) {
        if (b->floating) {
            std::vector<int> keep;
            for (int id : b->selected)
                if (RefImage* m = b->find(id); m && !b->shows(*m)) keep.push_back(id);
            select(*b, v, std::move(keep));
        } else {
            select(*b, v, {});
        }
        return false;
    }
    const bool shift = key_held(VK_SHIFT), was = b->is_selected(r->id);
    std::vector<int> sel = b->selected;
    if (shift && was && !handle && !rotate) {  // Shift+click a selected ref: drop it from the selection
        sel.erase(std::find(sel.begin(), sel.end(), r->id));
        select(*b, v, sel);
        drag = {Mode::click, h};
        SetCapture(h);
        return true;
    }
    if (!was) {
        if (!shift) sel.clear();
        sel.push_back(r->id);
    }
    if (r->locked) {  // can be selected (for its menu), not moved
        select(*b, v, sel);
        drag = {Mode::click, h};
        SetCapture(h);
        return true;
    }
    const Mode mode = handle ? Mode::resize : rotate ? Mode::rotate : Mode::move;
    drag = {mode, h, r->id, dx, dy, r->x, r->y, r->scale, r->overlaps_canvas(v), handle};
    drag.narrow = was && !shift && sel.size() > 1;
    for (int id : sel)
        if (RefImage* m = b->find(id); m && b->shows(*m) && !m->locked) drag.group.push_back({id, m->x, m->y, m->overlaps_canvas(v)});
    const RefFrame f = r->frame(v);
    drag.center_x = f.cx; drag.center_y = f.cy;
    if (handle) {
        double au, av;
        anchor_uv(&au, &av);
        drag.anchor_x = f.cx + (au - 0.5) * f.ax + (av - 0.5) * f.bx;
        drag.anchor_y = f.cy + (au - 0.5) * f.ay + (av - 0.5) * f.by;
        handle_pos(f, handle, &drag.handle_x, &drag.handle_y);
    }
    drag.rot0 = r->rot;
    drag.angle0 = std::atan2(cy - f.cy, cx - f.cx);
    if (!r->keep_low) drag.raised = b->raise(r->id);
    b->touch(b->bounds(*r, v));
    select(*b, v, sel);
    SetCapture(h);
    return true;
}

// Scale the press frame around its screen anchor, including the combined view/ref turn.
void place_scaled(RefImage& r, const sai::View& v, double s) {
    const double k = s / drag.s0;
    double cx, cy;
    r.place_of(v, drag.anchor_x + (drag.center_x - drag.anchor_x) * k, drag.anchor_y + (drag.center_y - drag.anchor_y) * k, &cx, &cy);
    r.scale = s;
    r.set_center(cx, cy);
}

// Scale so the handle follows the pointer (projected on the anchor->handle direction).
double scale_for(const RefImage& r, double px, double py) {
    const double hx = drag.handle_x - drag.anchor_x, hy = drag.handle_y - drag.anchor_y;
    const double t = ((px - drag.anchor_x) * hx + (py - drag.anchor_y) * hy) / (hx * hx + hy * hy);
    return std::max(drag.s0 * t, 8.0 / std::min(r.vis_w(), r.vis_h()));
}

// Move the dragged group by the pointer's offset. Without Ctrl, members off the canvas stay off:
// the group is pushed back out (and pulled flush within the magnet distance) unless the pointer
// went more than the break-in distance past the border, which lets the overlapping members in.
void move_group(Board& b, const sai::View& v, double want_dx, double want_dy, bool free) {
    const double side = std::min(v.doc_w, v.doc_h);
    const double break_in = side * BREAK_IN, magnet = dpi_px(b.hwnd, MAGNET_PX) / sai::view_zoom(v);
    std::vector<RefImage*> refs;
    std::vector<std::pair<double, double>> prev;
    for (auto& m : drag.group) {
        RefImage* r = b.find(m.id);
        refs.push_back(r);
        prev.push_back(r ? std::make_pair(r->x, r->y) : std::make_pair(0.0, 0.0));
    }
    auto shift_all = [&](double ox, double oy) {
        for (size_t i = 0; i < refs.size(); ++i)
            if (refs[i]) {
                const bool pinned = refs[i]->fixed_size;
                refs[i]->x = drag.group[i].x0 + (pinned ? v.m[0] * ox + v.m[2] * oy : ox);
                refs[i]->y = drag.group[i].y0 + (pinned ? v.m[1] * ox + v.m[3] * oy : oy);
            }
    };
    shift_all(want_dx, want_dy);
    if (free) return;
    for (size_t i = 0; i < refs.size(); ++i)  // pinned ones take no part in the border
        if (refs[i] && refs[i]->fixed_size) refs[i] = nullptr;
    for (size_t i = 0; i < refs.size(); ++i)  // left the canvas: the border holds it again
        if (refs[i] && drag.group[i].on_canvas && !refs[i]->overlaps_canvas(v)) drag.group[i].on_canvas = false;
    auto sticky_overlap = [&](size_t i) { return refs[i] && !drag.group[i].on_canvas && refs[i]->overlaps_canvas(v); };

    double ox = want_dx, oy = want_dy;
    bool pushed = false;
    for (int iter = 0; iter < 4; ++iter) {  // push by the member that needs it most, until all are out
        double best_x = 0, best_y = 0;
        for (size_t i = 0; i < refs.size(); ++i) {
            double px, py;
            if (sticky_overlap(i) && push_off_canvas(*refs[i], v, &px, &py) && std::hypot(px, py) > std::hypot(best_x, best_y)) {
                best_x = px; best_y = py;
            }
        }
        if (!best_x && !best_y) break;
        ox += best_x; oy += best_y;
        pushed = true;
        shift_all(ox, oy);
    }
    if (pushed && std::hypot(ox - want_dx, oy - want_dy) > break_in) {
        shift_all(want_dx, want_dy);
        for (size_t i = 0; i < refs.size(); ++i)
            if (refs[i] && refs[i]->overlaps_canvas(v)) drag.group[i].on_canvas = true;
        return;
    }
    for (size_t i = 0; i < refs.size(); ++i) {
        if (!sticky_overlap(i)) continue;
        for (size_t j = 0; j < refs.size(); ++j)  // no way out found: stay where it was
            if (refs[j]) { refs[j]->x = prev[j].first; refs[j]->y = prev[j].second; }
        return;
    }
    if (pushed) return;
    double sx = 0, sy = 0;  // nearest snap of any member
    for (size_t i = 0; i < refs.size(); ++i) {
        double px, py;
        if (refs[i] && !drag.group[i].on_canvas && snap_to_canvas(*refs[i], v, magnet, &px, &py)) {
            if (px && (!sx || std::abs(px) < std::abs(sx))) sx = px;
            if (py && (!sy || std::abs(py) < std::abs(sy))) sy = py;
        }
    }
    if (!sx && !sy) return;
    shift_all(ox + sx, oy + sy);
    for (size_t i = 0; i < refs.size(); ++i)
        if (sticky_overlap(i)) { shift_all(ox, oy); return; }  // the snap would push another one in
}

bool on_move(HWND h, int cx, int cy) {
    if (drag.mode == Mode::none || drag.hwnd != h) return false;
    if (drag.mode == Mode::click || drag.mode == Mode::button) return true;
    if (drag.mode == Mode::crop) {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        sai::View v;
        double dx, dy;
        if (Board* b = locate(h, cx, cy, &v, &dx, &dy)) crop_move(*b, v, cx, cy);
        return true;
    }
    PERF_SCOPE(drag_step);
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    sai::View v;
    double dx, dy;
    Board* b = locate(h, cx, cy, &v, &dx, &dy);
    RefImage* r = b ? b->find(drag.id) : nullptr;
    if (!r || !b->shows(*r)) return true;
    RECT dirty{};
    auto add_bounds = [&] {
        for (auto& m : drag.group)
            if (RefImage* x = b->find(m.id); x && b->shows(*x)) { RECT n = b->outline_bounds(*x, v); UnionRect(&dirty, &dirty, &n); }
        RECT n = b->outline_bounds(*r, v);
        UnionRect(&dirty, &dirty, &n);
    };
    add_bounds();
    // A turned canvas is no box to stick to, and a pinned ref is not on the document at all.
    const bool free = ctrl_down() || b->turned || r->fixed_size;
    const double side = std::min(v.doc_w, v.doc_h);
    const double break_in = side * BREAK_IN;
    if (drag.mode == Mode::rotate) {
        drag.moved = true;
        double deg = drag.rot0 + (std::atan2(cy - drag.center_y, cx - drag.center_x) - drag.angle0) * 180 / 3.14159265358979323846;
        if (key_held(VK_SHIFT)) deg = std::round(deg / 15) * 15;
        r->set_rot(deg);
        r->x = drag.x0;
        r->y = drag.y0;
        if (!free && !drag.on_canvas) b->keep_off_canvas(*r, v);
        else if (drag.on_canvas && !r->overlaps_canvas(v)) drag.on_canvas = false;
    } else if (drag.mode == Mode::move) {
        // Ignore the jitter of a click (a few screen pixels) so clicks never nudge refs.
        const POINT down = sai::to_client(v, drag.down_x, drag.down_y);
        if (!drag.moved && std::abs(cx - down.x) <= 2 && std::abs(cy - down.y) <= 2) return true;
        drag.moved = true;
        move_group(*b, v, dx - drag.down_x, dy - drag.down_y, free);
    } else {
        drag.moved = true;
        const bool sticky = !free && !drag.on_canvas;
        const double want = scale_for(*r, cx, cy);
        place_scaled(*r, v, want);
        if (sticky && r->overlaps_canvas(v)) {
            // Largest scale between the original and the requested one that stays off the canvas.
            double lo = 0, hi = 1;
            for (int i = 0; i < 24; ++i) {
                const double mid = (lo + hi) / 2;
                place_scaled(*r, v, drag.s0 + (want - drag.s0) * mid);
                (r->overlaps_canvas(v) ? hi : lo) = mid;
            }
            // How far the dragged handle lags behind the pointer because of the border, in doc units.
            const double s = drag.s0 + (want - drag.s0) * lo;
            const double lag = std::hypot(drag.handle_x - drag.anchor_x, drag.handle_y - drag.anchor_y) * std::abs(want - s) / drag.s0 / sai::view_zoom(v);
            if (lag > break_in) drag.on_canvas = true;
            else place_scaled(*r, v, s);
        } else if (drag.on_canvas && !r->overlaps_canvas(v)) {
            drag.on_canvas = false;
        }
    }
    add_bounds();
    b->touch(dirty);
    b->redraw(dirty);
    return true;
}

// The drag is over, by release or by losing the capture: what it changed counts either way.
void commit_drag(HWND h) {
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    Board* b = board_for(h);
    if (!b) return;
    if (drag.moved || drag.raised) {
        b->edited();
        b->changed();  // other views of the document
    }
    sai::View v;
    if (drag.narrow && !drag.moved && b->ref_view(&v)) select(*b, v, {drag.id});
}

bool on_up(HWND h) {
    if (drag.mode == Mode::none || drag.hwnd != h) return false;
    if (drag.mode == Mode::button) PostMessageW(h, WM_RB_MENU, WPARAM(drag.id), 0);
    commit_drag(h);
    drag.mode = Mode::none;
    ReleaseCapture();
    return true;
}

// A double click must start with a completed, unmoved plain click on this same ref's body.
// Do not rely on the host class having CS_DBLCLKS: both native and ordinary downs enter here.
bool plain_mouse(WPARAM keys) {
    return !(keys & (MK_CONTROL | MK_SHIFT | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)) &&
           !key_held(VK_CONTROL) && !key_held(VK_SHIFT) && !key_held(VK_MENU) && !key_held(VK_SPACE) && !sai_owns_input();
}

bool mouse_down(HWND h, WPARAM keys, int cx, int cy) {
    if (swallow_mouse_up == h) return true;  // duplicate native notification before the same release
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    const MouseClick previous = mouse_click;
    mouse_click = {}; mouse_press = {};
    sai::View v;
    double dx, dy;
    Board* b = locate(h, cx, cy, &v, &dx, &dy);
    RefImage* r = nullptr;
    if (b && plain_mouse(keys) && !b->crop_id && !b->doc->previewing && !button_at(*b, v, {cx, cy})) {
        RefImage* handle_ref = nullptr;
        if (!handle_at(h, *b, v, {cx, cy}, &handle_ref) && !rotate_at(h, *b, v, {cx, cy}, dx, dy))
            r = b->hit(v, cx, cy);
        if (r && r->locked) r = nullptr;
    }
    const DWORD now = DWORD(GetMessageTime());  // event time, not when a queued input is processed
    const int w = GetSystemMetrics(SM_CXDOUBLECLK), height = GetSystemMetrics(SM_CYDOUBLECLK);
    const RECT range{previous.point.x - w / 2, previous.point.y - height / 2,
                     previous.point.x + (w + 1) / 2, previous.point.y + (height + 1) / 2};
    if (r && previous.hwnd == h && previous.id == r->id &&
        now - previous.at <= GetDoubleClickTime() && PtInRect(&range, {cx, cy})) {
        const int id = r->id;
        drag = {};  // no member of the removed ref may survive until a move/up/capture callback
        swallow_mouse_up = h;
        SetCapture(h);  // capture just this release, including when it occurs outside the canvas
        for (auto& [window, other] : boards)
            if (other->doc == b->doc && other->hover_id == id) other->hover_id = 0;
        b->remove(id);  // existing single-ID dirty/shared-view/persistence path, never all selected
        return true;
    }
    const bool handled = on_down(h, cx, cy);
    if (r && handled && drag.mode == Mode::move && drag.id == r->id)
        mouse_press = {h, r->id, {cx, cy}, now};
    return handled;
}

bool mouse_up(HWND h, WPARAM keys, int cx, int cy) {
    if (swallow_mouse_up == h) {
        swallow_mouse_up = nullptr; mouse_click = {}; mouse_press = {}; drag = {};
        if (GetCapture() == h) ReleaseCapture();
        return true;
    }
    const MouseClick press = mouse_press;
    const bool click = press.hwnd == h && drag.hwnd == h && drag.mode == Mode::move &&
                       drag.id == press.id && !drag.moved && std::abs(cx - press.point.x) <= 2 &&
                       std::abs(cy - press.point.y) <= 2 && plain_mouse(keys);
    const bool handled = on_up(h);
    mouse_press = {};
    mouse_click = click ? press : MouseClick{};
    return handled;
}

POINT pointer_client(HWND h, LPARAM lp) {
    POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};  // WM_POINTER* carry screen coordinates
    ScreenToClient(h, &p);
    return p;
}

#ifdef REFBOARD_PROBE
std::atomic<int> pointer_msgs{0}, pointer_hits{0};
#endif

LRESULT CALLBACK canvas_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    auto orig = reinterpret_cast<WNDPROC>(GetPropW(h, PROP));
#ifdef REFBOARD_PROBE
    if (m >= WM_POINTERUPDATE && m <= WM_POINTERUP) ++pointer_msgs;
#endif
    switch (m) {
    case WM_RB_INIT:
        install_management(h);
        return 0;
    case WM_COMMAND:
        if(lp&&HWND(lp)==GetDlgItem(h,MANAGEMENT_BUTTON)&&LOWORD(wp)==MANAGEMENT_BUTTON&&HIWORD(wp)==BN_CLICKED){show_management(h);return 0;}
        break;
    case WM_SIZE:
        position_management(h);
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        cancel_menu_hover(h);
        if (mouse_down(h, wp, GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) { apply_cursor(h, GET_X_LPARAM(lp), GET_Y_LPARAM(lp)); return 0; }
        break;
    case WM_MOUSEMOVE:
        if (on_move(h, GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) { apply_cursor(h, GET_X_LPARAM(lp), GET_Y_LPARAM(lp)); return 0; }
        {
            const LRESULT r = CallWindowProcW(orig, h, m, wp, lp);
            if (!(wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON))) {
                if (tracking_leave_hwnd != h) {
                    TRACKMOUSEEVENT tracking{sizeof tracking, TME_LEAVE, h, 0};
                    if (TrackMouseEvent(&tracking)) tracking_leave_hwnd = h;
                }
                update_hover(h, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            }
            apply_cursor(h, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return r;
        }
    case WM_MOUSELEAVE:
        if (tracking_leave_hwnd == h) tracking_leave_hwnd = nullptr;
        clear_hover(h);
        break;
    case WM_POINTERLEAVE:
    case WM_KILLFOCUS:
        clear_hover(h);
        break;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) clear_hover(h);
        break;
    case WM_ACTIVATEAPP:
        if (!wp) clear_hover(h);
        break;
    case WM_LBUTTONUP:
        if (mouse_up(h, wp, GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) return 0;
        break;
    case WM_POINTERDOWN: {
        cancel_menu_hover(h);
        mouse_click = {}; mouse_press = {};
        // Only the tip / left button grabs refs; the pen's side button (often right click, i.e.
        // the eyedropper) and other buttons stay SAI's.
        if (!IS_POINTER_FIRSTBUTTON_WPARAM(wp) || IS_POINTER_SECONDBUTTON_WPARAM(wp) || IS_POINTER_THIRDBUTTON_WPARAM(wp)) break;
        const POINT p = pointer_client(h, lp);
#ifdef REFBOARD_PROBE
        if (on_down(h, p.x, p.y)) { ++pointer_hits; return 0; }
#else
        if (on_down(h, p.x, p.y)) return 0;
#endif
        break;
    }
    case WM_POINTERUPDATE: {
        const POINT p = pointer_client(h, lp);
        if (on_move(h, p.x, p.y)) { apply_cursor(h, p.x, p.y); return 0; }
        const LRESULT r = CallWindowProcW(orig, h, m, wp, lp);
        const bool hovering = !IS_POINTER_INCONTACT_WPARAM(wp);
        if (hovering) update_hover(h, p.x, p.y);  // the pen hovering
        apply_cursor(h, p.x, p.y, !hovering);
        return r;
    }
    case WM_POINTERUP:
        if (on_up(h)) return 0;
        break;
    case WM_RB_OPEN:
        open_refs_dialog(h);
        return 0;
    case WM_RB_PICK_CURSOR: {
        POINT p = pointer_pos();
        if (GetTickCount() - DWORD(wp) >= PICK_CURSOR_MS || p.x != GET_X_LPARAM(lp) ||
            p.y != GET_Y_LPARAM(lp) || WindowFromPoint(p) != h) return 0;
        ScreenToClient(h, &p);
        if (!SetTimer(h, PICK_CURSOR_TIMER, PICK_CURSOR_MS, nullptr)) return 0;
        pick_cursor_window = h;
        pick_cursor_point = p;
        pick_cursor_at = GetTickCount();
        apply_cursor(h, p.x, p.y, true);
        return 0;
    }
    case WM_RB_MENU: {
        cancel_menu_hover(h);
        if (ref_menu_open) return 0;
#ifdef REFBOARD_PROBE
        down_log[6]++;
#endif
        const int id = int(wp);
        ref_menu_open = true;
        menu_hover_suppressed_hwnd = h;
        menu_hover_suppressed_id = id;
        show_ref_menu(h, id);
        ref_menu_open = false;
        if (!pointer_over_menu_button(h, id)) cancel_menu_hover(h, true);
        return 0;
    }
    case WM_PAINT: {
        // Refs missing from what this paint put on the window (see Board::repair).
        HRGN updated = CreateRectRgn(0, 0, 0, 0);
        const bool any = updated && GetUpdateRgn(h, updated, FALSE) > NULLREGION;
        Board* b = nullptr;
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            b = board_for(h);
            if (b) { b->painting = true; b->painted.clear(); }
        }
        const LRESULT r = CallWindowProcW(orig, h, m, wp, lp);
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            if (Board* now = board_for(h); now && now == b) {
                now->painting = false;
                if (any) now->repair(updated);
            }
        }
        if (updated) DeleteObject(updated);
        return r;
    }
    case WM_RB_NOTICE: {
        std::unique_ptr<std::wstring> file(reinterpret_cast<std::wstring*>(lp));
#ifndef REFBOARD_PROBE
        const std::wstring text = wp == NOTICE_DEFERRED_MOVE
            ? L"上次安排的参考图资料库搬迁暂未开始：\n" + *file + L"\n\n原因：启动时检测到后台还有另一个 SAI2 进程未完全退出。\n请保存画稿并完全关闭所有 SAI2 窗口后再重新打开。"
            : wp == NOTICE_IMAGE_FAILED
            ? *file
            : wp == NOTICE_RECOVERY
            ? L"参考资料尚未保存成功，恢复副本位置：\n" + *file + L"\n\n请在参考图右上角“⋯ → 参考图备份与找回 → 按作品查看历史并找回参考图”中找回。原资料保留。"
            : L"参考资料无法完整载入，原数据保留：\n" + *file + L"\n\n请在参考图右上角“⋯ → 参考图备份与找回”中查看保存位置或找回历史参考图。";
        MessageBoxW(GetAncestor(h, GA_ROOT), text.c_str(), L"SAI2 参考图板", MB_OK | MB_ICONWARNING);
#endif
        return 0;
    }
#ifdef REFBOARD_PROBE
    case WM_APP + 0x354:  // probe: run a function on SAI's UI thread
        reinterpret_cast<void (*)(LPARAM)>(wp)(lp);
        return 0;
#endif
    case WM_TIMER:
        if (wp == MENU_HOVER_TIMER) {
            KillTimer(h, wp);
            if (menu_hover_hwnd != h || !menu_hover_id) return 0;
            const int id = menu_hover_id;
            menu_hover_hwnd = nullptr;
            menu_hover_id = 0;
            const HWND root = GetAncestor(h, GA_ROOT);
            if (menu_hover_input_idle() && GetActiveWindow() == root && IsWindowVisible(root) &&
                pointer_over_menu_button(h, id)) {
                menu_hover_suppressed_hwnd = h;
                menu_hover_suppressed_id = id;
                PostMessageW(h, WM_RB_MENU, WPARAM(id), 0);
            }
            return 0;
        }
        if (wp == PICK_CURSOR_TIMER) {
            KillTimer(h, wp);
            if (pick_cursor_window == h) {
                pick_cursor_window = nullptr;
                if (WindowFromPoint(pointer_pos()) == h)
                    SendMessageW(h, WM_SETCURSOR, WPARAM(h), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
            }
            return 0;
        }
        if (wp == Board::REFINE_TIMER) {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            if (Board* b = board_for(h)) b->refine();
            else KillTimer(h, wp);
            return 0;
        }
        break;
    case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
        cancel_menu_hover(h);
        mouse_click = {}; mouse_press = {};
        break;
    case WM_CANCELMODE:
        cancel_menu_hover(h);
        if (mouse_click.hwnd == h) mouse_click = {};
        if (mouse_press.hwnd == h) mouse_press = {};
        if (swallow_mouse_up == h) swallow_mouse_up = nullptr;
        break;
    case WM_CAPTURECHANGED:
        if (HWND(lp) != h && swallow_mouse_up == h) swallow_mouse_up = nullptr;
        if (drag.hwnd == h && HWND(lp) != h && drag.mode != Mode::none) {
            mouse_click = {}; mouse_press = {};
            if (drag.mode != Mode::button) commit_drag(h);
            drag.mode = Mode::none;
        }
        break;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(h, &p);
            if (apply_cursor(h, p.x, p.y)) return TRUE;
        }
        break;
    case WM_DESTROY: {
        cancel_menu_hover(h, true);
        if (mouse_click.hwnd == h) mouse_click = {};
        if (mouse_press.hwnd == h) mouse_press = {};
        if (swallow_mouse_up == h) swallow_mouse_up = nullptr;
        if (drag.hwnd == h) drag = {};
        // SAI's objects for this view still exist: the last chance to read the document's path.
        Board* last = nullptr;
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            if (Board* b = board_for(h)) {
                cancel_crop(*b);
                if (std::none_of(boards.begin(), boards.end(), [&](auto& o) { return o.first != h && o.second->doc == b->doc; })) last = b;
            }
        }
        if (last) {  // nothing will look at this document again
            std::wstring problem;
            if (!flush_refs(*last, &problem)) {
#if !defined(REFBOARD_PROBE) && !defined(REFBOARD_TEST)
                const std::wstring text = problem == L"-" ? L"最新参考改动没能保存，恢复副本也无法写入。请检查磁盘空间和用户资料库权限。"
                    : L"最新参考改动没能提交到资料库，已保留恢复副本：\n" + problem + L"\n\n请在参考图右上角“⋯ → 参考图备份与找回 → 按作品查看历史并找回参考图”中找回。";
                MessageBoxW(nullptr, text.c_str(), L"SAI2 参考图板", MB_OK | MB_ICONWARNING | MB_TASKMODAL | MB_TOPMOST);
#endif
            }
        }
        break;
    }
    case WM_NCDESTROY: {
        cancel_menu_hover(h, true);
        if (pick_cursor_window == h) pick_cursor_window = nullptr;
        if (tracking_leave_hwnd == h) tracking_leave_hwnd = nullptr;
        SetWindowLongPtrW(h, GWLP_WNDPROC, LONG_PTR(orig));
        RemovePropW(h, PROP);
        std::unique_ptr<Board> closing;
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            auto it = boards.find(h);
            if (it != boards.end()) {
                cancel_crop(*it->second);  // normally done at WM_DESTROY
            }
            if (it != boards.end()) { closing = std::move(it->second); boards.erase(it); }
        }
        break;
    }
    }
    return CallWindowProcW(orig, h, m, wp, lp);
}

}  // namespace

#ifdef REFBOARD_PROBE
int probe_pointer_stats(int which) { return which < 0 ? down_log[-which - 1] : which ? pointer_hits.load() : pointer_msgs.load(); }
#endif

bool crop_active() { return crop_edit.hwnd != nullptr; }

void cancel_crop(Board& b) {
    if (!b.crop_id) return;
    sai::View v{};
    finish_crop(b, v, false);
}

bool start_crop(Board& b, int id) {
    RefImage* r = b.find(id);
    sai::View v;
    if (!r || !b.shows(*r) || r->locked || b.crop_id || crop_active() || !b.ref_view(&v)) return false;
    crop_edit = {b.hwnd, id};
    memcpy(crop_edit.old_crop, r->crop, sizeof r->crop);
    crop_edit.old_x = r->x;
    crop_edit.old_y = r->y;
    const double box[4] = {double(r->crop_l()), double(r->crop_t()), double(r->crop_r()), double(r->crop_b())};
    memcpy(b.crop_box, box, sizeof box);
    r->set_crop(0, 0, r->w, r->h, v);  // the whole image, its pixels staying where they are
    b.crop_id = id;
    b.doc->previewing = true;  // what the crop shows must not reach the file
    b.hover_id = 0;
    b.selected = {id};
    b.changed();
    return true;
}

bool crop_key(int vk) {
    if (!crop_edit.hwnd || (vk != VK_RETURN && vk != VK_ESCAPE)) return false;
    Board* b = board_for(crop_edit.hwnd);
    if (!b) { crop_edit.hwnd = nullptr; return false; }
    sai::View v;
    if (vk == VK_RETURN && b->ref_view(&v)) finish_crop(*b, v, true);
    else cancel_crop(*b);  // without a view there is nothing to apply it against
    return true;
}

void install_input(HWND canvas) {
    if (!GetPropW(canvas, PROP)) {
        SetPropW(canvas, PROP, reinterpret_cast<HANDLE>(GetWindowLongPtrW(canvas, GWLP_WNDPROC)));
        SetWindowLongPtrW(canvas, GWLP_WNDPROC, LONG_PTR(canvas_proc));
    }
    PostMessageW(canvas,WM_RB_INIT,0,0);
}

bool key_held(int vk) {
    if ((vk == VK_CONTROL && (sim_keys & 1)) || (vk == VK_SHIFT && (sim_keys & 2))) return true;
    return GetKeyState(vk) < 0;
}

POINT pointer_pos() {
    POINT p;
    if (sim_pointer_on) return sim_pointer;
    GetCursorPos(&p);
    return p;
}

void refresh_ref_cursor() {
    POINT p = pointer_pos();
    HWND h = WindowFromPoint(p);
    DWORD process = 0;
    if (!h || !GetWindowThreadProcessId(h, &process) || process != GetCurrentProcessId()) return;
    RECT client{};
    if (GetPropW(h, PROP) && GetClientRect(h, &client) && ScreenToClient(h, &p) && PtInRect(&client, p))
        PostMessageW(h, WM_SETCURSOR, WPARAM(h), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}

void set_sim_keys(int mask) { sim_keys = mask; }
void set_sim_pointer(const POINT* p) {
    if (p) sim_pointer = *p;
    sim_pointer_on = p != nullptr;
}
