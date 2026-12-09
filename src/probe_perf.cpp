// Performance harness commands for the test copy (debug tooling, not product code).
// Driven by tools/perf/run_perf.py over the probe socket; every command answers one text line of
// key=value pairs so results can be tabulated.
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <string>
#include <vector>
#include "board.h"
#include "input.h"
#include "perf.h"
#include "sai.h"

PerfStats perf;
int probe_refs_load(const std::wstring& path, uint64_t* bytes);  // refsfile.cpp

namespace {

constexpr UINT WM_RUN_ON_UI = WM_APP + 0x354;  // canvas_proc: wp = void(*)(LPARAM), lp = argument
HANDLE blit_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
std::atomic<HWND> watched{nullptr};
std::atomic<bool> want_full{true};

std::string fmt(const char* f, ...) {
    char buf[2048];
    va_list ap; va_start(ap, f); vsnprintf(buf, sizeof buf, f, ap); va_end(ap);
    return buf;
}

double ms_since(uint64_t t0) { return (perf_now_ns() - t0) / 1e6; }

// "avg= p50= p95= max= n33= n100=" of a list of milliseconds.
std::string summary(std::vector<double> v, const char* prefix) {
    if (v.empty()) return fmt("%s_n=0 ", prefix);
    double sum = 0;
    int s33 = 0, s100 = 0;
    for (double x : v) { sum += x; s33 += x > 33.3; s100 += x > 100; }
    std::sort(v.begin(), v.end());
    auto pct = [&](double p) { return v[std::min(v.size() - 1, size_t(p * (v.size() - 1) + 0.5))]; };
    return fmt("%s_avg=%.2f %s_p50=%.2f %s_p95=%.2f %s_max=%.2f %s_over33=%d %s_over100=%d ", prefix, sum / v.size(), prefix, pct(0.5),
               prefix, pct(0.95), prefix, v.back(), prefix, s33, prefix, s100);
}

std::string counter(const char* name, const PerfCounter& c) {
    const uint64_t n = c.count;
    return fmt("%s_n=%llu %s_avg_ms=%.3f %s_max_ms=%.3f ", name, (unsigned long long)n, name, n ? c.total_ns / 1e6 / n : 0.0, name,
               c.max_ns / 1e6);
}

void reset_counters() {
    for (PerfCounter* c : {&perf.compose, &perf.passthrough, &perf.rebuild, &perf.drag_step, &perf.canvas_track, &perf.refs_read, &perf.refs_write, &perf.blit_dc, &perf.blit_stretch, &perf.redraw_own, &perf.redraw_fallback}) c->reset();
    perf.refs_read_bytes = 0;
    perf.refs_write_bytes = 0;
}

std::string all_counters() {
    return counter("compose", perf.compose) + counter("pass", perf.passthrough) + counter("rebuild", perf.rebuild) +
           counter("drag", perf.drag_step) + counter("track", perf.canvas_track) + counter("rread", perf.refs_read) +
           counter("rwrite", perf.refs_write) + counter("bdc", perf.blit_dc) + counter("bstretch", perf.blit_stretch) + counter("rown", perf.redraw_own) + counter("rback", perf.redraw_fallback) + fmt("rread_bytes=%llu rwrite_bytes=%llu ", (unsigned long long)perf.refs_read_bytes.load(),
                                                     (unsigned long long)perf.refs_write_bytes.load());
}

// Process CPU time in ms (all threads, user + kernel).
double cpu_ms() {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    auto v = [](FILETIME f) { return (double(f.dwHighDateTime) * 4294967296.0 + f.dwLowDateTime) / 1e4; };
    return v(k) + v(u);
}

struct CpuWindow {
    double c0 = cpu_ms();
    uint64_t t0 = perf_now_ns();
    std::string done() const {
        const double wall = ms_since(t0), used = cpu_ms() - c0;
        return fmt("wall_ms=%.0f cpu_cores=%.2f ", wall, wall > 0 ? used / wall : 0.0);
    }
};

void run_on_ui(HWND h, void (*fn)(LPARAM), LPARAM a) {
    SendMessageTimeoutW(h, WM_RUN_ON_UI, WPARAM(fn), a, SMTO_ABORTIFHUNG, 120000, nullptr);
}

void sai_command(LPARAM wanted) {
    const int id = sai::host->command_id(int(wanted));
    const uintptr_t table = sai::base + sai::host->command_table;
    for (auto* e = reinterpret_cast<uint64_t*>(table); e < reinterpret_cast<uint64_t*>(table + 0x1000); e += 2)
        if ((e[0] & 0xffffffff) == uint64_t(id) && e[1]) { reinterpret_cast<void (*)(int)>(e[1])(id); return; }
}

// Wait until the watched window got a (full-view) blit after the event was reset.
bool wait_blit(DWORD timeout_ms) { return WaitForSingleObject(blit_event, timeout_ms) == WAIT_OBJECT_0; }
void arm(HWND h, bool full) {
    watched = h;
    want_full = full;
    ResetEvent(blit_event);
}

// frames <canvas> pan|zoom|rotate <n>: view commands back to back, each timed from posting the
// command until SAI has presented the new full view (with refs composed in).
std::string frames(HWND h, const char* kind, int n) {
    int ids[2];
    if (!strcmp(kind, "pan")) { ids[0] = 0x20190; ids[1] = 0x20191; }
    else if (!strcmp(kind, "zoom")) { ids[0] = 0x20181; ids[1] = 0x20180; }
    else if (!strcmp(kind, "rotate")) { ids[0] = 0x20186; ids[1] = 0x20185; }
    else return "error=kind\n";
    reset_counters();
    std::vector<double> lat;
    int timeouts = 0;
    CpuWindow cpu;
    for (int i = 0; i < n; ++i) {
        arm(h, true);
        const uint64_t t0 = perf_now_ns();
        PostMessageW(h, WM_RUN_ON_UI, WPARAM(&sai_command), ids[i % 2]);  // there and back
        if (!wait_blit(2000)) ++timeouts;
        lat.push_back(ms_since(t0));
    }
    const std::string c = cpu.done();
    double total = 0;
    for (double x : lat) total += x;
    return fmt("kind=%s n=%d timeouts=%d fps=%.1f ", kind, n, timeouts, total > 0 ? n * 1000.0 / total : 0) + summary(lat, "frame") + c +
           counter("rebuild", perf.rebuild) + counter("compose", perf.compose) + counter("pass", perf.passthrough) + "\n";
}

// dragbench <canvas> <ref id> <dx> <dy> <steps> <group size>: press on the ref, move in steps
// (client pixels), release; all on the UI thread like real input. group > 1 selects that many refs
// first, as Shift+clicks would.
struct DragArgs { HWND h; int id, dx, dy, steps, group; std::vector<double> lat; bool ok; } drag_args;
void drag_ui(LPARAM) {
    DragArgs& a = drag_args;
    POINT c{};
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(a.h);
        RefImage* r = b ? b->find(a.id) : nullptr;
        sai::View v;
        if (!r || !b->ref_view(&v)) return;
        c = sai::to_client(v, r->center_x(), r->center_y());
        std::vector<int> sel{a.id};
        for (auto& o : b->refs)
            if (int(sel.size()) < a.group && o->id != a.id) sel.push_back(o->id);
        b->selected = sel;
    }
    auto lp = [](int x, int y) { return LPARAM(MAKELONG(short(x), short(y))); };
    SendMessageW(a.h, WM_LBUTTONDOWN, MK_LBUTTON, lp(c.x, c.y));
    for (int i = 1; i <= a.steps; ++i) {
        const uint64_t t0 = perf_now_ns();
        SendMessageW(a.h, WM_MOUSEMOVE, MK_LBUTTON, lp(c.x + a.dx * i / a.steps, c.y + a.dy * i / a.steps));
        a.lat.push_back(ms_since(t0));
    }
    SendMessageW(a.h, WM_LBUTTONUP, 0, lp(c.x + a.dx, c.y + a.dy));
    a.ok = true;
}

