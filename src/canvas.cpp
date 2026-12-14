// Refs follow SAI's canvas commands: canvas size, image size, crop to selection, rotate canvas.
// SAI runs all of them through one routine (sai::host->run_operation: document, operation).
// Instead of hooking run_operation itself (which other plugins such as sai2-toolkit validate byte-for-byte
// to detect CanvasResize.submit), we decode that verified 51-byte submit stub to obtain its worker
// pointer and inner modal runner (modal_run), and hook modal_run only when invoked with that worker.
// That keeps sai2-toolkit's canvas_resize.submit signature intact so "自由调整画布" keeps working,
// and lets refs follow sai2-toolkit's canvas resize too.
// When the document's size then changes we know where the old canvas went in the new
// one. Each ref moves per axis:
//   - entirely before the canvas (left / above): unchanged, keeps its gap to that edge
//   - entirely after it (right / below): moves with that edge
//   - across the canvas on that axis: moves with the artwork
// So refs off the canvas keep their place next to it and refs on it stay over the same artwork
// (rotating the canvas turns the positions of refs on it with the artwork; refs stay upright).
// Flipping the canvas leaves refs where they are.
// Every change is recorded with the placements before and after it; when the size later changes
// back (undo) or forward again (redo), the refs get those placements back.
#include "canvas.h"
#include <string.h>
#include <algorithm>
#include "board.h"
#include "input.h"
#include "perf.h"
#include "sai.h"

