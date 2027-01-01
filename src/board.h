#pragma once
// Reference images placed in a document's coordinate space, drawn on SAI's canvas view.
#include <windows.h>
#include <stdint.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "sai.h"
#include "refcore.h"

// One resolution of a ref's pixels, 0xFFRRGGBB top-down. Plain memory, not GDI bitmaps: the
// rasterizer reads it directly, and GDI objects are limited to 10,000 per process (shared with
// SAI), which a few hundred refs with their level chains would use up.
struct Level {
    std::unique_ptr<uint32_t[]> bits;  // nullptr: dropped to save memory
    int w = 0, h = 0;
};

// Where a ref is on one reference view. Nonfixed refs follow its pan, zoom and rotation;
// fixed refs use screen coordinates. A local point (s, t), each -0.5 .. 0.5 across the
// visible box, is at center + s * a + t * b in client pixels.
struct RefFrame {
    double cx, cy, ax, ay, bx, by;
};

// Which edge or corner of a ref's frame is at a client point: 0 none, 1-4 corners, 5-8 edges.
// All in doubles: far off-window coordinates are legal and fit no LONG.
extern const double HANDLE_UV[9][2];
void handle_pos(const RefFrame& f, int i, double* x, double* y);
int handle_hit(const RefFrame& f, double px, double py, double tol);

// The reference view retains the host's rotation, while ignoring its screen reflection as before.
// flat[2] tracks the effective center during mirroring; nonmirrored views always use the real
// center, so rotation around any pivot and reset have no accumulated integration error.
sai::View flat_view(const sai::View& now, const sai::View* seen, double flat[2], bool* turned);

// The crop frame, in image pixels: left, top, right, bottom. One handle follows the image point
// (iu, iv); a shift moves the whole frame `from` the size it had, staying on the image.
constexpr int CROP_MIN = 8;
void crop_edge(double box[4], int handle, double iu, double iv, int w, int h);
void crop_shift(double box[4], const double from[4], double du, double dv, int w, int h);

// Parts of a window, as a few rectangles (a rectangle around them all would soon be the window).
struct RectSet {
    std::vector<RECT> list;
    void add(const RECT& r);
    void remove(const RECT& r);  // keeps what is left of partly covered rectangles only if it is one rectangle
    bool hits(const RECT& r) const;
};
// Does a frame of this area stand for the whole window (the rest being the scroll bars' corner strips)?
bool covers_view(const RECT& area, int w, int h);

bool default_fixed_size();
bool save_default_fixed_size(bool on);

namespace image_memory { struct Lease; }
struct RefImage {
    std::shared_ptr<image_memory::Lease> memory;
    size_t fine_accounted = 0;
    int id = 0;
    std::wstring name;  // original file name, informational
    std::shared_ptr<const std::vector<uint8_t>> encoded;  // PNG/JPEG/... bytes, stored in .refs
    int w = 0, h = 0;
    // Pixels for drawing (refmem.cpp): levels[0] full size, each next one half the previous, so
    // a zoomed-out photo is drawn from a small copy. Opaque images (most photos) keep nothing
    // else. Images with transparency also keep their original pixels in `argb` (top-down
    // 0xAARRGGBB) for color picking; their levels are flattened on white.
    // Under memory pressure the fine levels of refs not drawn lately are dropped and decoded
    // again from `encoded` when needed; levels with a long side up to 1024 always stay.
    std::vector<uint32_t> argb;
    std::vector<Level> levels;
    DWORD used = 0;          // last time a fine level was drawn
    bool reloading = false;  // a background decode of the fine levels is queued
    double x = 0, y = 0;         // doc-space top-left of the visible box before rotation; client pixels with fixed_size
    double scale = 1;            // doc pixels per image pixel; screen pixels with fixed_size
    // Non-destructive edits. Order: crop, then flip, then rotate around the box center.
    double rot = 0;              // clockwise degrees in doc space (screen space when fixed); use set_rot()
    double cos_r = 1, sin_r = 0;
    bool flip_h = false, flip_v = false;
    int crop[4] = {0, 0, 0, 0};  // left, top, right, bottom in image pixels; all 0: the whole image
    uint8_t opacity = 255;
    bool locked = false;         // no moving, resizing, rotating; picking still works
    bool keep_low = false;       // sent to the bottom: a click does not raise it again
    bool fixed_size = false;     // pinned to the window: panning, zooming and turning the view leave it as it is

