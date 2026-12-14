// The menu behind a ref's "..." button. Commands work on all selected refs; locked refs skip
// anything that would move or reshape them.
#include <windows.h>
#include <string.h>
#include <algorithm>
#include <cmath>
#include "board.h"
#include "input.h"
#include "management.h"
#include "refsfile.h"

namespace {

enum {
    CMD_FLIP_H = 1, CMD_FLIP_V, CMD_ROT_LEFT, CMD_ROT_RIGHT, CMD_ROT_RESET, CMD_CROP, CMD_CROP_RESET,
    CMD_OPACITY_100, CMD_OPACITY_75, CMD_OPACITY_50, CMD_OPACITY_25, CMD_LOCK,
    CMD_COPY = 15, CMD_RESET_ALL, CMD_DELETE, CMD_FIXED_SIZE, CMD_ALL_FIXED, CMD_ALL_FREE
};

// Must be checked while boards_lock is held, just like finish_load's merge/loaded update.
bool board_mode_ready(const Board& b) {
    if (b.doc->loading) return false;
    if (b.loaded) return true;
    if (is_project_path(b.doc->path)) return false;  // a known sidecar is still waiting/retrying
    // New untitled boards have nothing to load, and neither has a document that is only an image
    // (exported PNG ...: no sidecar is ever read for it). The cached path can also be empty before
    // sync_once notices an already named document, so always consult the live host here.
    const uintptr_t document = sai::view_doc(b.view_obj);
    return document && !is_project_path(sai::doc_path(document));
}

std::vector<RefImage*> targets(Board& b) {
    std::vector<RefImage*> out;
    for (auto& r : b.refs)  // stacking order, so restacking keeps the selection's own order
        if (b.shows(*r) && b.is_selected(r->id)) out.push_back(r.get());
    return out;
}

// A turn must not push a ref that was off the canvas onto it.
void turn(Board& b, RefImage& r, const sai::View& v, double deg) {
    const bool on = r.overlaps_canvas(v);
    r.set_rot(deg);
    if (!on && !b.turned && !r.fixed_size) b.keep_off_canvas(r, v);
}

// What the ref shows, without its opacity: crop, flip and rotation applied.
bool shown_pixels(const RefImage& r, std::vector<uint32_t>* out, int* w, int* h) {
    std::vector<uint32_t> src;
    if (!ref_pixels(r, &src)) return false;
    const int vw = r.vis_w(), vh = r.vis_h();
    *w = std::max(1, int(std::ceil(std::abs(r.cos_r) * vw + std::abs(r.sin_r) * vh - 1e-6)));
    *h = std::max(1, int(std::ceil(std::abs(r.sin_r) * vw + std::abs(r.cos_r) * vh - 1e-6)));
    out->assign(size_t(*w) * *h, 0);
    for (int y = 0; y < *h; ++y)
        for (int x = 0; x < *w; ++x) {
            const double dx = x + 0.5 - *w / 2.0, dy = y + 0.5 - *h / 2.0;
            const double s = (dx * r.cos_r + dy * r.sin_r) / vw, t = (-dx * r.sin_r + dy * r.cos_r) / vh;
            if (!RefImage::inside(s, t)) continue;
            double iu, iv;
            r.image_at(s, t, &iu, &iv);
            const int u = std::clamp(int(iu), 0, r.w - 1), v = std::clamp(int(iv), 0, r.h - 1);
            (*out)[size_t(y) * *w + x] = src[size_t(v) * r.w + u];
        }
    return true;
}

HGLOBAL make_global(const void* a, size_t an, const void* b, size_t bn) {
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, an + bn);
    if (!g) return nullptr;
    auto* p = static_cast<char*>(GlobalLock(g));
    if (!p) { GlobalFree(g); return nullptr; }
    memcpy(p, a, an);
    if (bn) memcpy(p + an, b, bn);
    GlobalUnlock(g);
    return g;
}

// PNG for programs that keep transparency, a plain DIB flattened on white for everything else.
bool copy_image(const RefImage& r, HWND owner) {
    std::vector<uint32_t> px;
    int w, h;
    if (!shown_pixels(r, &px, &w, &h)) return false;
    std::string err;
    auto png = image_from_pixels(w, h, px.data(), &err);
    std::vector<uint32_t> flat(px.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const uint32_t c = px[size_t(y) * w + x];
            const unsigned a = c >> 24, ia = 255 - a;
            auto ch = [&](int s) { return ((((c >> s) & 255) * a + 255 * ia + 127) / 255) << s; };
            flat[size_t(h - 1 - y) * w + x] = 0xff000000u | ch(16) | ch(8) | ch(0);  // bottom-up: not every program reads top-down DIBs
        }
    BITMAPINFOHEADER bi{sizeof bi, w, h, 1, 32, BI_RGB};
    // Everything ready before the clipboard's old contents are given up.
    HGLOBAL dib = make_global(&bi, sizeof bi, flat.data(), flat.size() * 4);
    HGLOBAL pic = png && png->encoded ? make_global(png->encoded->data(), png->encoded->size(), nullptr, 0) : nullptr;
    if (!dib && !pic) return false;
    if (!OpenClipboard(owner)) {
        if (dib) GlobalFree(dib);
        if (pic) GlobalFree(pic);
        return false;
    }
    EmptyClipboard();
    bool any = false;
    if (dib) {
        if (SetClipboardData(CF_DIB, dib)) any = true;
        else GlobalFree(dib);
    }
    if (pic) {
        if (SetClipboardData(RegisterClipboardFormatW(L"PNG"), pic)) any = true;
        else GlobalFree(pic);
    }
    CloseClipboard();
    return any;
}

}  // namespace

