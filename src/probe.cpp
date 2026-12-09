// Diagnostic command server for the isolated SAI2 test copy (debug tooling, not product code).
// Serves line commands on 127.0.0.1:47811 for reverse engineering from SSH.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <shlobj.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <algorithm>
#include "board.h"
#include <atomic>
#include "input.h"
#include "transfer.h"
#include "sai.h"
#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 2
#endif

int probe_pointer_stats(int which);  // input.cpp
std::string perf_command(const char* cmd, const char* args);  // probe_perf.cpp
std::string probe_blit_log();  // main.cpp
extern std::atomic<bool> probe_persist_paused;  // refsfile.cpp
extern std::wstring probe_closing_path;

namespace {
using sai::base;
using sai::safe_read;

// ---- helpers ------------------------------------------------------------
std::string fmt(const char* f, ...) {
    char buf[1024];
    va_list ap; va_start(ap, f); vsnprintf(buf, sizeof buf, f, ap); va_end(ap);
    return buf;
}

BOOL CALLBACK list_child(HWND h, LPARAM p) {
    auto& out = *reinterpret_cast<std::string*>(p);
    wchar_t cls[64], title[64];
    GetClassNameW(h, cls, 64); GetWindowTextW(h, title, 64);
    RECT r; GetWindowRect(h, &r);
    char c8[128], t8[128];
    WideCharToMultiByte(CP_UTF8, 0, cls, -1, c8, 128, nullptr, nullptr);
    WideCharToMultiByte(CP_UTF8, 0, title, -1, t8, 128, nullptr, nullptr);
    out += fmt("%p parent=%p vis=%d %s \"%s\" [%ld,%ld %ldx%ld] user=%llx\n", h, GetParent(h), IsWindowVisible(h), c8, t8,
               r.left, r.top, r.right - r.left, r.bottom - r.top, (unsigned long long)GetWindowLongPtrW(h, GWLP_USERDATA));
    return TRUE;
}
BOOL CALLBACK list_top(HWND h, LPARAM p) {
    DWORD pid; GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    list_child(h, p);
    EnumChildWindows(h, list_child, p);
    return TRUE;
}

bool save_bmp(const char* path, HWND hwnd) {
    RECT r;
    if (hwnd) GetWindowRect(hwnd, &r);
    else r = {GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
              GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN),
              GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
    const int w = r.right - r.left, h = r.bottom - r.top;
    HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 24, BI_RGB};
    void* bits; HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mem, bmp);
    // SAI ignores WM_PRINT, so read the screen, but only the window's own rect while it is
    // temporarily topmost: other apps on the desktop never end up in captures.
    if (!hwnd) { SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr, screen); return false; }
    const bool was_topmost = GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST;
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    Sleep(300);
    BitBlt(mem, 0, 0, w, h, screen, r.left, r.top, SRCCOPY);
    if (!was_topmost) SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    GdiFlush();
    const int stride = (w * 3 + 3) & ~3;
    BITMAPFILEHEADER fh{0x4d42, DWORD(sizeof fh + sizeof bi.bmiHeader + stride * h), 0, 0, sizeof fh + sizeof bi.bmiHeader};
    FILE* f = fopen(path, "wb");
    bool ok = f != nullptr;
    if (f) { fwrite(&fh, sizeof fh, 1, f); fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f); fwrite(bits, stride, h, f); fclose(f); }
    SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem); ReleaseDC(nullptr, screen);
    return ok;
}

// Deepest visible child of root under a point given relative to root's window rect.
HWND child_at(HWND root, int x, int y, POINT* client) {
    RECT r; GetWindowRect(root, &r);
    POINT screen{r.left + x, r.top + y};
    HWND h = root;
    for (;;) {
        POINT c = screen; ScreenToClient(h, &c);
        HWND next = ChildWindowFromPointEx(h, c, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
        if (!next || next == h) break;
        h = next;
    }
    *client = screen; ScreenToClient(h, client);
    return h;
}

// ---- value scanning -----------------------------------------------------
std::vector<uintptr_t> hits;
template <class T> bool approx(uintptr_t a, double v, double tol) {
    T x; return safe_read(a, &x, sizeof x) && x == x && (double(x) - v) <= tol && (v - double(x)) <= tol;
}
std::string scan(char type, double v, double tol, bool fresh) {
    std::vector<uintptr_t> next;
    auto test = [&](uintptr_t a) {
        return type == 'd' ? approx<double>(a, v, tol) : type == 'f' ? approx<float>(a, v, tol) : approx<int32_t>(a, v, tol);
    };
    if (fresh) {
        MEMORY_BASIC_INFORMATION mbi;
        const size_t step = type == 'd' ? 8 : 4, size = step;
        for (uintptr_t a = 0x10000; VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi); a = uintptr_t(mbi.BaseAddress) + mbi.RegionSize) {
            if (mbi.State != MEM_COMMIT || !(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) || (mbi.Protect & PAGE_GUARD)) continue;
            if (mbi.Type != MEM_PRIVATE && !(uintptr_t(mbi.BaseAddress) >= base && uintptr_t(mbi.BaseAddress) < base + 0x600000)) continue;
            auto* p = static_cast<unsigned char*>(mbi.BaseAddress);
            for (size_t o = 0; o + size <= mbi.RegionSize; o += step) {
                double x;
                if (type == 'd') x = *reinterpret_cast<double*>(p + o);
                else if (type == 'f') x = *reinterpret_cast<float*>(p + o);
                else x = *reinterpret_cast<int32_t*>(p + o);
                if (x == x && x - v <= tol && v - x <= tol) next.push_back(uintptr_t(p + o));
                if (next.size() > 5000000) break;
            }
        }
    } else {
        for (auto a : hits) if (test(a)) next.push_back(a);
    }
    hits.swap(next);
    std::string out = fmt("%zu hits\n", hits.size());
    for (size_t i = 0; i < hits.size() && i < 64; ++i) out += fmt("%llx%s\n", (unsigned long long)hits[i], hits[i] >= base && hits[i] < base + 0x600000 ? fmt(" (exe+%llx)", (unsigned long long)(hits[i] - base)).c_str() : "");
    return out;
}