    ~RefImage();
    void set_rot(double degrees);
    int crop_l() const { return crop[0]; }
    int crop_t() const { return crop[1]; }
    int crop_r() const { return crop[2] ? crop[2] : w; }
    int crop_b() const { return crop[3] ? crop[3] : h; }
    bool cropped() const { return crop_l() || crop_t() || crop_r() != w || crop_b() != h; }
    int vis_w() const { return crop_r() - crop_l(); }
    int vis_h() const { return crop_b() - crop_t(); }
    double box_w() const { return vis_w() * scale; }
    double box_h() const { return vis_h() * scale; }
    double center_x() const { return x + box_w() / 2; }
    double center_y() const { return y + box_h() / 2; }
    void set_center(double cx, double cy) { x = cx - box_w() / 2; y = cy - box_h() / 2; }
    // Pin or release, preserving screen center, size AND orientation. v: mirror-free refs view.
    void set_fixed_size(bool on, const sai::View& v) {
        if (on == fixed_size) return;
        const double zoom = sai::view_zoom(v);
        double cx, cy;
        if (on) sai::to_client_d(v, center_x(), center_y(), &cx, &cy);
        else sai::to_doc(v, center_x(), center_y(), &cx, &cy);
        const double view_degrees = std::atan2(v.m[1], v.m[0]) * 180 / 3.14159265358979323846;
        set_rot(rot + (on ? view_degrees : -view_degrees));
        scale = on ? scale * zoom : scale / zoom;
        fixed_size = on;
        set_center(cx, cy);
    }
    // The place, in this ref's own coordinates, of a client point.
    void place_of(const sai::View& v, double px, double py, double* x, double* y) const {
        if (fixed_size) { *x = px; *y = py; }
        else sai::to_doc(v, px, py, x, y);
    }
    // Half size of the box around the rotated image. Everything measured against the canvas
    // border (sticking, snapping, following) uses this box, in document units.
    double extent_x(double s) const { return (fabs(cos_r) * vis_w() + fabs(sin_r) * vis_h()) * s / 2; }
    double extent_y(double s) const { return (fabs(sin_r) * vis_w() + fabs(cos_r) * vis_h()) * s / 2; }
    double left() const { return center_x() - extent_x(scale); }
    double top() const { return center_y() - extent_y(scale); }
    double right() const { return center_x() + extent_x(scale); }
    double bottom() const { return center_y() + extent_y(scale); }
    // A ref snapped flush to the border must not count as on it: rounding leaves it a hair over.
    bool overlaps_canvas(const sai::View& v) const {
        constexpr double HAIR = 1e-6;
        return right() > HAIR && left() < v.doc_w - HAIR && bottom() > HAIR && top() < v.doc_h - HAIR;
    }
    RefFrame frame(const sai::View& v) const {
        RefFrame f;
        if (fixed_size) { f.cx = center_x(); f.cy = center_y(); }
        else sai::to_client_d(v, center_x(), center_y(), &f.cx, &f.cy);
        const double a = fixed_size ? 1 : v.m[0], b = fixed_size ? 0 : v.m[1];
        const double c = fixed_size ? 0 : v.m[2], d = fixed_size ? 1 : v.m[3];
        f.ax = (a * cos_r + c * sin_r) * box_w();
        f.ay = (b * cos_r + d * sin_r) * box_w();
        f.bx = (-a * sin_r + c * cos_r) * box_h();
        f.by = (-b * sin_r + d * cos_r) * box_h();
        return f;
    }
    static void local_at(const RefFrame& f, double px, double py, double* s, double* t) {
        const double dx = px - f.cx, dy = py - f.cy;
        *s = (dx * f.ax + dy * f.ay) / (f.ax * f.ax + f.ay * f.ay);
        *t = (dx * f.bx + dy * f.by) / (f.bx * f.bx + f.by * f.by);
    }
    static bool inside(double s, double t) { return s >= -0.5 && s < 0.5 && t >= -0.5 && t < 0.5; }
    // Image pixel (fractional) shown at a local point, and back.
    void image_at(double s, double t, double* iu, double* iv) const {
        *iu = crop_l() + ((flip_h ? -s : s) + 0.5) * vis_w();
        *iv = crop_t() + ((flip_v ? -t : t) + 0.5) * vis_h();
    }
    void local_of(double iu, double iv, double* s, double* t) const {
        *s = (iu - crop_l()) / vis_w() - 0.5;
        *t = (iv - crop_t()) / vis_h() - 0.5;
        if (flip_h) *s = -*s;
        if (flip_v) *t = -*t;
    }
    // Change the crop, leaving the image's pixels where they are on this view.
    void set_crop(int l, int t, int r, int b, const sai::View& v);
    // A part of the image as a frame of its own on this view; its u and v run along the image's.
    RefFrame frame_of(const sai::View& v, const double box[4]) const;
    // Original color of an image pixel (opacity does not change it).
    bool pick(double iu, double iv, uint32_t* argb_out) const;
    // Level to draw from at `screen_scale` client pixels per image pixel: the smallest one still
    // at least that sharp. If that one was dropped, the next coarser one, and a reload is queued.
    const Level& source_for(double screen_scale);
    int preview_level() const;   // coarsest level that is always kept
    size_t fine_bytes() const;   // memory in droppable levels
    void drop_fine();
};