void run_ref_command(Board& b, int cmd) {
    // IDs 13/14 belonged to removed stacking commands. Keep them inert (also for old probes).
    if (cmd < CMD_FLIP_H || cmd > CMD_ALL_FREE || cmd == 13 || cmd == 14) return;
    if (b.floating && (cmd == CMD_FIXED_SIZE || cmd == CMD_ALL_FIXED || cmd == CMD_ALL_FREE)) return;
    if ((cmd == CMD_ALL_FIXED || cmd == CMD_ALL_FREE) && !board_mode_ready(b)) return;
    sai::View v;
    if (!b.ref_view(&v)) return;
    if (cmd == CMD_ALL_FIXED || cmd == CMD_ALL_FREE) {
        const bool on = cmd == CMD_ALL_FIXED;
        if (!save_default_fixed_size(on)) {
            MessageBoxW(b.hwnd, L"无法保存参考图板默认模式，请检查用户目录是否可写。", L"参考图板", MB_OK | MB_ICONWARNING);
            return;
        }
        // Views of the same document share the image data, including a temporary crop preview.
        for (auto& entry : boards) {
            auto& view = entry.second;
            if (view->doc != b.doc) continue;
            cancel_crop(*view);
            if (on && view->floating) view->hover_id = 0;
        }
        cancel_crop(b);
        for (auto& r : b.refs) r->set_fixed_size(on, v);
        b.edited(); b.changed();
        return;
    }
    std::vector<RefImage*> list = targets(b);
    if (list.empty()) return;
    const bool any_free = std::any_of(list.begin(), list.end(), [](RefImage* r) { return !r->locked; });
    switch (cmd) {
    case CMD_CROP:
        if (list.size() == 1) start_crop(b, list[0]->id);
        return;
    case CMD_COPY:
        copy_image(*list.back(), b.hwnd);
        return;
    case CMD_DELETE:
        b.remove_selected();
        return;
    case CMD_LOCK:
        for (RefImage* r : list) r->locked = any_free;
        break;
    case CMD_FIXED_SIZE: {
        const bool on = std::any_of(list.begin(), list.end(), [](RefImage* r) { return !r->fixed_size; });
        for (RefImage* r : list) {
            if (r->locked) continue;
            for (auto& entry : boards) {
                auto& view = entry.second;
                if (view->doc != b.doc) continue;
                if (view->crop_id == r->id) cancel_crop(*view);
                if (on && view->floating && view->hover_id == r->id) view->hover_id = 0;
            }
            r->set_fixed_size(on, v);
        }
        break;
    }
    case CMD_OPACITY_100: case CMD_OPACITY_75: case CMD_OPACITY_50: case CMD_OPACITY_25: {
        static const uint8_t VALUE[4] = {255, 191, 128, 64};
        for (RefImage* r : list) r->opacity = VALUE[cmd - CMD_OPACITY_100];
        break;
    }
    default:
        for (RefImage* r : list) {
            if (r->locked) continue;
            switch (cmd) {
            case CMD_FLIP_H: r->flip_h = !r->flip_h; break;
            case CMD_FLIP_V: r->flip_v = !r->flip_v; break;
            case CMD_ROT_LEFT: turn(b, *r, v, r->rot - 90); break;
            case CMD_ROT_RIGHT: turn(b, *r, v, r->rot + 90); break;
            case CMD_ROT_RESET: turn(b, *r, v, 0); break;
            case CMD_CROP_RESET: r->set_crop(0, 0, r->w, r->h, v); break;
            case CMD_RESET_ALL:
                r->flip_h = r->flip_v = false;
                r->opacity = 255;
                r->set_crop(0, 0, r->w, r->h, v);
                turn(b, *r, v, 0);
                break;
            }
        }
    }
    b.edited();
    b.changed();
}