// brushbench <canvas> <cx> <cy> <dx> <dy> <steps> <interval ms>: a stroke with the current tool,
// each mouse move timed until SAI presents something on the canvas. Undone afterwards.
std::string brush(HWND h, int cx, int cy, int dx, int dy, int steps, int interval) {
    auto lp = [](int x, int y) { return LPARAM(MAKELONG(short(x), short(y))); };
    reset_counters();
    std::vector<double> lat;
    int timeouts = 0;
    CpuWindow cpu;
    PostMessageW(h, WM_MOUSEMOVE, 0, lp(cx, cy));
    PostMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, lp(cx, cy));
    Sleep(interval);
    for (int i = 1; i <= steps; ++i) {
        arm(h, false);
        const uint64_t t0 = perf_now_ns();
        PostMessageW(h, WM_MOUSEMOVE, MK_LBUTTON, lp(cx + dx * i / steps, cy + dy * i / steps));
        if (!wait_blit(250)) ++timeouts;
        const double ms = ms_since(t0);
        lat.push_back(ms);
        if (ms < interval) Sleep(DWORD(interval - ms));
    }
    PostMessageW(h, WM_LBUTTONUP, 0, lp(cx + dx, cy + dy));
    Sleep(300);
    const std::string c = cpu.done();
    run_on_ui(h, &sai_command, 0x200d5);  // undo the stroke
    return fmt("steps=%d timeouts=%d ", steps, timeouts) + summary(lat, "input") + c + counter("compose", perf.compose) +
           counter("pass", perf.passthrough) + counter("rebuild", perf.rebuild) + "\n";
}