// refmem.cpp
bool build_levels(RefImage& r);   // levels[0] filled in: make the halvings
void loaded_ref(RefImage& r);     // a ref decoded for loading (not on screen yet): within budget?
void trim_ref_memory();           // drop fine levels of refs not drawn lately; UI thread, lock held
size_t ref_memory_budget();
size_t ref_memory_used();

// Where a ref was, for undoing / redoing canvas commands.
struct Placement {
    int id;
    double x, y, scale;
};

// One document size change the refs followed (canvas.cpp). Old canvas point p maps to o + p * k,
// or is turned with the canvas (rot: 2 counterclockwise, 3 clockwise).
struct CanvasChange {
    int w0, h0, w1, h1;
    double ox, oy, kx, ky;
    int rot;
    std::vector<Placement> before, after;
};

// One GDI call that puts SAI's frame on a canvas window, with its arguments. SAI itself uses
// SetDIBitsToDevice; other plugins (sai2-toolkit's grayscale preview) present the frame with
// BitBlt from a memory DC or StretchDIBits instead.
struct Blit {
    enum Kind { DIB, DC, STRETCH_DIB } kind = DIB;
    const void* bits = nullptr;
    const BITMAPINFO* bi = nullptr;
    int x = 0, y = 0, w = 0, h = 0, sx = 0, sy = 0;
    UINT start = 0, lines = 0, usage = 0;  // DIB
    HDC src = nullptr;                     // DC
    int sw = 0, sh = 0;                    // STRETCH_DIB source size
    DWORD rop = SRCCOPY;                   // DC, STRETCH_DIB
    int draw(HDC to) const;                // the original call, onto `to`, unhooked (main.cpp)
};

// A document's refs and their bookkeeping. SAI can show one document in several canvas windows
// (新建视图 / floating views); all of them share this.
struct DocRefs {
    refcore::DocKey doc_key = refcore::next_doc_key();
    std::wstring library_id, library_path, library_error, library_supersedes, library_identity;
    bool library_needs_supersede=false;
    bool pending_rebind = false;
    std::wstring pending_rebind_path;
    uint64_t library_revision = 0, load_epoch = 0;
    bool library_blocked = false;
    bool origin_observed = false, origin_untitled = false;
    refcore::PendingRecovery pending_recovery;
    refcore::RecoveryMark recovery_mark;  // the last recovery copy written for (id, version)
    bool failure_notified = false;
    bool force_snapshot = false;
    std::vector<std::unique_ptr<RefImage>> refs;  // back = topmost
    std::vector<int> selected;                    // ref ids
    uint64_t version = 1;                         // bumped on any visible change