// ---- snapshot diffing: find values that toggle with a UI action -----------
struct Region { uintptr_t base; std::vector<uint32_t> words; };
std::vector<Region> snapshot;
struct Cand { uintptr_t addr; uint32_t old_v, new_v; };
std::vector<Cand> cands;

std::string take_snapshot() {
    snapshot.clear(); cands.clear();
    size_t total = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi); a = uintptr_t(mbi.BaseAddress) + mbi.RegionSize) {
        if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) || !(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY))) continue;
        const bool exe = uintptr_t(mbi.BaseAddress) >= base && uintptr_t(mbi.BaseAddress) < base + 0x600000;
        if (mbi.Type != MEM_PRIVATE && !exe) continue;
        // SAI reserves huge pixel pools; UI state lives in small heap regions. Bounded so the
        // probe never throws bad_alloc inside the host (mingw unwinding there kills SAI).
        if (mbi.RegionSize > (64ull << 20) || total + mbi.RegionSize > (6ull << 30)) continue;
        Region r{uintptr_t(mbi.BaseAddress), std::vector<uint32_t>(mbi.RegionSize / 4)};
        if (!safe_read(r.base, r.words.data(), mbi.RegionSize)) continue;
        total += mbi.RegionSize;
        snapshot.push_back(std::move(r));
    }
    return fmt("%zu regions, %zu MB\n", snapshot.size(), total >> 20);
}

std::string diff_step(const char* mode) {
    if (!strcmp(mode, "changed")) {
        cands.clear();
        for (auto& r : snapshot) {
            std::vector<uint32_t> now(r.words.size());
            if (!safe_read(r.base, now.data(), now.size() * 4)) continue;
            for (size_t i = 0; i < now.size(); ++i)
                if (now[i] != r.words[i] && cands.size() < 2000000) cands.push_back({r.base + i * 4, r.words[i], now[i]});
        }
    } else {
        const bool back = !strcmp(mode, "back");
        std::vector<Cand> keep;
        for (auto& c : cands) {
            uint32_t v;
            if (safe_read(c.addr, &v, 4) && v == (back ? c.old_v : c.new_v)) keep.push_back(c);
        }
        cands.swap(keep);
    }
    std::string out = fmt("%zu candidates\n", cands.size());
    for (size_t i = 0; i < cands.size() && i < 80; ++i)
        out += fmt("%llx old=%08x new=%08x\n", (unsigned long long)cands[i].addr, cands[i].old_v, cands[i].new_v);
    return out;
}

// ---- running code on SAI's UI thread --------------------------------------
constexpr UINT WM_RB_CALL = WM_APP + 0x351;
WNDPROC root_proc;
HWND root_hwnd;

LRESULT CALLBACK root_hook(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_RB_CALL) {
        sai::set_fg(uint32_t(wp));
        return 1;
    }
    return CallWindowProcW(root_proc, h, m, wp, lp);
}

BOOL CALLBACK find_root(HWND h, LPARAM p) {
    DWORD pid; GetWindowThreadProcessId(h, &pid);
    wchar_t cls[32];
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h) || !GetClassNameW(h, cls, 32) || wcscmp(cls, L"sflRootWindow")) return TRUE;
    RECT r; GetWindowRect(h, &r);
    if (r.right - r.left < 600) return TRUE;
    *reinterpret_cast<HWND*>(p) = h;
    return FALSE;
}

std::string fg_now() { uint32_t now = 0; safe_read(base + sai::host->fg_argb, &now, 4); return fmt("fg argb=%08x\n", now); }

std::string set_fg(uint32_t rgb) {
    if (!root_proc) {
        EnumWindows(find_root, LPARAM(&root_hwnd));
        if (!root_hwnd) return "no root window\n";
        root_proc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(root_hwnd, GWLP_WNDPROC, LONG_PTR(root_hook)));
    }
    DWORD_PTR r = 0;
    SendMessageTimeoutW(root_hwnd, WM_RB_CALL, 0xff000000u | rgb, 0, SMTO_ABORTIFHUNG, 3000, &r);
    return fg_now();
}

// ---- reference board commands ---------------------------------------------
std::wstring widen(const char* s) {
    wchar_t w[1024];
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 1024);
    return w;
}

std::atomic<unsigned> watch_n{0};
uintptr_t watch_rip[64];
std::atomic<uint64_t> watch_hits[64];
double watch_last[64];

LONG CALLBACK watch_handler(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(e->ContextRecord->Dr6 & 3)) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t rip = e->ContextRecord->Rip;
    const unsigned n = std::min(watch_n.load(), 64u);
    unsigned i = 0;
    while (i < n && watch_rip[i] != rip) ++i;
    if (i == n && n < 64) { watch_rip[n] = rip; ++watch_n; }
    if (i < 64) ++watch_hits[i];
    e->ContextRecord->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