namespace {

const unsigned char MODAL_PROLOGUE[15] = {
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7c, 0x24, 0x18};
// Operation: +0x04 / +0x08 new width / height, +0x18 type.
// Type 7 image size (resampled), 8 canvas size with +0x1c / +0x20 = position of the old canvas in
// the new one, 9 flip / rotate canvas with +0x28 mode (0 / 1 flip, 2 counterclockwise, 3 clockwise),
// 10 crop to the selection bounds.
enum { OP_IMAGE_SIZE = 7, OP_CANVAS_SIZE = 8, OP_FLIP_ROTATE = 9, OP_CROP = 10 };
enum { ROT_CCW = 2, ROT_CW = 3 };
constexpr size_t MAX_HISTORY = 64;

// The command SAI is running: the document size it leads to and how the old canvas maps into it.
struct Pending {
    uintptr_t doc;
    int w, h;
    double ox, oy, kx, ky;
    int rot;
} pending;

using ModalRunFn = uintptr_t (*)(void*, void*, void*, void*, const unsigned char*, uintptr_t);
ModalRunFn original_modal;
void* canvas_worker;

bool decode_canvas_submit(uintptr_t submit_addr, const unsigned char* code, size_t len,
                          uintptr_t* worker_out, uintptr_t* modal_out) {
    static const unsigned char HEAD[20] = {
        0x48, 0x83, 0xec, 0x38, 0x4c, 0x8b, 0xc9, 0xc7, 0x44, 0x24,
        0x28, 0x00, 0x00, 0x00, 0x00, 0x48, 0x89, 0x54, 0x24, 0x20};
    static const unsigned char TAIL[5] = {0x48, 0x83, 0xc4, 0x38, 0xc3};
    if (!code || len < 51) return false;
    if (memcmp(code, HEAD, sizeof HEAD) != 0) return false;
    if (code[20] != 0x48 || code[21] != 0x8d || code[22] != 0x15) return false;
    if (code[27] != 0x4c || code[28] != 0x8d || code[29] != 0x05) return false;
    if (code[34] != 0x48 || code[35] != 0x8d || code[36] != 0x0d) return false;
    if (code[41] != 0xe8) return false;
    if (memcmp(code + 46, TAIL, sizeof TAIL) != 0) return false;
    int32_t worker_disp = 0, modal_disp = 0;
    memcpy(&worker_disp, code + 37, sizeof worker_disp);
    memcpy(&modal_disp, code + 42, sizeof modal_disp);
    *worker_out = submit_addr + 41 + intptr_t(worker_disp);
    *modal_out = submit_addr + 46 + intptr_t(modal_disp);
    return true;
}

int field(const unsigned char* op, size_t off) {
    int v;
    memcpy(&v, op + off, 4);
    return v;
}

// New position of a ref's [lo, lo + len) on one axis.
double map_axis(double lo, double len, double old_size, double new_size, double o, double k) {
    if (lo + len <= 0) return lo;
    if (lo >= old_size) return lo + new_size - old_size;
    return o + lo * k;
}

std::vector<Placement> placements(const Board& b) {
    std::vector<Placement> out;
    for (auto& r : b.refs) out.push_back({r->id, r->x, r->y, r->scale});
    return out;
}

void put_back(Board& b, const std::vector<Placement>& ps) {
    for (auto& p : ps)
        if (RefImage* r = b.find(p.id); r && !r->fixed_size) { r->x = p.x; r->y = p.y; r->scale = p.scale; }
}

// Carry placements across one recorded change, forward (redo) or backward (undo). A ref still
// where the change left it (or found it) gets the recorded placement back exactly; refs moved
// since are mapped geometrically.
void carry(std::vector<Placement>& ps, Board& b, const CanvasChange& c, bool forward) {
    const int w0 = forward ? c.w0 : c.w1, h0 = forward ? c.h0 : c.h1;
    const int w1 = forward ? c.w1 : c.w0, h1 = forward ? c.h1 : c.h0;
    const double kx = forward ? c.kx : 1 / c.kx, ky = forward ? c.ky : 1 / c.ky;
    const double ox = forward ? c.ox : -c.ox / c.kx, oy = forward ? c.oy : -c.oy / c.ky;
    const int rot = !c.rot ? 0 : forward ? c.rot : ROT_CCW + ROT_CW - c.rot;
    const auto& from = forward ? c.before : c.after;
    const auto& to = forward ? c.after : c.before;
    for (auto& p : ps) {
        RefImage* r = b.find(p.id);
        if (!r || r->fixed_size) continue;  // pinned to the window, not to the canvas
        auto it = std::find_if(from.begin(), from.end(), [&](const Placement& f) { return f.id == p.id; });
        if (it != from.end() && it - from.begin() < ptrdiff_t(to.size()) && it->x == p.x && it->y == p.y && it->scale == p.scale) {
            p = to[it - from.begin()];
            continue;
        }
        // Measured by the box around the rotated image; the position stored is the unrotated box's.
        const double bw = r->vis_w() * p.scale, bh = r->vis_h() * p.scale;
        const double cx = p.x + bw / 2, cy = p.y + bh / 2;
        const double ex = r->extent_x(p.scale), ey = r->extent_y(p.scale);
        const double lo_x = cx - ex, lo_y = cy - ey, w = 2 * ex, h = 2 * ey;
        if (rot && lo_x + w > 0 && lo_x < w0 && lo_y + h > 0 && lo_y < h0) {
            // Turn the position with the artwork; the ref itself stays as it is.
            const double nx = rot == ROT_CW ? h0 - cy : cy, ny = rot == ROT_CW ? cx : w0 - cx;
            p.x = nx - bw / 2;
            p.y = ny - bh / 2;
            continue;
        }
        p.x += map_axis(lo_x, w, w0, w1, ox, kx) - lo_x;
        p.y += map_axis(lo_y, h, h0, h1, oy, ky) - lo_y;
    }
}

void moved(Board& b) {
    if (b.refs.empty()) return;
    b.edited();
    b.changed();
}

void track(Board& b, uintptr_t doc, int w, int h) {
    if (w <= 0 || h <= 0 || (w == b.doc_w && h == b.doc_h)) return;
    for (auto& [hwnd, view] : boards)  // a crop shows uncommitted state; refs are about to move
        if (view->doc == b.doc) cancel_crop(*view);
    const int w0 = b.doc_w, h0 = b.doc_h;
    b.doc_w = w;
    b.doc_h = h;
    if (w0 <= 0 || h0 <= 0) return;  // first sight of this document
    PERF_SCOPE(canvas_track);
    auto& hist = b.canvas_history;
    std::vector<Placement> ps = placements(b);
    if (pending.doc != doc && b.canvas_pos > 0) {
        const CanvasChange& c = hist[b.canvas_pos - 1];
        if (c.w1 == w0 && c.h1 == h0 && c.w0 == w && c.h0 == h) {  // undo
            carry(ps, b, c, false);
            put_back(b, ps);
            --b.canvas_pos;
            moved(b);
            return;
        }
    }
    if (pending.doc != doc && b.canvas_pos < hist.size()) {
        const CanvasChange& c = hist[b.canvas_pos];
        if (c.w0 == w0 && c.h0 == h0 && c.w1 == w && c.h1 == h) {  // redo
            carry(ps, b, c, true);
            put_back(b, ps);
            ++b.canvas_pos;
            moved(b);
            return;
        }
    }
    // A new change. Unknown ones keep the artwork centered.
    CanvasChange c{w0, h0, w, h, (w - w0) / 2.0, (h - h0) / 2.0, 1, 1, 0, {}, {}};
    if (pending.doc == doc && pending.w == w && pending.h == h) {
        c.ox = pending.ox; c.oy = pending.oy;
        c.kx = pending.kx; c.ky = pending.ky;
        c.rot = pending.rot;
    }
    pending = {};
    carry(ps, b, c, true);
    c.before = placements(b);
    c.after = ps;
    put_back(b, ps);
    hist.resize(b.canvas_pos);
    if (b.file_pos != SIZE_MAX && b.file_pos > b.canvas_pos) b.file_pos = SIZE_MAX;  // saved state was undone and replaced
    hist.push_back(std::move(c));
    if (hist.size() > MAX_HISTORY) {
        hist.erase(hist.begin());
        b.file_pos = b.file_pos == 0 || b.file_pos == SIZE_MAX ? SIZE_MAX : b.file_pos - 1;
    }
    b.canvas_pos = hist.size();
    moved(b);
}

// Where the command will put the old canvas, worked out the way SAI's worker does.
Pending predict(uintptr_t doc, const unsigned char* op) {
    int w0, h0;
    if (!sai::doc_size(doc, &w0, &h0)) return {};
    const int w = field(op, 0x04), h = field(op, 0x08);
    switch (field(op, 0x18)) {
    case OP_IMAGE_SIZE: return {doc, w, h, 0, 0, double(w) / w0, double(h) / h0, 0};
    case OP_CANVAS_SIZE: return {doc, w, h, double(field(op, 0x1c)), double(field(op, 0x20)), 1, 1, 0};
    case OP_FLIP_ROTATE: {
        const int mode = field(op, 0x28);
        if (mode != ROT_CCW && mode != ROT_CW) return {};
        return {doc, h0, w0, (h0 - w0) / 2.0, (w0 - h0) / 2.0, 1, 1, mode};
    }
    case OP_CROP: {
        uintptr_t sel = 0;
        int rect[4];
        if (!sai::safe_read(doc + 0x2e0, &sel, 8) || !sel || !sai::safe_read(sel + 0xf0, &sel, 8) || !sel) return {};
        if (!reinterpret_cast<bool (*)(uintptr_t, int*)>(sai::base + sai::host->selection_bounds)(sel, rect)) return {};
        return {doc, rect[2] - rect[0], rect[3] - rect[1], double(-rect[0]), double(-rect[1]), 1, 1, 0};
    }
    }
    return {};
}

uintptr_t hook_modal_run(void* worker, void* a2, void* a3, void* doc, const unsigned char* op, uintptr_t a6) {
    if (worker != canvas_worker) return original_modal(worker, a2, a3, doc, op, a6);
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        pending = predict(uintptr_t(doc), op);
    }
    const uintptr_t res = original_modal(worker, a2, a3, doc, op, a6);  // runs SAI's modal progress loop; views may repaint in between
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        if (Board* b = board_for_doc(uintptr_t(doc))) sync_canvas(*b);
        pending = {};
    }
    return res;
}

}  // namespace