// canvasbench <canvas> <grow>: canvas size + grow on every side, then undo; both timed until the
// next full view. Refs follow (canvas_track).
struct CanvasArgs { HWND h; int grow; } canvas_args;
void canvas_grow_ui(LPARAM) {
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    Board* b = board_for(canvas_args.h);
    const uintptr_t doc = b ? sai::view_doc(b->view_obj) : 0;
    int w, hh;
    if (!sai::doc_size(doc, &w, &hh)) return;
    unsigned char op[0x30] = {};
    memcpy(op, reinterpret_cast<void*>(doc + 0x8c0), 16);
    const int nw = w + 2 * canvas_args.grow, nh = hh + 2 * canvas_args.grow, type = 8;
    memcpy(op + 4, &nw, 4); memcpy(op + 8, &nh, 4); memcpy(op + 0x18, &type, 4);
    memcpy(op + 0x1c, &canvas_args.grow, 4); memcpy(op + 0x20, &canvas_args.grow, 4);
    reinterpret_cast<void (*)(uintptr_t, unsigned char*)>(sai::base + sai::host->run_operation)(doc, op);
}

std::string canvasbench(HWND h, int grow) {
    reset_counters();
    canvas_args = {h, grow};
    arm(h, true);
    uint64_t t0 = perf_now_ns();
    run_on_ui(h, &canvas_grow_ui, 0);
    wait_blit(5000);
    const double grow_ms = ms_since(t0);
    const std::string track = counter("track", perf.canvas_track);
    arm(h, true);
    t0 = perf_now_ns();
    run_on_ui(h, &sai_command, 0x200d5);
    wait_blit(5000);
    const double undo_ms = ms_since(t0);
    return fmt("grow_ms=%.1f undo_ms=%.1f ", grow_ms, undo_ms) + track + counter("track_all", perf.canvas_track) + "\n";
}

std::string mem() {
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof pm;
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
    MEMORYSTATUSEX ms{sizeof ms};
    GlobalMemoryStatusEx(&ms);
    size_t refs = 0, pixels = 0;
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        for (auto& [h, b] : boards) {
            refs += b->refs.size();
            for (auto& r : b->refs) pixels += size_t(r->w) * r->h;
        }
    }
    return fmt("ref_fine_mb=%.0f ref_budget_mb=%.0f ", ref_memory_used() / 1048576.0, ref_memory_budget() / 1048576.0) +
           fmt("ws_mb=%.0f peak_ws_mb=%.0f private_mb=%.0f peak_private_mb=%.0f gdi=%lu gdi_peak=%lu sys_free_mb=%.0f refs=%zu ref_mpix=%.1f\n",
               pm.WorkingSetSize / 1048576.0, pm.PeakWorkingSetSize / 1048576.0, pm.PrivateUsage / 1048576.0,
               pm.PeakPagefileUsage / 1048576.0, GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS),
               GetGuiResources(GetCurrentProcess(), 2 /* GR_GDIOBJECTS_PEAK */), ms.ullAvailPhys / 1048576.0, refs, pixels / 1e6);
}

