// DLL entry: hook SAI's view output, discover canvas windows, attach boards.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include "board.h"
#include "canvas.h"
#include "perf.h"
#include "eyedropper.h"
#include "library.h"
#include "refsfile.h"
#include "transfer.h"
#include "input.h"
#include "sai.h"

extern "C" __declspec(dllexport) void rb_anchor() {}
#ifdef REFBOARD_PROBE
void start_probe();  // probe.cpp: debug command server (test builds only)
#endif

SetDIBitsFn real_setdibits;
HMODULE g_module;

namespace {

std::mutex pending_lock;
std::set<HWND> pending;
struct Failed { DWORD at; int tries; };
std::map<HWND, Failed> failed_at;
HANDLE wake;

// A whole-window frame to a window we don't know yet: look for its view object off the UI thread.
// Docked views are sflChildWindow, floating ones are sflRootWindow of their own. A small frame may
// also be just a panel of the same class: those get two tries.
void request_board(HWND hwnd, bool large) {
    wchar_t cls[32];
    if (!GetClassNameW(hwnd, cls, 32) || (wcscmp(cls, L"sflChildWindow") && wcscmp(cls, L"sflRootWindow"))) return;
    std::lock_guard<std::mutex> g(pending_lock);
    auto f = failed_at.find(hwnd);
    if (pending.count(hwnd)) return;
    if (f != failed_at.end() && (GetTickCount() - f->second.at < 3000 || (!large && f->second.tries >= 2))) return;
    pending.insert(hwnd);
    SetEvent(wake);
}

DWORD WINAPI discover(void*) {
    // Finish a scheduled migration off the UI thread before any board starts loading references.
    try {library::root();} catch (const std::exception&) {}  // normal persistence reports location errors
    for (;;) {
        WaitForSingleObject(wake, INFINITE);
        std::set<HWND> work;
        {
            std::lock_guard<std::mutex> g(pending_lock);
            work.swap(pending);
        }
        for (HWND hwnd : work) {
            const uintptr_t obj = IsWindow(hwnd) ? sai::find_view(hwnd) : 0;
            if (!obj) {
                std::lock_guard<std::mutex> g(pending_lock);
                Failed& f = failed_at[hwnd];
                f.at = GetTickCount();
                ++f.tries;
                continue;
            }
            {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                // Another view of an open document shares its refs.
                const Board* sibling = board_for_doc(sai::view_doc(obj));
                auto& b = boards[hwnd];
                if (!b || b->view_obj != obj) {
                    b = std::make_unique<Board>(hwnd, obj, sibling && sibling != b.get() ? sibling->doc : std::make_shared<DocRefs>());
                    b->floating = is_floating_window(hwnd);
                }
                if(!b->doc->origin_observed){
                    // Same verified path field as sai::doc_path; failed reads prove no origin.
                    wchar_t initial[1024]{};const auto native=sai::view_doc(obj);
                    if(native&&sai::safe_read(native+0xb00,initial,sizeof initial-sizeof(wchar_t))){b->doc->origin_observed=true;b->doc->origin_untitled=initial[0]==0;}
                }
            }
            install_input(hwnd);
            install_key_hook(GetWindowThreadProcessId(hwnd, nullptr));
            allow_low_integrity_drops(hwnd);
            std::wstring deferred_move;
            if (library::consume_deferred_move_notice(&deferred_move))
                PostMessageW(hwnd, WM_RB_NOTICE, NOTICE_DEFERRED_MOVE, reinterpret_cast<LPARAM>(new std::wstring(std::move(deferred_move))));
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
}

using BitBltFn = BOOL(WINAPI*)(HDC, int, int, int, int, HDC, int, int, DWORD);
using StretchDIBitsFn = int(WINAPI*)(HDC, int, int, int, int, int, int, int, int, const void*, const BITMAPINFO*, UINT, DWORD);
BitBltFn real_bitblt;
StretchDIBitsFn real_stretchdibits;

#ifdef REFBOARD_PROBE
struct BlitLog { HWND h; int kind, x, y, w, h2, biw, bih, sx, sy; DWORD t; bool board; } blit_log[64];
std::atomic<unsigned> blit_log_n{0};
#endif

// A floating view's window has a title bar and borders, and SAI draws them through a DC of the
// whole window, in other coordinates than the canvas.
bool client_dc(HDC dc, HWND hwnd) {
    POINT org, client{0, 0};
    return !GetDCOrgEx(dc, &org) || !ClientToScreen(hwnd, &client) || (org.x == client.x && org.y == client.y);
}

// SAI's frame going to a window, by whichever GDI call: compose the refs in if it is a canvas.
int present(HDC dc, const Blit& blit) {
    HWND hwnd = composing ? nullptr : WindowFromDC(dc);
    if (!hwnd) return blit.draw(dc);
#ifdef REFBOARD_PROBE
    {
        std::lock_guard<std::recursive_mutex> lg(boards_lock);
        if (board_for(hwnd) && blit.w >= 8) {
            BlitLog& l = blit_log[blit_log_n++ % 64];
            l = {hwnd, int(blit.kind), blit.x, blit.y, blit.w, blit.h, blit.bi ? int(blit.bi->bmiHeader.biWidth) : 0, blit.bi ? int(blit.bi->bmiHeader.biHeight) : 0, blit.sx, blit.sy, GetTickCount(), true};
        }
    }
#endif
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    const BITMAPINFO* bi = blit.bi;
    const bool large = blit.w >= 256 && blit.h >= 256 && (blit.kind == Blit::DC || (bi && bi->bmiHeader.biWidth >= 1024));
    // A view can be small (floating views): what counts is that the frame fills its window.
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const bool whole = blit.x <= 0 && blit.y <= 0 && rc.right >= 200 && rc.bottom >= 200 && blit.w >= rc.right && blit.h >= rc.bottom;
    Board* b = board_for(hwnd);
    if (!b) {
        if ((large || whole) && blit.kind != Blit::STRETCH_DIB) request_board(hwnd, large && blit.kind == Blit::DIB);
        return blit.draw(dc);
    }
    if (!client_dc(dc, hwnd)) return blit.draw(dc);
    sync_canvas(*b);
    if (blit.kind == Blit::DC) PERF_ADD(blit_dc, 0);
    if (blit.kind == Blit::STRETCH_DIB) PERF_ADD(blit_stretch, 0);
    const bool full = (large && blit.x == 0 && blit.y == 0) || whole;
    if (full) {
        b->tiled = false;
        active_canvas = hwnd;
    } else if (blit.w == 256 && blit.h == 256) {
        b->tiled = true;
        b->clean_valid = false;  // from now on SAI paints this view in parts we do not all see
    }
    b->frame_whole = full;
    const RECT area{blit.x, blit.y, blit.x + blit.w, blit.y + blit.h};
    const bool visible = b->has_visible_refs();
    if (!visible) b->passed_through(area);
    const int r = !visible ? blit.draw(dc) : b->compose(dc, area, blit);
    PERF_BLIT(hwnd, full);
    return r;
}

int WINAPI hook_setdibits(HDC dc, int x, int y, DWORD w, DWORD h, int sx, int sy, UINT start, UINT lines, const void* bits,
                          const BITMAPINFO* bi, UINT usage) {
    Blit blit;
    blit.bits = bits; blit.bi = bi; blit.x = x; blit.y = y; blit.w = int(w); blit.h = int(h); blit.sx = sx; blit.sy = sy;
    blit.start = start; blit.lines = lines; blit.usage = usage;
    return present(dc, blit);
}

BOOL WINAPI hook_bitblt(HDC dc, int x, int y, int w, int h, HDC src, int sx, int sy, DWORD rop) {
    if (rop != SRCCOPY || !src || src == dc) return real_bitblt(dc, x, y, w, h, src, sx, sy, rop);
    Blit blit;
    blit.kind = Blit::DC; blit.x = x; blit.y = y; blit.w = w; blit.h = h; blit.src = src; blit.sx = sx; blit.sy = sy; blit.rop = rop;
    return present(dc, blit);
}

int WINAPI hook_stretchdibits(HDC dc, int x, int y, int w, int h, int sx, int sy, int sw, int sh, const void* bits,
                              const BITMAPINFO* bi, UINT usage, DWORD rop) {
    if (rop != SRCCOPY || w <= 0 || h <= 0) return real_stretchdibits(dc, x, y, w, h, sx, sy, sw, sh, bits, bi, usage, rop);
    Blit blit;
    blit.kind = Blit::STRETCH_DIB; blit.bits = bits; blit.bi = bi; blit.x = x; blit.y = y; blit.w = w; blit.h = h;
    blit.sx = sx; blit.sy = sy; blit.sw = sw; blit.sh = sh; blit.usage = usage; blit.rop = rop;
    return present(dc, blit);
}

// Detour a gdi32 export that starts with the usual 15-byte frame setup; nullptr if it does not.
void* hook_gdi(const char* name, void* hook) {
    static const unsigned char PROLOGUE[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18};
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    return sai::inline_hook_at(gdi ? reinterpret_cast<void*>(GetProcAddress(gdi, name)) : nullptr, PROLOGUE, sizeof PROLOGUE, hook);
}

void* patch_iat(const char* dll, const char* name, void* hook) {
    const uintptr_t base = sai::base;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        if (_stricmp(reinterpret_cast<char*>(base + d->Name), dll)) continue;
        if (!d->OriginalFirstThunk || !d->FirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (strcmp(reinterpret_cast<char*>(ibn->Name), name)) continue;
            DWORD old;
            VirtualProtect(&slots->u1.Function, 8, PAGE_READWRITE, &old);
            void* prev = reinterpret_cast<void*>(slots->u1.Function);
            slots->u1.Function = reinterpret_cast<ULONGLONG>(hook);
            VirtualProtect(&slots->u1.Function, 8, old, &old);
            return prev;
        }
    }
    return nullptr;
}

}  // namespace

thread_local bool composing;

#ifdef REFBOARD_PROBE
std::string probe_blit_log() {
    std::string out;
    const unsigned n = blit_log_n, from = n > 64 ? n - 64 : 0;
    for (unsigned i = from; i < n; ++i) {
        const BlitLog& l = blit_log[i % 64];
        char line[160];
        snprintf(line, sizeof line, "%lu %p kind=%d rect=%d,%d %dx%d bi=%dx%d src=%d,%d\n", l.t, l.h, l.kind, l.x, l.y, l.w, l.h2, l.biw, l.bih, l.sx, l.sy);
        out += line;
    }
    return out.empty() ? "none\n" : out;
}
#endif

int Blit::draw(HDC to) const {
    switch (kind) {
    case DC: return real_bitblt(to, x, y, w, h, src, sx, sy, rop);
    case STRETCH_DIB: return real_stretchdibits(to, x, y, w, h, sx, sy, sw, sh, bits, bi, usage, rop);
    default: return real_setdibits(to, x, y, DWORD(w), DWORD(h), sx, sy, start, lines, bits, bi, usage);
    }
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        g_module = instance;
        sai::base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        // Any other SAI build: stay completely inert so SAI runs exactly as without the plugin.
        if (!sai::build_supported()) return TRUE;
        // Prefer the gdi32 entries: other plugins (sai2-toolkit) rewrite SAI's blit call sites to go
        // through their own code, past sai2.exe's import table, but still end in gdi32. Only one of
        // the two SetDIBitsToDevice hooks is ever installed, so no blit is composed twice.
        real_setdibits = reinterpret_cast<SetDIBitsFn>(hook_gdi("SetDIBitsToDevice", reinterpret_cast<void*>(hook_setdibits)));
        if (real_setdibits) {
            // The frame may also reach the canvas through these (sai2-toolkit's grayscale preview).
            real_bitblt = reinterpret_cast<BitBltFn>(hook_gdi("BitBlt", reinterpret_cast<void*>(hook_bitblt)));
            real_stretchdibits = reinterpret_cast<StretchDIBitsFn>(hook_gdi("StretchDIBits", reinterpret_cast<void*>(hook_stretchdibits)));
        } else {
            real_setdibits = reinterpret_cast<SetDIBitsFn>(patch_iat("GDI32.dll", "SetDIBitsToDevice", reinterpret_cast<void*>(hook_setdibits)));
        }
        if (!real_bitblt) real_bitblt = BitBlt;
        if (!real_stretchdibits) real_stretchdibits = StretchDIBits;
        install_eyedropper_hook();
        install_canvas_hook();
        install_view_hooks();
        install_drop_hook(patch_iat);
        start_persistence();
        wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (HANDLE t = CreateThread(nullptr, 0, discover, nullptr, 0, nullptr)) CloseHandle(t);
#ifdef REFBOARD_PROBE
        start_probe();
#endif
    }
    return TRUE;
}