std::string list_refs() {
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    std::string out;
    for (auto& [hwnd, b] : boards) {
        std::string sel;
        for (int id : b->selected) sel += fmt("%d,", id);
        out += fmt("board hwnd=%p view=%llx refs=%zu selected=%s doc=%dx%d hist=%zu/%zu floating=%d\n", hwnd, (unsigned long long)b->view_obj, b->refs.size(), sel.c_str(), b->doc_w, b->doc_h, b->canvas_pos, b->canvas_history.size(), b->floating);
        out += fmt("  hover=%d crop_id=%d active=%d box=%.0f,%.0f,%.0f,%.0f\n", b->hover_id, b->crop_id, hwnd == active_canvas, b->crop_box[0], b->crop_box[1], b->crop_box[2], b->crop_box[3]);
        for (auto& r : b->refs)
            out += fmt("  ref %d %dx%d at %.1f,%.1f scale %.3f rot %.2f crop %d,%d,%d,%d flip %d,%d opacity %d locked %d low %d fixed %d\n", r->id, r->w, r->h, r->x, r->y, r->scale, r->rot,
                       r->crop[0], r->crop[1], r->crop[2], r->crop[3], r->flip_h, r->flip_v, r->opacity, r->locked, r->keep_low, r->fixed_size);
    }
    return out.empty() ? "no boards\n" : out;
}

std::string add_ref(const char* args) {
    char path[512] = {};
    double x = 0, y = 0, scale = 0;
    const int n = sscanf(args, "%511s %lf %lf %lf", path, &x, &y, &scale);
    if (n < 1) return "usage: addref <path> [x y [scale]]\n";
    std::string err;
    auto ref = load_image(widen(path), &err);
    if (!ref) return err + "\n";
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    if (boards.empty()) return "no canvas yet\n";
    Board& b = boards.count(active_canvas) ? *boards[active_canvas] : *boards.begin()->second;
    sai::View v;
    if (!b.ref_view(&v)) return "view unreadable\n";
    std::vector<std::unique_ptr<RefImage>> items;
    items.push_back(std::move(ref));
    const double at[2] = {x, y};
    b.add(std::move(items), n >= 3 ? at : nullptr);
    if (scale > 0) b.refs.back()->scale = scale;
    return fmt("ref %d\n", b.refs.back()->id);
}

// refset <id> [rot=deg] [crop=l,t,r,b] [fliph=0|1] [flipv=0|1] [opacity=n] [lock=0|1]: state for tests
std::string ref_set(const char* args) {
    int id = 0, n = 0;
    if (sscanf(args, "%d%n", &id, &n) != 1) return "usage: refset <id> [rot= crop= fliph= flipv= opacity= lock=]\n";
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    for (auto& [hwnd, b] : boards) {
        RefImage* r = b->find(id);
        sai::View v;
        if (!r || !b->ref_view(&v)) continue;
        char token[64];
        for (const char* p = args + n; sscanf(p, "%63s%n", token, &n) == 1; p += n) {
            double d; int a, c, e, f;
            if (sscanf(token, "rot=%lf", &d) == 1) r->set_rot(d);
            else if (sscanf(token, "crop=%d,%d,%d,%d", &a, &c, &e, &f) == 4) r->set_crop(a, c, e, f, v);
            else if (sscanf(token, "fliph=%d", &a) == 1) r->flip_h = a;
            else if (sscanf(token, "flipv=%d", &a) == 1) r->flip_v = a;
            else if (sscanf(token, "opacity=%d", &a) == 1) r->opacity = uint8_t(a);
            else if (sscanf(token, "lock=%d", &a) == 1) r->locked = a;
            else return "unknown " + std::string(token) + "\n";
        }
        b->edited();
        b->changed();
        return "ok\n";
    }
    return "no such ref\n";
}