    // Persistence (refsfile.cpp): refs live in "<document path>.refs", for project documents only
    // (is_project_path in refsfile.h: .sai2 and the like, never an exported PNG ...).
    uint64_t content_version = 0;  // bumped when refs are added, removed, moved or resized
    uint64_t saved_version = 0;
    std::wstring saved_path;       // where content_version == saved_version was written/read; a project path
    bool loaded = false;           // the sidecar has been read (once a project path is known)
    DWORD edited_at = 0;
    std::wstring path;             // document path as last seen, any format; empty while untitled
    std::wstring protected_file;   // a damaged sidecar that could not be moved aside: never written over
    bool loading = false;          // a read of the sidecar is under way
    refcore::LoadBackoff load_backoff;  // failed reads in a row, when the last ended, notice state (refcore.cpp)
    // A source found damaged waits for manual recovery: not re-read or re-announced every pass. Read
    // again only if the user asks (retry_refs_load) or the held legacy file changes on disk.
    bool load_held = false;
    std::wstring held_file;        // legacy sidecar that was damaged (empty: library source)
    uint64_t held_bytes = 0;
    FILETIME held_written{};
    bool previewing = false;       // a crop is being edited: the refs do not show committed state
    uint64_t final_version = 0;    // version a closing view wrote; older snapshots must not follow it

    // Canvas geometry (canvas.cpp): the document size refs were last placed against, and the size
    // changes they followed, so undo / redo of a canvas command can put them back.
    int doc_w = 0, doc_h = 0;
    std::vector<CanvasChange> canvas_history;
    size_t canvas_pos = 0;  // changes before this index are applied
    size_t file_pos = 0;    // history position of the document as saved on disk (SIZE_MAX: unknown)
    FILETIME doc_written{}; // document file's last write time, to notice saves

    // The .refs file as this plugin last wrote or read it (refsfile.cpp), so later saves can
    // append and patch instead of rewriting every image.
    struct StoredFile {
        std::wstring path;
        uint64_t size = 0;
        FILETIME time{};
        uint64_t garbage = 0;  // bytes no longer referenced (old tables, removed images)
        // Image bytes -> record offset. Holding the bytes keeps their address from being reused
        // by a different image while the record exists.
        std::vector<std::pair<std::shared_ptr<const std::vector<uint8_t>>, uint64_t>> blobs;
    } stored;
};

inline refcore::PersistenceView persistence_view(DocRefs& d) {
    return {d.library_id,d.library_path,d.library_identity,d.library_supersedes,d.library_error,
        d.library_revision,d.content_version,d.saved_version,d.final_version,d.load_epoch,
        d.library_blocked,d.force_snapshot,d.library_needs_supersede,d.failure_notified,&d.pending_recovery};
}

// One canvas window (a view of a document).
struct Board {
    HWND hwnd = nullptr;
    uintptr_t view_obj = 0;
    bool floating = false;
    std::shared_ptr<DocRefs> doc;
    // The document's state, by name.
    std::vector<std::unique_ptr<RefImage>>& refs = doc->refs;
    std::vector<int>& selected = doc->selected;
    uint64_t& version = doc->version;
    uint64_t& content_version = doc->content_version;
    uint64_t& saved_version = doc->saved_version;
    std::wstring& saved_path = doc->saved_path;
    bool& loaded = doc->loaded;
    DWORD& edited_at = doc->edited_at;
    int& doc_w = doc->doc_w;
    int& doc_h = doc->doc_h;
    std::vector<CanvasChange>& canvas_history = doc->canvas_history;
    size_t& canvas_pos = doc->canvas_pos;
    size_t& file_pos = doc->file_pos;
    FILETIME& doc_written = doc->doc_written;
    DocRefs::StoredFile& stored = doc->stored;

    Board(HWND h, uintptr_t view, std::shared_ptr<DocRefs> d) : hwnd(h), view_obj(view), doc(std::move(d)) {}
    Board(const Board&) = delete;
    Board& operator=(const Board&) = delete;