std::vector<Placement> placements_at(Board& b, size_t pos, int* w, int* h) {
    std::vector<Placement> ps = placements(b);
    *w = b.doc_w;
    *h = b.doc_h;
    const auto& hist = b.canvas_history;
    if (pos == SIZE_MAX || pos > hist.size()) return ps;
    for (size_t i = b.canvas_pos; i > pos; --i) carry(ps, b, hist[i - 1], false);
    for (size_t i = b.canvas_pos; i < pos; ++i) carry(ps, b, hist[i], true);
    if (pos < b.canvas_pos) { *w = hist[pos].w0; *h = hist[pos].h0; }
    if (pos > b.canvas_pos) { *w = hist[pos - 1].w1; *h = hist[pos - 1].h1; }
    return ps;
}

void fit_to_canvas(Board& b, int w0, int h0, int w1, int h1) {
    if (w0 <= 0 || h0 <= 0 || (w0 == w1 && h0 == h1)) return;
    std::vector<Placement> ps = placements(b);
    carry(ps, b, {w0, h0, w1, h1, (w1 - w0) / 2.0, (h1 - h0) / 2.0, 1, 1, 0, {}, {}}, true);
    put_back(b, ps);
}

void sync_canvas(Board& b) {
    const uintptr_t doc = sai::view_doc(b.view_obj);
    int w, h;
    if (sai::doc_size(doc, &w, &h)) track(b, doc, w, h);
}

bool install_canvas_hook() {
    if (!sai::host || !sai::host->run_operation) return false;
    const uintptr_t submit_addr = sai::base + sai::host->run_operation;
    unsigned char code[51]{};
    uintptr_t worker_addr = 0, modal_addr = 0;
    if (!sai::safe_read(submit_addr, code, sizeof code) ||
        !decode_canvas_submit(submit_addr, code, sizeof code, &worker_addr, &modal_addr))
        return false;
    canvas_worker = reinterpret_cast<void*>(worker_addr);
    original_modal = reinterpret_cast<ModalRunFn>(
        sai::inline_hook_at(reinterpret_cast<void*>(modal_addr), MODAL_PROLOGUE, sizeof MODAL_PROLOGUE,
                            reinterpret_cast<void*>(&hook_modal_run)));
    return original_modal != nullptr;
}