// ---- command dispatch ---------------------------------------------------
std::string run(const std::string& line) {
    char cmd[32] = {};
    sscanf(line.c_str(), "%31s", cmd);
    const char* args = line.c_str() + strlen(cmd);
    if (std::string r = perf_command(cmd, args); !r.empty()) return r;
    if (!strcmp(cmd, "ping")) return fmt("pong pid=%lu base=%llx sai=%s\n", GetCurrentProcessId(), (unsigned long long)base, sai::host->name);
    if (!strcmp(cmd, "wins")) { std::string out; EnumWindows(list_top, LPARAM(&out)); return out; }
    if (!strcmp(cmd, "read")) {
        unsigned long long a = 0; unsigned n = 0;
        if (sscanf(args, "%llx %x", &a, &n) != 2 || n > 0x10000) return "usage: read <hexaddr> <hexlen>\n";
        std::vector<unsigned char> buf(n);
        if (!safe_read(uintptr_t(a), buf.data(), n)) return "unreadable\n";
        std::string out;
        for (unsigned i = 0; i < n; ++i) out += fmt("%02x", buf[i]);
        return out + "\n";
    }
    if (!strcmp(cmd, "write")) {
        unsigned long long a = 0; char hex[8192] = {};
        if (sscanf(args, "%llx %8191s", &a, hex) != 2) return "usage: write <hexaddr> <hexbytes>\n";
        std::vector<unsigned char> buf;
        for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) { unsigned v; sscanf(hex + i, "%2x", &v); buf.push_back((unsigned char)v); }
        SIZE_T done = 0;
        return WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(a), buf.data(), buf.size(), &done) ? "ok\n" : "failed\n";
    }
    if (!strcmp(cmd, "scan") || !strcmp(cmd, "next")) {
        char type = 0; double v = 0, tol = 0;
        if (sscanf(args, " %c %lf %lf", &type, &v, &tol) < 2) return "usage: scan|next d|f|i value [tol]\n";
        return scan(type, v, tol, !strcmp(cmd, "scan"));
    }
    if (!strcmp(cmd, "shot")) {
        unsigned long long h = 0; char path[512] = {};
        if (sscanf(args, "%511s %llx", path, &h) < 1) return "usage: shot <path> [hwnd]\n";
        return save_bmp(path, reinterpret_cast<HWND>(h)) ? "ok\n" : "failed\n";
    }
    if (!strcmp(cmd, "post") || !strcmp(cmd, "send")) {
        unsigned long long h = 0, wp = 0, lp = 0; unsigned msg = 0;
        if (sscanf(args, "%llx %x %llx %llx", &h, &msg, &wp, &lp) != 4) return "usage: post|send <hwnd> <msg> <wp> <lp> (hex)\n";
        if (!strcmp(cmd, "post")) return PostMessageW(HWND(h), msg, WPARAM(wp), LPARAM(lp)) ? "ok\n" : "failed\n";
        DWORD_PTR r = 0;
        SendMessageTimeoutW(HWND(h), msg, WPARAM(wp), LPARAM(lp), SMTO_ABORTIFHUNG, 3000, &r);
        return fmt("%llx\n", (unsigned long long)r);
    }
    if (!strcmp(cmd, "click") || !strcmp(cmd, "drag")) {
        unsigned long long root = 0; int x = 0, y = 0, x2 = 0, y2 = 0;
        unsigned mods = 0;  // MK_CONTROL=8, MK_SHIFT=4
        const bool drag = !strcmp(cmd, "drag");
        if (drag ? sscanf(args, "%llx %d %d %d %d %x", &root, &x, &y, &x2, &y2, &mods) < 5 : sscanf(args, "%llx %d %d %x", &root, &x, &y, &mods) < 3)
            return "usage: click <root> x y [mods] | drag <root> x1 y1 x2 y2 [mods]   (coords relative to root rect)\n";
        POINT c; HWND h = child_at(HWND(root), x, y, &c);
        auto lp = [](POINT p) { return LPARAM(MAKELONG(short(p.x), short(p.y))); };
        PostMessageW(h, WM_MOUSEMOVE, mods, lp(c));
        PostMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON | mods, lp(c));
        if (drag) {
            for (int i = 1; i <= 10; ++i) {
                POINT p{c.x + (x2 - x) * i / 10, c.y + (y2 - y) * i / 10};
                Sleep(15); PostMessageW(h, WM_MOUSEMOVE, MK_LBUTTON | mods, lp(p));
            }
            c = {c.x + x2 - x, c.y + y2 - y};
        }
        PostMessageW(h, WM_LBUTTONUP, mods, lp(c));
        return fmt("%p client=%ld,%ld\n", h, c.x, c.y);
    }
    if (!strcmp(cmd, "key")) {
        unsigned long long h = 0; unsigned vk = 0, mods = 0;
        if (sscanf(args, "%llx %x %x", &h, &vk, &mods) < 2) return "usage: key <hwnd> <vk> [mods: 1=ctrl 2=shift 4=alt]\n";
        const unsigned mvk[] = {VK_CONTROL, VK_SHIFT, VK_MENU};
        for (int i = 0; i < 3; ++i) if (mods & (1 << i)) PostMessageW(HWND(h), WM_KEYDOWN, mvk[i], 1);
        PostMessageW(HWND(h), WM_KEYDOWN, vk, 1); PostMessageW(HWND(h), WM_KEYUP, vk, 0xC0000001);
        for (int i = 2; i >= 0; --i) if (mods & (1 << i)) PostMessageW(HWND(h), WM_KEYUP, mvk[i], 0xC0000001);
        return "ok\n";
    }
    if (!strcmp(cmd, "scanw") || !strcmp(cmd, "scanq")) {
        // scanw <utf8 text>: UTF-16 occurrences; scanq <hex>: qword occurrences (pointers)
        std::vector<unsigned char> needle;
        if (!strcmp(cmd, "scanw")) {
            const std::wstring w = widen(args + 1);
            needle.assign(reinterpret_cast<const unsigned char*>(w.data()), reinterpret_cast<const unsigned char*>(w.data() + w.size()));
        } else {
            unsigned long long q = 0; sscanf(args, "%llx", &q);
            needle.assign(reinterpret_cast<unsigned char*>(&q), reinterpret_cast<unsigned char*>(&q) + 8);
        }
        std::string out; int n = 0;
        MEMORY_BASIC_INFORMATION mbi;
        for (uintptr_t a = 0x10000; n < 64 && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi); a = uintptr_t(mbi.BaseAddress) + mbi.RegionSize) {
            if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.RegionSize > (256u << 20)) continue;
            auto* p = static_cast<unsigned char*>(mbi.BaseAddress);
            const size_t step = !strcmp(cmd, "scanq") ? 8 : 2;
            for (size_t o = 0; o + needle.size() <= mbi.RegionSize && n < 64; o += step)
                if (!memcmp(p + o, needle.data(), needle.size())) { out += fmt("%llx\n", (unsigned long long)(uintptr_t(p) + o)); ++n; }
        }
        return out.empty() ? "none\n" : out;
    }
    if (!strcmp(cmd, "command") || !strcmp(cmd, "canvasop")) {
        // command <canvas> <id>: run SAI's handler for a menu command id (e.g. 200d5 undo, 200d6 redo)
        // canvasop <canvas> <type> <w> <h> <ox> <oy> [mode]: run a document operation like SAI's menus
        static int args_[7];
        unsigned long long h = 0;
        memset(args_, 0, sizeof args_);
        if (!strcmp(cmd, "command")) {
            if (sscanf(args, "%llx %x", &h, &args_[0]) != 2) return "usage: command <canvas> <hex id>\n";
            auto run = [](LPARAM) {
                const int id = sai::host->command_id(args_[0]);
                const uintptr_t table = base + sai::host->command_table;
                for (auto* e = reinterpret_cast<uint64_t*>(table); e < reinterpret_cast<uint64_t*>(table + 0x1000); e += 2)
                    if ((e[0] & 0xffffffff) == unsigned(id) && e[1]) { reinterpret_cast<void (*)(int)>(e[1])(id); return; }
            };
            SendMessageTimeoutW(HWND(h), WM_APP + 0x354, WPARAM(+run), 0, SMTO_ABORTIFHUNG, 20000, nullptr);
            return "ok\n";
        }
        if (sscanf(args, "%llx %d %d %d %d %d %d", &h, &args_[0], &args_[1], &args_[2], &args_[3], &args_[4], &args_[5]) < 6)
            return "usage: canvasop <canvas> <type> <w> <h> <ox> <oy> [mode]\n";
        args_[6] = int(h & 0x7fffffff);
        auto run = [](LPARAM) {
            uintptr_t doc = 0;
            {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                Board* b = board_for(HWND(uintptr_t(args_[6])));
                doc = b ? sai::view_doc(b->view_obj) : 0;
            }
            if (!doc) return;
            unsigned char op[0x30] = {};
            memcpy(op, reinterpret_cast<void*>(doc + 0x8c0), 16);
            memcpy(op + 4, &args_[1], 4); memcpy(op + 8, &args_[2], 4);
            memcpy(op + 0x18, &args_[0], 4);
            if (args_[0] == 8) { memcpy(op + 0x1c, &args_[3], 4); memcpy(op + 0x20, &args_[4], 4); }
            if (args_[0] == 9) memcpy(op + 0x28, &args_[5], 4);
            reinterpret_cast<void (*)(uintptr_t, unsigned char*)>(base + sai::host->run_operation)(doc, op);
        };
        SendMessageTimeoutW(HWND(h), WM_APP + 0x354, WPARAM(+run), 0, SMTO_ABORTIFHUNG, 20000, nullptr);
        return "ok\n";
    }
    if (!strcmp(cmd, "uisend")) {
        // uisend <hwnd> <msg> <wp> <lp> (hex): SendMessage from SAI's UI thread (same-thread call)
        static unsigned long long a[4];
        if (sscanf(args, "%llx %llx %llx %llx", &a[0], &a[1], &a[2], &a[3]) != 4) return "usage: uisend <hwnd> <msg> <wp> <lp>\n";
        auto run = [](LPARAM) { SendMessageW(HWND(a[0]), UINT(a[1]), WPARAM(a[2]), LPARAM(a[3])); };
        SendMessageTimeoutW(HWND(a[0]), WM_APP + 0x354, WPARAM(+run), 0, SMTO_ABORTIFHUNG, 5000, nullptr);
        return "ok\n";
    }
    if (!strcmp(cmd, "bench")) {
        // bench <canvas>: time a full ref re-render (what every pan / zoom / rotate costs)
        unsigned long long h = 0; sscanf(args, "%llx", &h);
        static double ms[3];
        auto run = [](LPARAM hw) {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            Board* b = board_for(HWND(hw));
            if (!b) return;
            RECT rc; GetClientRect(b->hwnd, &rc);
            sai::View v;
            if (!b->ref_view(&v)) return;
            HDC wdc = GetDC(b->hwnd);
            LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f);
            for (int i = 0; i < 3; ++i) {
                b->cache_version = 0;  // force the rebuild a view change causes
                b->last_render = 0;    // in full quality
                QueryPerformanceCounter(&t0);
                b->update_cache(wdc, v, rc.right, rc.bottom);
                QueryPerformanceCounter(&t1);
                ms[i] = (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
            }
            ReleaseDC(b->hwnd, wdc);
        };
        SendMessageTimeoutW(HWND(h), WM_APP + 0x354, WPARAM(+run), LPARAM(h), SMTO_ABORTIFHUNG, 60000, nullptr);
        return fmt("rebuild ms: %.1f %.1f %.1f\n", ms[0], ms[1], ms[2]);
    }
    if (!strcmp(cmd, "focus")) {
        unsigned long long h = 0; sscanf(args, "%llx", &h);
        static char out[256];
        auto run = [](LPARAM) {
            HWND f = GetFocus();
            wchar_t cls[64] = {}; GetClassNameW(f, cls, 64);
            char c8[128]; WideCharToMultiByte(CP_UTF8, 0, cls, -1, c8, 128, nullptr, nullptr);
            snprintf(out, sizeof out, "focus=%p class=%s parent=%p\n", (void*)f, c8, (void*)GetParent(f));
        };
        SendMessageTimeoutW(HWND(h), WM_APP + 0x354, WPARAM(+run), 0, SMTO_ABORTIFHUNG, 5000, nullptr);
        return out;
    }
    if (!strcmp(cmd, "ptr")) {
        return fmt("pointer msgs=%d downs_on_refs=%d\n", probe_pointer_stats(0), probe_pointer_stats(1));
    }
    if (!strcmp(cmd, "tool")) {
        uintptr_t t = 0;
        safe_read(base + sai::host->current_tool, &t, 8);
        int mode = -1;
        safe_read(base + sai::host->edit_mode, &mode, 4);
        return fmt("tool=%d obj=%llx base=%llx mode47a180=%d\n", sai::current_tool(), (unsigned long long)t, (unsigned long long)base, mode);
    }
    if (!strcmp(cmd, "menu")) {
        // menu <root hwnd>: native menu items with command ids
        unsigned long long h = 0; sscanf(args, "%llx", &h);
        std::string out;
        struct W { static void walk(HMENU m, int depth, std::string& out) {
            for (int i = 0, n = GetMenuItemCount(m); i < n; ++i) {
                wchar_t t[128] = {}; char t8[256];
                GetMenuStringW(m, i, t, 128, MF_BYPOSITION);
                WideCharToMultiByte(CP_UTF8, 0, t, -1, t8, 256, nullptr, nullptr);
                out += fmt("%*s%x %s\n", depth * 2, "", GetMenuItemID(m, i), t8);
                if (HMENU sub = GetSubMenu(m, i)) walk(sub, depth + 1, out);
            }
        } };
        if (HMENU m = GetMenu(HWND(h))) W::walk(m, 0, out); else out = "no menu\n";
        return out;
    }
    if (!strcmp(cmd, "refs")) return list_refs();
    if (!strcmp(cmd, "windiff")) {  // windiff <hwnd> take|cmp: the client area now against the last take
        static std::vector<uint32_t> kept;
        static int kw, kh;
        unsigned long long h = 0;
        char what[8] = {};
        if (sscanf(args, "%llx %7s", &h, what) != 2) return "usage: windiff <hwnd> take|cmp\n";
        HWND wnd = HWND(uintptr_t(h));
        RECT rc;
        GetClientRect(wnd, &rc);
        const int w = rc.right, ht = rc.bottom;
        std::vector<uint32_t> now(size_t(w) * ht);
        HDC wdc = GetDC(wnd), mem = CreateCompatibleDC(wdc);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof bi.bmiHeader, w, -ht, 1, 32, BI_RGB};
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mem, bmp);
        BitBlt(mem, 0, 0, w, ht, wdc, 0, 0, SRCCOPY);
        GdiFlush();
        memcpy(now.data(), bits, now.size() * 4);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(wnd, wdc);
        if (!strcmp(what, "take")) { kept = std::move(now); kw = w; kh = ht; return fmt("took %dx%d\n", w, ht); }
        if (kw != w || kh != ht) return "size changed\n";
        size_t diff = 0;
        int l = w, t = ht, r = -1, b = -1;
        for (int y = 0; y < ht; ++y)
            for (int x = 0; x < w; ++x)
                if ((kept[size_t(y) * w + x] ^ now[size_t(y) * w + x]) & 0xffffff) {
                    ++diff;
                    l = std::min(l, x); t = std::min(t, y); r = std::max(r, x); b = std::max(b, y);
                }
        return fmt("diff=%zu box=%d,%d,%d,%d size=%dx%d\n", diff, l, t, r, b, w, ht);
    }
    if (!strcmp(cmd, "setpos")) {  // setpos <hwnd> <w> <h>: resize a window, for small floating views
        unsigned long long h = 0;
        int w = 0, ht = 0;
        if (sscanf(args, "%llx %d %d", &h, &w, &ht) != 3) return "usage: setpos <hwnd> <w> <h>\n";
        SetWindowPos(HWND(uintptr_t(h)), nullptr, 0, 0, w, ht, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        return "ok\n";
    }
    if (!strcmp(cmd, "repaint")) {  // repaint <hwnd>: SAI paints the whole window again
        unsigned long long h = 0;
        if (sscanf(args, "%llx", &h) != 1) return "usage: repaint <hwnd>\n";
        InvalidateRect(HWND(uintptr_t(h)), nullptr, FALSE);
        return "ok\n";
    }
    if (!strcmp(cmd, "cleanstate")) {  // cleanstate <hwnd>: what the clean frame is worth right now
        unsigned long long h = 0;
        if (sscanf(args, "%llx", &h) != 1) return "usage: cleanstate <hwnd>\n";
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(HWND(uintptr_t(h)));
        if (!b) return "no board\n";
        std::string out = fmt("valid=%d whole=%d tiled=%d dirty=%zu", b->clean_valid, b->frame_whole, b->tiled, b->clean_dirty.list.size());
        for (const RECT& r : b->clean_dirty.list) out += fmt(" [%ld,%ld,%ld,%ld]", r.left, r.top, r.right, r.bottom);
        return out + "\n";
    }
    if (!strcmp(cmd, "watchview")) {  // watchview <hwnd> on|off|dump: who writes the view's center, by hardware breakpoint
        unsigned long long h = 0;
        char what[8] = {};
        if (sscanf(args, "%llx %7s", &h, what) != 2) return "usage: watchview <hwnd> on|off|dump\n";
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(HWND(uintptr_t(h)));
        if (!b) return "no board\n";
        if (!strcmp(what, "dump")) {
            std::string out;
            for (unsigned i = 0; i < watch_n.load() && i < 64; ++i)
                out += fmt("rip=%llx hits=%llu last=%.3f\n", (unsigned long long)(watch_rip[i] - sai::base), (unsigned long long)watch_hits[i].load(), watch_last[i]);
            return out.empty() ? "nothing\n" : out;
        }
        const uintptr_t at = b->view_obj + 0x388;
        static PVOID handler;
        if (!handler) handler = AddVectoredExceptionHandler(1, watch_handler);
        struct Arg { uintptr_t at; bool on; } arg{at, !strcmp(what, "on")};
        SendMessageW(b->hwnd, WM_APP + 0x354, WPARAM(+[](LPARAM l) {
            auto* a = reinterpret_cast<Arg*>(l);
            // The UI thread writes the view; a thread cannot change its own debug registers.
            HANDLE self;
            DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, 0, FALSE, DUPLICATE_SAME_ACCESS);
            struct Job { HANDLE t; uintptr_t at; bool on; } job{self, a->at, a->on};
            HANDLE worker = CreateThread(nullptr, 0, [](void* p) -> DWORD {
                auto* j = static_cast<Job*>(p);
                SuspendThread(j->t);
                CONTEXT c{};
                c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                GetThreadContext(j->t, &c);
                c.Dr0 = j->on ? j->at : 0;
                c.Dr1 = j->on ? j->at + 8 : 0;
                c.Dr7 = j->on ? (1 | 4 | (1ull << 16) | (2ull << 18) | (1ull << 20) | (2ull << 22)) : 0;  // write, 8 bytes
                c.Dr6 = 0;
                SetThreadContext(j->t, &c);
                ResumeThread(j->t);
                return 0;
            }, &job, 0, nullptr);
            // Waits with messages off: the worker only suspends and resumes this thread.
            WaitForSingleObject(worker, 2000);
            CloseHandle(worker);
            CloseHandle(self);
        }), LPARAM(&arg));
        return "ok\n";
    }
    if (!strcmp(cmd, "docat")) {  // docat <hwnd> <cx> <cy>: a client point in document units, both ways
        unsigned long long h = 0;
        double cx = 0, cy = 0;
        if (sscanf(args, "%llx %lf %lf", &h, &cx, &cy) != 3) return "usage: docat <hwnd> <cx> <cy>\n";
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(HWND(uintptr_t(h)));
        sai::View v, f;
        if (!b || !sai::read_view(b->view_obj, b->hwnd, &v) || !b->ref_view(&f)) return "no view\n";
        double rx, ry, fx, fy;
        sai::to_doc(v, cx, cy, &rx, &ry);
        sai::to_doc(f, cx, cy, &fx, &fy);
        return fmt("real=%.3f,%.3f flat=%.3f,%.3f zoom=%.5f flatm=%.5f,%.5f,%.5f,%.5f turned=%d\n", rx, ry, fx, fy, sai::view_zoom(v), f.m[0], f.m[1], f.m[2], f.m[3], b->turned);
    }
    if (!strcmp(cmd, "realview")) {  // realview <hwnd>: the view as SAI has it, and the refs' layer
        unsigned long long h = 0;
        if (sscanf(args, "%llx", &h) != 1) return "usage: realview <hwnd>\n";
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(HWND(uintptr_t(h)));
        sai::View v, f;
        if (!b || !sai::read_view(b->view_obj, b->hwnd, &v) || !b->ref_view(&f)) return "no view\n";
        return fmt("cx=%.3f cy=%.3f m0=%.5f m1=%.5f m2=%.5f m3=%.5f hx=%d hy=%d lx=%.3f ly=%.3f turned=%d\n", v.center[0], v.center[1], v.m[0], v.m[1], v.m[2], v.m[3], v.half[0], v.half[1], f.center[0], f.center[1], b->turned);
    }
    if (!strcmp(cmd, "winpx")) {  // winpx <hwnd> <x> <y>: a pixel in window coordinates, title bar included
        unsigned long long h = 0;
        int x = 0, y = 0;
        if (sscanf(args, "%llx %d %d", &h, &x, &y) != 3) return "usage: winpx <hwnd> <x> <y>\n";
        HDC dc = GetWindowDC(HWND(uintptr_t(h)));
        const COLORREF c = GetPixel(dc, x, y);
        ReleaseDC(HWND(uintptr_t(h)), dc);
        return fmt("rgb=%02x%02x%02x\n", GetRValue(c), GetGValue(c), GetBValue(c));
    }
    if (!strcmp(cmd, "hookinfo")) return transfer_stats();
    if (!strcmp(cmd, "docs")) {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        std::string out;
        for (auto& [hwnd, b] : boards) {
            char path[2048];
            WideCharToMultiByte(CP_UTF8, 0, sai::doc_path(sai::view_doc(b->view_obj)).c_str(), -1, path, sizeof path, nullptr, nullptr);
            out += fmt("%p loaded=%d content=%llu saved=%llu path=%s\n", hwnd, b->loaded, (unsigned long long)b->content_version, (unsigned long long)b->saved_version, path);
        }
        return out;
    }
    if (!strcmp(cmd, "delref")) {
        int id = 0; sscanf(args, "%d", &id);
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        for (auto& [hwnd, b] : boards) if (b->remove(id)) return "ok\n";
        return "no such ref\n";
    }
    if (!strcmp(cmd, "addref")) return add_ref(args);
    if (!strcmp(cmd, "refset")) return ref_set(args);
    if (!strcmp(cmd, "cropkey")) {
        int vk = 0; sscanf(args, "%d", &vk);
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        return crop_key(vk) ? "ok\n" : "no crop\n";
    }
    if (!strcmp(cmd, "closepath")) {
        char path[2048];
        WideCharToMultiByte(CP_UTF8, 0, probe_closing_path.c_str(), -1, path, sizeof path, nullptr, nullptr);
        return fmt("%s\n", path);
    }
    if (!strcmp(cmd, "persist")) {
        int on = 1; sscanf(args, "%d", &on);
        probe_persist_paused = !on;
        return "ok\n";
    }
    if (!strcmp(cmd, "blitlog")) return probe_blit_log();
    if (!strcmp(cmd, "downlog")) return fmt("x=%d y=%d hover=%d button=%d owned=%d downs=%d menus=%d pointer=%d\n", probe_pointer_stats(-1), probe_pointer_stats(-2), probe_pointer_stats(-3), probe_pointer_stats(-4), probe_pointer_stats(-5), probe_pointer_stats(-6), probe_pointer_stats(-7), probe_pointer_stats(0));
    if (!strcmp(cmd, "repaint")) {
        unsigned long long h = 0; sscanf(args, "%llx", &h);
        InvalidateRect(HWND(h), nullptr, FALSE);
        return "ok\n";
    }
    if (!strcmp(cmd, "refbtn")) {
        // refbtn <id>: client rect of the "..." button, and the ref's client corners
        int id = 0; sscanf(args, "%d", &id);
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        for (auto& [hwnd, b] : boards) {
            RefImage* r = b->find(id);
            sai::View v;
            RECT btn;
            if (!r || !b->ref_view(&v) || !b->button_rect(*r, v, &btn)) continue;
            const RefFrame f = r->frame(v);
            return fmt("hwnd=%p shown=%d left=%ld top=%ld right=%ld bottom=%ld cx=%.1f cy=%.1f ax=%.1f ay=%.1f bx=%.1f by=%.1f\n", hwnd, b->shows_button(*r), btn.left, btn.top, btn.right, btn.bottom, f.cx, f.cy, f.ax, f.ay, f.bx, f.by);
        }
        return "no such ref\n";
    }
    if (!strcmp(cmd, "select")) {
        // select <id> [id ...]: as Shift+clicks would
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        std::vector<int> ids;
        int n = 0, id;
        for (const char* p = args; sscanf(p, "%d%n", &id, &n) == 1; p += n) ids.push_back(id);
        for (auto& [hwnd, b] : boards) {
            b->selected = ids;
            b->touch({});
            b->changed();
        }
        return "ok\n";
    }
    if (!strcmp(cmd, "refcmd")) {
        // refcmd <menu command number>: the "..." menu's command on the selected refs
        int c = 0; sscanf(args, "%d", &c);
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = boards.count(active_canvas) ? boards[active_canvas].get() : boards.empty() ? nullptr : boards.begin()->second.get();
        if (!b) return "no canvas\n";
        run_ref_command(*b, c);
        return "ok\n";
    }
    if (!strcmp(cmd, "simctrl")) { int on = 0; sscanf(args, "%d", &on); set_sim_keys(on ? 1 : 0); return "ok\n"; }
    if (!strcmp(cmd, "simkeys")) { int m = 0; sscanf(args, "%d", &m); set_sim_keys(m); return "ok\n"; }
    if (!strcmp(cmd, "simptr")) {
        // simptr <canvas hwnd> <client x> <client y> | simptr off
        unsigned long long h = 0; int x = 0, y = 0;
        if (sscanf(args, "%llx %d %d", &h, &x, &y) != 3) { set_sim_pointer(nullptr); return "off\n"; }
        POINT p{x, y}; ClientToScreen(HWND(h), &p); set_sim_pointer(&p);
        return "ok\n";
    }
    if (!strcmp(cmd, "dropfile")) {
        // dropfile <canvas hwnd> <client x> <client y> <path>: post a WM_DROPFILES like Explorer's
        unsigned long long h = 0; int x = 0, y = 0; char path[512] = {};
        if (sscanf(args, "%llx %d %d %511s", &h, &x, &y, path) != 4) return "usage: dropfile <hwnd> x y <path>\n";
        const std::wstring w = widen(path);
        HGLOBAL g = GlobalAlloc(GHND, sizeof(DROPFILES) + (w.size() + 2) * 2);
        auto* df = static_cast<DROPFILES*>(GlobalLock(g));
        df->pFiles = sizeof(DROPFILES); df->pt = {x, y}; df->fNC = FALSE; df->fWide = TRUE;
        memcpy(reinterpret_cast<char*>(df) + sizeof(DROPFILES), w.c_str(), w.size() * 2);
        GlobalUnlock(g);
        return PostMessageW(HWND(h), WM_DROPFILES, WPARAM(g), 0) ? "ok\n" : "failed\n";
    }
    if (!strcmp(cmd, "clipimg")) {
        // clipimg <path>: put an image file on the clipboard as CF_DIB (test of Ctrl+V)
        std::string err;
        auto r = load_image(widen(args + 1), &err);
        if (!r) return err + "\n";
        std::vector<uint32_t> pixels;
        if (!ref_pixels(*r, &pixels)) return "no pixels\n";
        const size_t px = size_t(r->w) * r->h * 4;
        HGLOBAL g = GlobalAlloc(GHND, sizeof(BITMAPINFOHEADER) + px);
        auto* bh = g ? static_cast<BITMAPINFOHEADER*>(GlobalLock(g)) : nullptr;
        if (!bh) { if (g) GlobalFree(g); return "no memory\n"; }
        *bh = {sizeof(BITMAPINFOHEADER), r->w, -r->h, 1, 32, BI_RGB};
        memcpy(bh + 1, pixels.data(), px);
        GlobalUnlock(g);
        if (!OpenClipboard(GetAncestor(active_canvas, GA_ROOT))) { GlobalFree(g); return "clipboard busy\n"; }
        EmptyClipboard();
        const bool ok = SetClipboardData(CF_DIB, g) != nullptr;
        if (!ok) GlobalFree(g);
        CloseClipboard();
        return ok ? "ok\n" : "SetClipboardData failed\n";
    }
    if (!strcmp(cmd, "fg")) {
        unsigned rgb = 0;
        if (sscanf(args, "%x", &rgb) != 1) return fg_now();
        return set_fg(rgb);
    }
    if (!strcmp(cmd, "snap")) return take_snapshot();
    if (!strcmp(cmd, "cands")) {
        char path[512] = {};
        if (sscanf(args, "%511s", path) != 1) return "usage: cands <path>\n";
        FILE* f = fopen(path, "w");
        if (!f) return "failed\n";
        for (auto& c : cands) fprintf(f, "%llx %08x %08x\n", (unsigned long long)c.addr, c.old_v, c.new_v);
        fclose(f);
        return fmt("%zu written\n", cands.size());
    }
    if (!strcmp(cmd, "diff")) { char mode[16] = {}; sscanf(args, "%15s", mode); return diff_step(mode); }
    return "commands: ping wins read write scan next shot post send click drag key fg refs addref simctrl snap diff cands\n";
}

DWORD WINAPI serve(void*) {
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = htons(47811); addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof addr) || listen(ls, 4)) return 0;
    for (;;) {
        SOCKET c = accept(ls, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        std::string pending; char buf[4096];
        for (int n; (n = recv(c, buf, sizeof buf, 0)) > 0;) {
            pending.append(buf, n);
            for (size_t nl; (nl = pending.find('\n')) != std::string::npos;) {
                std::string line = pending.substr(0, nl);
                pending.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                std::string out = run(line) + ".\n";
                send(c, out.data(), int(out.size()), 0);
            }
        }
        closesocket(c);
    }
}
}  // namespace

void start_probe() {
    if (HANDLE t = CreateThread(nullptr, 0, serve, nullptr, 0, nullptr)) CloseHandle(t);
}