    // Refs rendered once per view/ref change; each SAI blit copies from here.
    // Rendered by our own rasterizer (board.cpp) into 32-bit pixels whose alpha byte marks where
    // refs are (255) and where not (0, pixel all zero). Kept current cheaply where possible: a
    // drag re-renders only the area it touched (touch()), a pure pan shifts the cache and renders
    // the uncovered strips, refs off the window are skipped. A burst of re-renders (drag, pan,
    // rotate, zoom) samples nearest pixels; REFINE_TIMER redraws bilinear once things are still.
    HDC cache_dc = nullptr;
    HBITMAP cache_bmp = nullptr;
    uint32_t* cache_bits = nullptr;
    // Per cache row, x range [span_lo, span_hi) that may hold ref pixels (at least covers them),
    // so compositing and passthrough checks skip the rest of a 4K-wide row.
    std::vector<int> span_lo, span_hi;
    HDC spare_dc = nullptr;  // second buffer, swapped with the cache when panning
    HBITMAP spare_bmp = nullptr;
    uint32_t* spare_bits = nullptr;
    int cache_w = 0, cache_h = 0;
    sai::View cache_view{};
    uint64_t cache_version = 0;
    RECT cache_dirty{};         // area changed by touch() since cache_version
    uint64_t dirty_from = 0, dirty_to = 0;  // touch() chain: cache_version -> version
    DWORD last_render = 0;
    bool rough = false;         // cache was rendered with fast scaling
    static constexpr UINT_PTR REFINE_TIMER = 0x52425246;  // 'RBRF', handled in input.cpp

    // Our own copy of SAI's frame, without refs: lets us recompose a small area while dragging
    // instead of making SAI repaint. Taken in compose() from each frame as it passes, so it never
    // depends on SAI's buffers staying alive. Areas SAI changed without coming through compose
    // (passed straight to GDI) are in clean_dirty; those need a repaint from SAI.
    HDC clean_dc = nullptr;
    HBITMAP clean_bmp = nullptr;
    uint32_t* clean_bits = nullptr;
    int clean_w = 0, clean_h = 0;
    bool clean_valid = false;
    bool frame_whole = false;    // the frame being presented starts a whole view
    RectSet clean_dirty;
    HDC back_dc = nullptr;
    HBITMAP back_bmp = nullptr;
    uint32_t* back_bits = nullptr;
    int back_w = 0, back_h = 0;

    sai::View seen_view{};   // ref_view(): last real view, and the layer's middle
    bool seen_valid = false;
    double flat_center[2] = {};
    bool turned = false;     // the view is rotated or mirrored: the canvas is no box on this layer
    int hover_id = 0;        // ref under the mouse: shows its "..." button
    int crop_id = 0;         // ref being cropped on this view; crop_box = frame in image pixels
    double crop_box[4] = {};
    bool painting = false;   // inside SAI's WM_PAINT: composed areas are noted in `painted`
    bool tiled = false;      // SAI draws this view in 256 px tiles: canvas only, see repair()
    std::vector<RECT> painted;

    ~Board();
    RefImage* find(int id);
    const RefImage* find(int id) const;
    bool shows(const RefImage& r) const { return !floating || !r.fixed_size; }
    bool has_visible_refs() const {
        for (auto& r : refs) if (shows(*r)) return true;
        return false;
    }
    bool has_visible_selection() const {
        for (int id : selected)
            if (const RefImage* r = find(id); r && shows(*r)) return true;
        return false;
    }
    bool is_selected(int id) const;
    RefImage* hit(const sai::View& v, double cx, double cy);  // topmost ref under a client point
    RefImage* hit_doc(const sai::View& v, double dx, double dy);  // same, for a doc point on this view
    bool pick_doc(const sai::View& v, double dx, double dy, uint32_t* argb);  // color shown there
    bool ref_view(sai::View* out);  // the view refs are placed by: see flat_view()
    bool pinned() const {  // some visible ref stays put on screen when the view pans
        for (auto& r : refs) if (shows(*r) && r->fixed_size) return true;
        return false;
    }
    bool on_canvas_at(int cx, int cy) const;  // on the canvas as it is on screen, turned or not
    bool button_rect(const RefImage& r, const sai::View& v, RECT* out) const;  // the "..." button, client coords
    bool shows_button(const RefImage& r) const;
    RECT outline_bounds(const RefImage& r, const sai::View& v) const;  // bounds() plus the button
    RECT crop_bounds(const RefImage& r, const sai::View& v) const;     // bounds() plus crop handles and size tag
    void repair(HRGN updated);  // refs over what SAI painted past its own frame (see WM_PAINT)
    bool raise(int id);  // true if it was not on top already
    void keep_off_canvas(RefImage& r, const sai::View& v);
    void changed();  // repaint every view of the document
    void edited() { ++content_version; edited_at = GetTickCount(); }
    // Add refs centered on a doc point (staggered), or left of everything when at == nullptr.
    void add(std::vector<std::unique_ptr<RefImage>> items, const double* at);
    bool remove(int id);
    bool remove_selected();
    bool covered(const RECT& r) const;  // any ref pixel in this cache area
    // A change visible only within `area` of this view (client coords): lets the next paint
    // re-render just that area. Bumps version like changed(), without repainting anything.
    void touch(const RECT& area);
    void refine();  // the REFINE_TIMER fired: redraw the refs in full quality
    RECT bounds(const RefImage& r, const sai::View& v) const;  // client-space box incl. outline
    RECT selection_bounds(const sai::View& v) const;           // all selection outlines
    bool update_cache(HDC like, const sai::View& v, int cw, int ch);  // false: out of memory
    void redraw(const RECT& area);  // flicker-free recompose of one area, UI thread
    // SAI's blit + refs composed off-screen, then shown in one copy (no flicker). Returns the
    // result of the original GDI call.
    int compose(HDC target, const RECT& area, const Blit& b);
    void passed_through(const RECT& area);  // this area reached the window without compose()
};