// stress <canvas> <count> <image dir> [mixed]: add or remove "perf_*" refs until there are <count>.
// Images cycle by kind (40% S, 30% HD, 20% 4K, 10% 8K), placed around and on the canvas. Stops
// early when the machine runs low on memory (the user's own SAI2 runs on it too). mixed: some of
// them rotated, half transparent or cropped.
std::string stress(HWND h, int count, const std::wstring& dir, bool mixed) {
    const char* kinds[10] = {"S", "S", "S", "S", "HD", "HD", "HD", "4K", "4K", "8K"};
    int have = 0;
    double W = 0, H = 0;
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(h);
        if (!b) return "error=board\n";
        int w, hh;
        sai::doc_size(sai::view_doc(b->view_obj), &w, &hh);
        W = w; H = hh;
        auto& refs = b->refs;
        refs.erase(std::remove_if(refs.begin(), refs.end(), [&](auto& r) {
                       if (r->name.rfind(L"perf_", 0) != 0) return false;
                       return ++have > count;
                   }), refs.end());
        b->selected.clear();
        if (have > count) { have = count; b->edited(); b->changed(); }
    }
    const uint64_t t0 = perf_now_ns();
    int added = 0;
    bool guard = false;
    for (int i = have; i < count; ++i) {
        MEMORYSTATUSEX ms{sizeof ms};
        GlobalMemoryStatusEx(&ms);
        if (ms.ullAvailPhys < (12ull << 30)) { guard = true; break; }
        const char* k = kinds[i % 10];
        wchar_t path[MAX_PATH];
        swprintf(path, MAX_PATH, L"%ls\\perf_%hs_%d.jpg", dir.c_str(), k, (i / 10) % 4);
        std::string err;
        auto r = load_image(path, &err);
        if (!r) return fmt("error=%s i=%d\n", err.c_str(), i);
        loaded_ref(*r);  // like loading a .refs file
        // Display width a quarter of the canvas width; every fifth ref on the canvas, the rest in
        // bands around it, further out the more there are.
        r->scale = W * 0.25 / r->w;
        const double dw = r->w * r->scale, dh = r->h * r->scale;
        const double t = ((i * 7919) % 1000) / 1000.0, ring = 60 + (i / 20) * dh * 0.6;
        if (i % 5 == 0) { r->x = t * (W - dw); r->y = (((i * 104729) % 1000) / 1000.0) * (H - dh); }
        else if (i % 5 == 1) { r->x = -dw - ring; r->y = t * H - dh / 2; }
        else if (i % 5 == 2) { r->x = W + ring; r->y = t * H - dh / 2; }
        else if (i % 5 == 3) { r->x = t * W - dw / 2; r->y = -dh - ring; }
        else { r->x = t * W - dw / 2; r->y = H + ring; }
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(h);
        if (!b) return "error=board\n";
        r->id = next_ref_id();
        if (mixed && i % 3 == 0) r->set_rot(15 + i % 150);  // the 0.4.0 edits, spread over the refs
        if (mixed && i % 4 == 0) r->opacity = 128;
        if (mixed && i % 5 == 1) { r->crop[0] = r->w / 8; r->crop[1] = r->h / 8; r->crop[2] = r->w - r->w / 8; r->crop[3] = r->h - r->h / 8; }
        b->refs.push_back(std::move(r));
        ++added;
    }
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        if (Board* b = board_for(h); b && added) { b->edited(); b->changed(); }
    }
    return fmt("count=%d added=%d add_ms=%.0f memguard=%d\n", have + added, added, ms_since(t0), guard);
}

std::wstring widen(const char* s) {
    wchar_t w[1024];
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 1024);
    return w;
}

// cachediff <canvas>: compare the cache as the incremental paths left it with a full re-render
// in the same quality, inside the refs' region. Any difference is a rendering bug.
std::string cachediff_result;
void cachediff_ui(LPARAM hw) {
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    Board* b = board_for(HWND(hw));
    sai::View v;
    RECT client;
    GetClientRect(HWND(hw), &client);
    if (!b || !b->cache_dc || !b->ref_view(&v) || !b->update_cache(b->cache_dc, v, client.right, client.bottom)) {
        cachediff_result = "error=nocache\n";
        return;
    }
    GdiFlush();
    const std::vector<uint32_t> before(b->cache_bits, b->cache_bits + size_t(b->cache_w) * b->cache_h);
    const bool rough = b->rough;
    // The cache may legitimately mix both qualities (a pan shifts full-quality pixels and adds
    // fast strips): a pixel is right if it matches a full render in either quality.
    auto full = [&](bool fast) {
        b->cache_version = 0;
        b->last_render = fast ? GetTickCount() : 0;
        b->update_cache(b->cache_dc, v, client.right, client.bottom);
        GdiFlush();
        return std::vector<uint32_t>(b->cache_bits, b->cache_bits + before.size());
    };
    const std::vector<uint32_t> nearest = full(true), smooth = full(false);
    size_t inside = 0, diff = 0, coverage = 0;
    auto apart = [](uint32_t p, uint32_t q) {
        auto d = [&](int s) { return std::abs(int((p >> s) & 255) - int((q >> s) & 255)); };
        return std::max({d(0), d(8), d(16)}) > 24;
    };
    for (size_t i = 0; i < before.size(); ++i) {
        const uint32_t p = before[i];
        if ((p >> 24) != (smooth[i] >> 24)) { ++coverage; continue; }
        if (!p) continue;
        ++inside;
        if (apart(p, nearest[i]) && apart(p, smooth[i])) ++diff;
    }
    const bool same_rgn = coverage == 0;
    cachediff_result = fmt("same_region=%d pixels=%zu differing=%zu rough=%d\n", same_rgn, inside, diff, rough);
}

