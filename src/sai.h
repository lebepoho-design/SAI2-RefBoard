#pragma once
// Everything that depends on the SAI2 build (localized x64) lives behind this header.
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <string>

namespace sai {

extern uintptr_t base;

// Addresses of one supported build, chosen by the exact .text hash. Object layouts (View below,
// the operation and sampler structures) are the same in all of them: see docs/version-port.md for
// how each value was found. A build not listed here leaves the plugin completely inert.
struct Host {
    const char* name;
    uint64_t text_fnv;  // FNV-1a 64 of .text in the sai2.exe file
    uintptr_t sample;            // uint64 sample(ctx): the eyedropper's sampler
    uintptr_t apply_pick;        // callback: reads the pixel at [ctx+0x68]+8
    uintptr_t post;              // post(ctx, callback) to the UI thread
    uintptr_t run_operation;     // void run(document*, const operation*)
    uintptr_t selection_bounds;  // bool bounds(selection*, int rect[4])
    uintptr_t set_fg_rgb;        // void(uint32 0xAARRGGBB), UI thread only
    uintptr_t fg_argb;           // uint32 0xAARRGGBB
    uintptr_t current_tool;      // tool object*, type id at +0x1c
    uintptr_t edit_mode;         // int: 0 normal, 3 free transform, others modal edits
    // Test tooling only. Menu commands: a table of {id, handler} at command_table, 0x1000 bytes.
    // Ids differ between builds; tests use 2026.10.11's, and in [lo, hi] these add delta.
    uintptr_t command_table;
    int cmd_lo, cmd_hi, cmd_delta;
    // viewhook.cpp; 0: SAI's own view limits stay.
    uintptr_t hand_drag;         // void(view): the hand tool's move
    uintptr_t pan_view;          // void(view, int dx, int dy, int flag), no limits
    uintptr_t set_rotation;      // char(view + 0x350, int angle); hooked by 0.4.3-0.5.1 only, kept for the table
    uintptr_t press_x, press_y;  // int: client point of the hand tool's press
    int command_id(int id) const { return id >= cmd_lo && id <= cmd_hi ? id + cmd_delta : id; }
};
extern const Host* host;  // set by build_supported()
const Host* host_for_text(uint64_t text_fnv);
// Match a PE32+ executable buffer: exact .text FNV-1a fast path, then multi-site structural
// code-fingerprint fallback for localized/patched variants of supported 64-bit builds.
const Host* host_for_pe(const unsigned char* file, size_t bytes);
const Host* host_for_file(const wchar_t* path);
// FNV-1a 64 of the .text section of a PE file; false if it has none or cannot be read.
bool text_hash(const wchar_t* path, uint64_t* out);

bool safe_read(uintptr_t addr, void* out, size_t n);

// Detour the function at exe+rva to `hook`. Its first `len` (>= 14) bytes must equal `prologue`
// and hold whole instructions without rip-relative operands. Returns a trampoline that calls the
// original, or nullptr (nothing patched) when the bytes differ.
void* inline_hook(uintptr_t rva, const unsigned char* prologue, size_t len, void* hook);
// Same for a function at an absolute address (e.g. a system DLL export).
void* inline_hook_at(void* target, const unsigned char* prologue, size_t len, void* hook);

// True only for a supported 64-bit build: checks the sai2.exe file on disk via exact .text FNV-1a
// fast path or multi-site structural code-fingerprint fallback, and sets `host`.
bool build_supported();

// Snapshot of a canvas view's transform. View object layout:
// +0x48 HWND, +0xa8 half viewport (int x2), +0x350 doc size (int x2),
// +0x388 view center in doc coords (double x2), +0x3e8 doc->client matrix a b c d (double x4).
// client = (doc - center) * M + half   (row vector times M: x' = a x + c y, y' = b x + d y)
struct View {
    double m[4];
    double center[2];
    int half[2];
    int doc_w, doc_h;
    bool operator==(const View& o) const;
};

bool read_view(uintptr_t obj, HWND hwnd, View* out);
uintptr_t view_doc(uintptr_t view_obj);  // document object (view+0x5d8)
std::wstring doc_path(uintptr_t doc);    // file path stored inline at doc+0xb00; empty if untitled
bool doc_size(uintptr_t doc, int* w, int* h);  // canvas size in pixels (doc+0xd94)
uintptr_t find_view(HWND hwnd);  // scans the heap; slow (~1s), never call on the UI thread

// Far off-window coordinates are legal: stay inside what fits a LONG instead of overflowing it.
inline LONG client_int(double c) {
    if (!(c > -1e9)) return -1000000000;
    if (c > 1e9) return 1000000000;
    return LONG(floor(c + 0.5));
}
inline POINT to_client(const View& v, double x, double y) {
    x -= v.center[0]; y -= v.center[1];
    return {client_int(v.m[0] * x + v.m[2] * y + v.half[0]), client_int(v.m[1] * x + v.m[3] * y + v.half[1])};
}
inline void to_client_d(const View& v, double x, double y, double* cx, double* cy) {
    x -= v.center[0]; y -= v.center[1];
    *cx = v.m[0] * x + v.m[2] * y + v.half[0];
    *cy = v.m[1] * x + v.m[3] * y + v.half[1];
}
// Client pixels per document pixel; the view's rotation and mirroring are not part of it.
inline double view_zoom(const View& v) {
    const double det = v.m[0] * v.m[3] - v.m[1] * v.m[2];
    return sqrt(det < 0 ? -det : det);
}
inline void to_doc(const View& v, double cx, double cy, double* x, double* y) {
    const double det = v.m[0] * v.m[3] - v.m[1] * v.m[2];
    cx -= v.half[0]; cy -= v.half[1];
    *x = (v.m[3] * cx - v.m[2] * cy) / det + v.center[0];
    *y = (-v.m[1] * cx + v.m[0] * cy) / det + v.center[1];
}

void set_fg(uint32_t argb);  // UI thread only

// Tool type ids: 1 select, 6 move, 7 zoom, 8 rotate, 9 hand, 10 eyedropper, 13 pencil ...
int current_tool();
// Non-zero while SAI runs a modal edit such as free transform (Ctrl+T); its handles and rotate
// area may lie off the canvas, so all input belongs to SAI then.
int edit_mode();

}  // namespace sai