// Boards are touched from SAI's UI thread (paint, input) and the probe thread; hold this lock.
extern std::recursive_mutex boards_lock;  // recursive: set_fg can repaint the canvas synchronously
extern std::map<HWND, std::unique_ptr<Board>> boards;
extern HWND active_canvas;  // canvas that SAI most recently presented in full
bool is_floating_window(HWND hwnd);
Board* board_for(HWND hwnd);
void view_press();          // viewhook.cpp: a press starts a new hand drag
void install_view_hooks();
Board* board_for_doc(uintptr_t doc);  // any view of the document
Board* board_for_pick(uintptr_t doc);  // the view of the document under the pointer, else any
// Shortest move that takes a ref off the canvas rect (false if it is not on it).
bool push_off_canvas(const RefImage& r, const sai::View& v, double* dx, double* dy);
// Move that makes a ref off the canvas sit flush against a border closer than tolerance.
bool snap_to_canvas(const RefImage& r, const sai::View& v, double tolerance, double* dx, double* dy);
// Board under a screen point, with the doc point; outside_canvas tells whether that point is on
// the gray area (or on a ref) rather than on the document.
Board* board_at(POINT screen, double* dx, double* dy, bool* outside_canvas);
int next_ref_id();

using SetDIBitsFn = int(WINAPI*)(HDC, int, int, DWORD, DWORD, int, int, UINT, UINT, const void*, const BITMAPINFO*, UINT);
extern SetDIBitsFn real_setdibits;  // unhooked GDI function
// True while this thread is inside our own compose: our BitBlt to the canvas must not be composed again.
extern thread_local bool composing;

// image.cpp
std::unique_ptr<RefImage> decode_image(refcore::SharedBytes bytes, const std::wstring& name, std::string* error);
std::unique_ptr<RefImage> decode_image(std::vector<uint8_t> bytes, const std::wstring& name, std::string* error);
std::unique_ptr<RefImage> load_image(const std::wstring& path, std::string* error);
// Packed DIB (CF_DIB / CF_DIBV5) -> top-down ARGB pixels. False if it is not one we can read.
bool parse_dib(const std::vector<uint8_t>& dib, int* w, int* h, std::vector<uint32_t>* px);
// Raw pixels (e.g. a clipboard DIB) -> PNG bytes, or a ref with PNG-encoded bytes.
bool encode_png_bytes(int w, int h, const uint32_t* argb_top_down, std::vector<uint8_t>* out, std::string* error);
std::unique_ptr<RefImage> image_from_pixels(int w, int h, const uint32_t* argb_top_down, std::string* error);
// Full-size ARGB pixels of a ref, from memory or decoded again. Top-down, w * h.
bool ref_pixels(const RefImage& r, std::vector<uint32_t>* argb);
bool is_image_file(const std::wstring& path);