void show_ref_menu(HWND canvas, int id) {
    HMENU menu = CreatePopupMenu(), alpha = CreatePopupMenu(), transform = CreatePopupMenu();
    POINT at{};
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(canvas);
        RefImage* r = b ? b->find(id) : nullptr;
        sai::View v;
        if (!r || !b->shows(*r) || !b->ref_view(&v)) { DestroyMenu(transform); DestroyMenu(alpha); DestroyMenu(menu); return; }
        if (!b->is_selected(id)) { b->selected = {id}; b->touch({}); b->changed(); }
        RECT btn{};
        b->button_rect(*r, v, &btn);
        at = {btn.left, btn.bottom};
        ClientToScreen(canvas, &at);
        const std::vector<RefImage*> list = targets(*b);
        const bool any_free = std::any_of(list.begin(), list.end(), [](RefImage* x) { return !x->locked; });
        const bool any_cropped = std::any_of(list.begin(), list.end(), [](RefImage* x) { return x->cropped(); });
        const UINT edit = any_free ? MF_STRING : MF_STRING | MF_GRAYED;
        AppendMenuW(menu, list.size() == 1 && any_free ? MF_STRING : MF_STRING | MF_GRAYED, CMD_CROP, L"裁剪");
        AppendMenuW(menu, any_free && any_cropped ? MF_STRING : MF_STRING | MF_GRAYED, CMD_CROP_RESET, L"重置裁剪");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        const wchar_t* names[4] = {L"100%", L"75%", L"50%", L"25%"};
        static const uint8_t VALUE[4] = {255, 191, 128, 64};
        for (int i = 0; i < 4; ++i)
            AppendMenuW(alpha, MF_STRING | (list.size() == 1 && list[0]->opacity == VALUE[i] ? MF_CHECKED : 0), CMD_OPACITY_100 + i, names[i]);
        if (!AppendMenuW(menu, MF_POPUP, UINT_PTR(alpha), L"透明度")) { DestroyMenu(alpha); alpha = nullptr; }
        AppendMenuW(menu, MF_STRING | (any_free ? 0 : MF_CHECKED), CMD_LOCK, L"锁定");
        if (b->floating) {
            AppendMenuW(menu, MF_STRING | MF_GRAYED, CMD_FIXED_SIZE, L"固定在屏幕上");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING | MF_GRAYED, CMD_ALL_FIXED, L"全部固定在屏幕");
            AppendMenuW(menu, MF_STRING | MF_GRAYED, CMD_ALL_FREE, L"全部不固定在屏幕");
            AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"屏幕固定模式请在主画布视图切换");
        } else {
            const bool all_fixed = std::all_of(list.begin(), list.end(), [](RefImage* x) { return x->fixed_size; });
            AppendMenuW(menu, edit | (all_fixed ? MF_CHECKED : 0), CMD_FIXED_SIZE, L"固定在屏幕上");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            const bool ready = board_mode_ready(*b);
            const bool board_fixed = ready && std::all_of(b->refs.begin(), b->refs.end(), [](auto& x) { return x->fixed_size; });
            const bool board_free = ready && std::all_of(b->refs.begin(), b->refs.end(), [](auto& x) { return !x->fixed_size; });
            const UINT board_mode = MF_STRING | (ready ? 0 : MF_GRAYED);
            AppendMenuW(menu, board_mode | (board_fixed ? MF_CHECKED : 0), CMD_ALL_FIXED, L"全部固定在屏幕");
            AppendMenuW(menu, board_mode | (board_free ? MF_CHECKED : 0), CMD_ALL_FREE, L"全部不固定在屏幕");
            AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, default_fixed_size() ? L"新增/粘贴默认：固定在屏幕" : L"新增/粘贴默认：不固定在屏幕");
            if (!ready) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"参考图载入完成后可切换全板模式");
            if (ready && !board_fixed && !board_free) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"当前图片：混合固定状态");
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(transform, edit, CMD_FLIP_H, L"水平翻转");
        AppendMenuW(transform, edit, CMD_FLIP_V, L"垂直翻转");
        AppendMenuW(transform, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(transform, edit, CMD_ROT_LEFT, L"向左旋转 90°");
        AppendMenuW(transform, edit, CMD_ROT_RIGHT, L"向右旋转 90°");
        AppendMenuW(transform, edit, CMD_ROT_RESET, L"重置旋转");
        if (!AppendMenuW(menu, MF_POPUP, UINT_PTR(transform), L"翻转与旋转")) { DestroyMenu(transform); transform = nullptr; }
        AppendMenuW(menu, MF_STRING, CMD_COPY, L"复制图片到剪贴板");
        AppendMenuW(menu, edit, CMD_RESET_ALL, L"全部重置");
        AppendMenuW(menu, edit, CMD_DELETE, L"删除");
        if (HMENU manage = management_menu()) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            if (!AppendMenuW(menu, MF_POPUP, UINT_PTR(manage), L"参考图备份与找回")) DestroyMenu(manage);
        }
    }
    // Modal: the lock must not be held meanwhile, repaints and saving go on.
    const int cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN, at.x, at.y, canvas, nullptr);
    DestroyMenu(menu);
    if (!cmd) return;
    if (is_management_command(cmd)) {
        run_management_command(canvas, cmd);
        return;
    }
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    if (Board* b = board_for(canvas)) run_ref_command(*b, cmd);
}