// frameshot <canvas> <file.bmp>: SAI's last full frame with the refs composed in, exactly as
// presented, written as a BMP (no screen capture needed, so it works with the screen locked).
std::string frameshot_result;
std::string frameshot_path;
void frameshot_ui(LPARAM hw) {
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    Board* b = board_for(HWND(hw));
    RECT rc;
    GetClientRect(HWND(hw), &rc);
    if (!b || !b->clean_valid) { frameshot_result = "error=noframe\n"; return; }
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), rc.right, -rc.bottom, 1, 32, BI_RGB};
    void* bits = nullptr;
    HDC wdc = GetDC(b->hwnd), mem = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mem, bmp);
    Blit clean;
    clean.kind = Blit::DC;
    clean.w = rc.right; clean.h = rc.bottom;
    clean.src = b->clean_dc;
    b->compose(mem, rc, clean);
    GdiFlush();
    const DWORD size = DWORD(rc.right) * rc.bottom * 4;
    BITMAPFILEHEADER fh{0x4d42, DWORD(sizeof fh + sizeof bi.bmiHeader + size), 0, 0, sizeof fh + sizeof bi.bmiHeader};
    FILE* f = fopen(frameshot_path.c_str(), "wb");
    if (f) { fwrite(&fh, sizeof fh, 1, f); fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f); fwrite(bits, size, 1, f); fclose(f); }
    SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem); ReleaseDC(b->hwnd, wdc);
    frameshot_result = f ? fmt("ok %ldx%ld\n", rc.right, rc.bottom) : "error=file\n";
}

// pick <canvas> <doc x> <doc y>: what the eyedropper would get from the refs there.
std::string pick_at(HWND h, double x, double y) {
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    Board* b = board_for(h);
    sai::View v;
    if (!b || !b->ref_view(&v)) return "hit=0\n";
    RefImage* r = b->hit_doc(v, x, y);
    uint32_t c = 0;
    if (!r) return "hit=0\n";
    const bool ok = b->pick_doc(v, x, y, &c);
    return fmt("hit=%d picked=%d argb=%08x alpha_copy=%d\n", r->id, ok, c, !r->argb.empty());
}

}  // namespace

void perf_on_blit(HWND hwnd, bool full_view) {
    if (hwnd == watched.load() && (full_view || !want_full)) SetEvent(blit_event);
}

// Returns "" when the command is not a perf command.
std::string perf_command(const char* cmd, const char* args) {
    unsigned long long h = 0;
    if (!strcmp(cmd, "pstats")) {
        char what[16] = {};
        sscanf(args, "%15s", what);
        if (!strcmp(what, "reset")) reset_counters();
        return all_counters() + "\n";
    }
    if (!strcmp(cmd, "frames")) {
        char kind[16] = {}; int n = 0;
        if (sscanf(args, "%llx %15s %d", &h, kind, &n) != 3) return "usage: frames <canvas> pan|zoom|rotate <n>\n";
        return frames(HWND(h), kind, n);
    }
    if (!strcmp(cmd, "dragbench")) {
        DragArgs& a = drag_args;
        a = {};
        if (sscanf(args, "%llx %d %d %d %d %d", &h, &a.id, &a.dx, &a.dy, &a.steps, &a.group) != 6)
            return "usage: dragbench <canvas> <ref id> <dx> <dy> <steps> <group>\n";
        a.h = HWND(h);
        reset_counters();
        CpuWindow cpu;
        run_on_ui(a.h, &drag_ui, 0);
        if (!a.ok) return "error=ref\n";
        return fmt("steps=%d group=%d ", a.steps, a.group) + summary(a.lat, "step") + cpu.done() + counter("rebuild", perf.rebuild) +
               counter("compose", perf.compose) + "\n";
    }
    if (!strcmp(cmd, "brushbench")) {
        int cx, cy, dx, dy, steps, interval;
        if (sscanf(args, "%llx %d %d %d %d %d %d", &h, &cx, &cy, &dx, &dy, &steps, &interval) != 7)
            return "usage: brushbench <canvas> <cx> <cy> <dx> <dy> <steps> <interval ms>\n";
        return brush(HWND(h), cx, cy, dx, dy, steps, interval);
    }
    if (!strcmp(cmd, "canvasbench")) {
        int grow = 0;
        if (sscanf(args, "%llx %d", &h, &grow) != 2) return "usage: canvasbench <canvas> <grow>\n";
        return canvasbench(HWND(h), grow);
    }
    if (!strcmp(cmd, "mem")) return mem();
    if (!strcmp(cmd, "stress")) {
        int count = 0; char dir[512] = {}, mode[16] = {};
        if (sscanf(args, "%llx %d %511s %15s", &h, &count, dir, mode) < 3) return "usage: stress <canvas> <count> <image dir> [mixed]\n";
        return stress(HWND(h), count, widen(dir), !strcmp(mode, "mixed"));
    }
    if (!strcmp(cmd, "refsload")) {
        char path[512] = {};
        if (sscanf(args, "%511s", path) != 1) return "usage: refsload <file.refs>\n";
        uint64_t bytes = 0;
        const uint64_t t0 = perf_now_ns();
        const int n = probe_refs_load(widen(path), &bytes);
        return fmt("refs=%d bytes=%llu load_ms=%.0f\n", n, (unsigned long long)bytes, ms_since(t0));
    }
    if (!strcmp(cmd, "touchrefs")) {
        // Mark the refs edited so the persistence thread rewrites the .refs file.
        if (sscanf(args, "%llx", &h) != 1) return "usage: touchrefs <canvas>\n";
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(HWND(h));
        if (!b) return "error=board\n";
        b->edited();
        return "ok\n";
    }
    if (!strcmp(cmd, "cachediff")) {
        if (sscanf(args, "%llx", &h) != 1) return "usage: cachediff <canvas>\n";
        cachediff_result = "error=timeout\n";
        run_on_ui(HWND(h), &cachediff_ui, LPARAM(h));
        return cachediff_result;
    }
    if (!strcmp(cmd, "doc2client")) {
        double x, y;
        if (sscanf(args, "%llx %lf %lf", &h, &x, &y) != 3) return "usage: doc2client <canvas> <x> <y>\n";
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(HWND(h));
        sai::View v;
        if (!b || !b->ref_view(&v)) return "error=view\n";
        const POINT p = sai::to_client(v, x, y);
        return fmt("cx=%ld cy=%ld doc_w=%d doc_h=%d\n", p.x, p.y, v.doc_w, v.doc_h);
    }
    if (!strcmp(cmd, "frameshot")) {
        char path[512] = {};
        if (sscanf(args, "%llx %511s", &h, path) != 2) return "usage: frameshot <canvas> <file.bmp>\n";
        frameshot_path = path;
        frameshot_result = "error=timeout\n";
        run_on_ui(HWND(h), &frameshot_ui, LPARAM(h));
        return frameshot_result;
    }
    if (!strcmp(cmd, "viewpx")) {
        // viewpx <canvas> <doc x> <doc y>: the pixel that view's window shows for a doc point
        double x, y;
        if (sscanf(args, "%llx %lf %lf", &h, &x, &y) != 3) return "usage: viewpx <canvas> <x> <y>\n";
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(HWND(h));
        sai::View v;
        if (!b || !b->ref_view(&v)) return "error=view\n";
        const POINT p = sai::to_client(v, x, y);
        HDC dc = GetDC(b->hwnd);
        const COLORREF c = GetPixel(dc, p.x, p.y);
        ReleaseDC(b->hwnd, dc);
        return fmt("cx=%ld cy=%ld rgb=%02x%02x%02x\n", p.x, p.y, GetRValue(c), GetGValue(c), GetBValue(c));
    }
    if (!strcmp(cmd, "pick")) {
        double x, y;
        if (sscanf(args, "%llx %lf %lf", &h, &x, &y) != 3) return "usage: pick <canvas> <x> <y>\n";
        return pick_at(HWND(h), x, y);
    }
    if (!strcmp(cmd, "settool")) {
        // settool <canvas> <tool command id>: e.g. pick a tool through SAI's command table
        unsigned id = 0;
        if (sscanf(args, "%llx %x", &h, &id) != 2) return "usage: settool <canvas> <hex id>\n";
        run_on_ui(HWND(h), &sai_command, id);
        return fmt("tool=%d\n", sai::current_tool());
    }
    return "";
}
