// Unit test for floating-window screen-pinned reference isolation (Part A) and
// canvas-clean management submenu exposure (Part B).
// Uses own hidden Win32 windows only: zero desktop visibility, zero user input, zero SAI process.
#define REFBOARD_REAL_MANAGEMENT
#define REFBOARD_REAL_LOAD
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "board.h"
#include "canvas.h"
#include "input.h"
#include "library.h"
#include "management.h"
#include "refsfile.h"
#include "transfer.h"

HMODULE g_module = nullptr;
thread_local bool composing = false;

static sai::View host_view{};
static std::map<HWND, sai::View> host_views;
static std::wstring document_path;
static int host_tool = 1, host_edit_mode = 0;

RefImage::~RefImage() {}
void view_press() {}
void trim_ref_memory() {}
void loaded_ref(RefImage&) {}
const Level& RefImage::source_for(double) { return levels.front(); }
bool ref_pixels(const RefImage&, std::vector<uint32_t>*) { return false; }
bool is_image_file(const std::wstring&) { return false; }
std::unique_ptr<RefImage> load_image(const std::wstring&, std::string*) { return nullptr; }
bool encode_png_bytes(int, int, const uint32_t*, std::vector<uint8_t>*, std::string*) { return false; }
std::unique_ptr<RefImage> image_from_pixels(int, int, const uint32_t*, std::string*) { return nullptr; }
std::unique_ptr<RefImage> decode_image(refcore::SharedBytes bytes, const std::wstring& name, std::string*) {
    auto r = std::make_unique<RefImage>();
    r->w = 80; r->h = 40; r->name = name; r->encoded = std::move(bytes);
    return r;
}
std::unique_ptr<RefImage> decode_image(std::vector<uint8_t> bytes, const std::wstring& name, std::string* err) {
    return decode_image(std::make_shared<const std::vector<uint8_t>>(std::move(bytes)), name, err);
}

int Blit::draw(HDC to) const {
    if (kind == Blit::DC && src)
        return BitBlt(to, x, y, w, h, src, sx, sy, rop);
    HBRUSH brush = CreateSolidBrush(RGB(0x20, 0x20, 0x20));
    RECT rc{x, y, x + w, y + h};
    FillRect(to, &rc, brush);
    DeleteObject(brush);
    return h;
}

namespace sai {
uintptr_t base = 0;
const Host* host = nullptr;
uintptr_t view_doc(uintptr_t) { return 1; }
std::wstring doc_path(uintptr_t) { return document_path; }
bool doc_size(uintptr_t, int* w, int* h) { *w = 1600; *h = 1000; return true; }
bool safe_read(uintptr_t, void*, size_t) { return false; }
void* inline_hook(uintptr_t, const unsigned char*, size_t, void*) { return nullptr; }
void* inline_hook_at(void*, const unsigned char*, size_t, void*) { return nullptr; }
int edit_mode() { return host_edit_mode; }
int current_tool() { return host_tool; }
bool View::operator==(const View& o) const { return memcmp(this, &o, sizeof o) == 0; }
bool read_view(uintptr_t, HWND h, View* v) {
    auto it = host_views.find(h);
    *v = it != host_views.end() ? it->second : host_view;
    return true;
}
}  // namespace sai

static DWORD click_time = 10000;
static SHORT click_keys[256]{};
static LONG WINAPI test_message_time() { return LONG(click_time); }
static SHORT WINAPI test_key_state(int key) { return click_keys[key]; }
static HWND active_root;
static bool simulate_visible_windows = false;
static HWND WINAPI test_active_window() { return active_root; }
static BOOL WINAPI test_window_visible(HWND h) { return simulate_visible_windows ? TRUE : IsWindowVisible(h); }

static bool worker_can_lock_boards() {
    bool unlocked = false;
    std::thread probe([&] {
        if (boards_lock.try_lock()) {
            unlocked = true;
            boards_lock.unlock();
        }
    });
    probe.join();
    return unlocked;
}

static int popup_calls = 0;
static bool popup_unlocked = false;
static bool popup_fixed_enabled = false;
static bool popup_all_fixed_enabled = false;
static bool popup_all_free_enabled = false;
static bool popup_floating_hint = false;
static bool popup_manage_submenu_ok = false;
static bool popup_crop_first_ok = false;
static bool popup_transform_submenu_ok = false;

static const wchar_t* EXPECTED_MANAGE_NAMES[9] = {
    L"打包当前画稿和参考图（换电脑/发人用）",
    L"导入画稿和参考图打包文件",
    L"备份全部参考图（防丢失）",
    L"从备份文件恢复参考图",
    L"按作品查看历史并找回参考图…",
    L"查看参考图保存位置和占用空间",
    L"更改保存位置并搬迁参考图…",
    L"清理旧历史版本并释放空间…",
    L"清理搬家留下的旧资料库副本…",
};

static BOOL inspect_popup(HMENU menu, UINT, int, int, HWND, LPTPMPARAMS) {
    ++popup_calls;
    popup_unlocked = worker_can_lock_boards();
    popup_fixed_enabled = popup_all_fixed_enabled = popup_all_free_enabled = false;
    popup_floating_hint = popup_manage_submenu_ok = false;
    popup_crop_first_ok = popup_transform_submenu_ok = false;
    if (GetMenuItemCount(menu) >= 2) {
        wchar_t t0[200]{}, t1[200]{};
        GetMenuStringW(menu, 0, t0, 200, MF_BYPOSITION);
        GetMenuStringW(menu, 1, t1, 200, MF_BYPOSITION);
        // CMD_CROP = 6, CMD_CROP_RESET = 7 (refmenu.cpp is included below)
        popup_crop_first_ok = wcscmp(t0, L"裁剪") == 0 && GetMenuItemID(menu, 0) == 6 &&
                              wcscmp(t1, L"重置裁剪") == 0 && GetMenuItemID(menu, 1) == 7;
    }
    for (int i = 0; i < GetMenuItemCount(menu); ++i) {
        wchar_t text[200]{};
        GetMenuStringW(menu, i, text, 200, MF_BYPOSITION);
        const UINT state = GetMenuState(menu, i, MF_BYPOSITION);
        const bool enabled = !(state & (MF_GRAYED | MF_DISABLED));
        if (wcscmp(text, L"固定在屏幕上") == 0) popup_fixed_enabled = enabled;
        if (wcscmp(text, L"全部固定在屏幕") == 0) popup_all_fixed_enabled = enabled;
        if (wcscmp(text, L"全部不固定在屏幕") == 0) popup_all_free_enabled = enabled;
        if (wcscmp(text, L"屏幕固定模式请在主画布视图切换") == 0) popup_floating_hint = !enabled;
        if (wcscmp(text, L"翻转与旋转") == 0) {
            HMENU sub = GetSubMenu(menu, i);
            if (sub && GetMenuItemCount(sub) == 6) {
                wchar_t a[200]{}, b[200]{}, c[200]{}, d[200]{}, e[200]{};
                GetMenuStringW(sub, 0, a, 200, MF_BYPOSITION);
                GetMenuStringW(sub, 1, b, 200, MF_BYPOSITION);
                GetMenuStringW(sub, 3, c, 200, MF_BYPOSITION);
                GetMenuStringW(sub, 4, d, 200, MF_BYPOSITION);
                GetMenuStringW(sub, 5, e, 200, MF_BYPOSITION);
                popup_transform_submenu_ok =
                    wcscmp(a, L"水平翻转") == 0 && GetMenuItemID(sub, 0) == 1 &&
                    wcscmp(b, L"垂直翻转") == 0 && GetMenuItemID(sub, 1) == 2 &&
                    (GetMenuState(sub, 2, MF_BYPOSITION) & MF_SEPARATOR) != 0 &&
                    wcscmp(c, L"向左旋转 90°") == 0 && GetMenuItemID(sub, 3) == 3 &&
                    wcscmp(d, L"向右旋转 90°") == 0 && GetMenuItemID(sub, 4) == 4 &&
                    wcscmp(e, L"重置旋转") == 0 && GetMenuItemID(sub, 5) == 5;
            }
        }
        if (wcscmp(text, L"参考图备份与找回") == 0) {
            HMENU sub = GetSubMenu(menu, i);
            bool ok = sub != nullptr && GetMenuItemCount(sub) == 9;
            for (int j = 0; ok && j < 9; ++j) {
                wchar_t sub_text[200]{};
                GetMenuStringW(sub, j, sub_text, 200, MF_BYPOSITION);
                const UINT sub_id = GetMenuItemID(sub, j);
                ok = wcscmp(sub_text, EXPECTED_MANAGE_NAMES[j]) == 0 &&
                     sub_id == UINT(MANAGEMENT_EXPORT + j) &&
                     is_management_command(int(sub_id));
            }
            popup_manage_submenu_ok = ok;
        }
    }
    return 0;
}

#include "../../src/board.cpp"
#define GetMessageTime test_message_time
#define GetKeyState test_key_state
#define GetActiveWindow test_active_window
#define IsWindowVisible test_window_visible
#include "../../src/input.cpp"
#undef IsWindowVisible
#undef GetActiveWindow
#undef GetMessageTime
#undef GetKeyState
#define TrackPopupMenuEx inspect_popup
#include "../../src/refmenu.cpp"
#undef TrackPopupMenuEx

struct TestClipboard : IDataObject {
    int opens = 0;
    int reads = 0;
    bool open_unlocked = false;
    bool read_unlocked = false;
    bool release_unlocked = false;
    bool empty = false;
    std::function<void()> on_read;
    static CLIPFORMAT png() { return CLIPFORMAT(RegisterClipboardFormatW(L"PNG")); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override {
        release_unlocked = worker_can_lock_boards();
        return 0;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override {
        if (QueryGetData(format) != S_OK) return DV_E_FORMATETC;
        ++reads;
        read_unlocked = worker_can_lock_boards();
        if (read_unlocked && on_read) on_read();
        HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, 1);
        if (!data) return E_OUTOFMEMORY;
        if (void* bytes = GlobalLock(data)) {
            *static_cast<unsigned char*>(bytes) = 1;
            GlobalUnlock(data);
        } else {
            GlobalFree(data);
            return E_OUTOFMEMORY;
        }
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = data;
        medium->pUnkForRelease = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override {
        return !empty && format->cfFormat == png() ? S_OK : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return E_NOTIMPL; }
};

static TestClipboard clipboard;
static HRESULT WINAPI test_get_clipboard(IDataObject** data) {
    ++clipboard.opens;
    clipboard.open_unlocked = worker_can_lock_boards();
    *data = &clipboard;
    return S_OK;
}

#define OleGetClipboard test_get_clipboard
#include "../../src/transfer.cpp"
#undef OleGetClipboard

static int failures = 0;
static void check(const char* name, bool ok) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    failures += !ok;
}
static bool close_to(double a, double b) { return std::abs(a - b) < 1e-6; }

static RefImage* make_solid_ref(Board& b, int w, int h, double x, double y, bool fixed, uint32_t argb) {
    auto r = std::make_unique<RefImage>();
    r->id = next_ref_id();
    r->w = w; r->h = h;
    r->x = x; r->y = y;
    r->scale = 1.0;
    r->fixed_size = fixed;
    r->keep_low = true;
    Level l;
    l.w = w; l.h = h;
    l.bits = std::make_unique<uint32_t[]>(size_t(w) * h);
    r->argb.assign(size_t(w) * h, argb);
    for (int i = 0; i < w * h; ++i) l.bits[i] = argb;
    r->levels.push_back(std::move(l));
    RefImage* out = r.get();
    b.refs.push_back(std::move(r));
    ++b.version;
    return out;
}

struct TargetSurface {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    uint32_t* bits = nullptr;
    int w = 0, h = 0;
    TargetSurface(int width, int height) : w(width), h(height) {
        HDC screen = GetDC(nullptr);
        dc = CreateCompatibleDC(screen);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
        void* p = nullptr;
        bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
        bits = static_cast<uint32_t*>(p);
        SelectObject(dc, bmp);
        ReleaseDC(nullptr, screen);
    }
    ~TargetSurface() {
        if (dc) DeleteDC(dc);
        if (bmp) DeleteObject(bmp);
    }
    uint32_t rgb(int x, int y) const { return bits[size_t(y) * w + x] & 0x00ffffffu; }
};

static void register_class(const wchar_t* name) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = name;
    wc.hInstance = GetModuleHandleW(nullptr);
    RegisterClassW(&wc);
}

static void pump_messages() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
}

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 2) library::test_root = std::wstring(argv[1]) + L"\\library";
    register_class(L"sflRootWindow");
    register_class(L"sflChildWindow");

    // 1. is_floating_window(HWND) predicate across real Win32 classes and unit-test fixtures
    {
        HWND main_root = CreateWindowExW(0, L"sflRootWindow", L"SAI2 main root", WS_POPUP, 0, 0, 800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        HWND docked_child = CreateWindowExW(0, L"sflChildWindow", L"SAI2 docked canvas", WS_CHILD, 0, 0, 600, 400, main_root, nullptr, GetModuleHandleW(nullptr), nullptr);
        HWND float_root = CreateWindowExW(0, L"sflRootWindow", L"SAI2 floating view", WS_POPUP, 0, 0, 600, 400, main_root, nullptr, GetModuleHandleW(nullptr), nullptr);
        HWND unowned_float_root = CreateWindowExW(0, L"sflRootWindow", L"SAI2 unowned floating view", WS_POPUP, 0, 0, 600, 400, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        HWND child_in_owned_root = CreateWindowExW(0, L"sflChildWindow", L"SAI2 owned child", WS_CHILD, 0, 0, 600, 400, float_root, nullptr, GetModuleHandleW(nullptr), nullptr);
        HWND tool_root = CreateWindowExW(WS_EX_TOOLWINDOW, L"sflRootWindow", L"SAI2 tool root", WS_POPUP, 0, 0, 600, 400, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        HWND child_in_tool_root = CreateWindowExW(0, L"sflChildWindow", L"SAI2 tool child", WS_CHILD, 0, 0, 600, 400, tool_root, nullptr, GetModuleHandleW(nullptr), nullptr);
        HWND child_root_edge = CreateWindowExW(0, L"sflRootWindow", L"SAI2 child root edge", WS_CHILD, 0, 0, 200, 200, main_root, nullptr, GetModuleHandleW(nullptr), nullptr);
        HWND unit_static = CreateWindowExW(0, L"STATIC", L"Unit static popup", WS_POPUP, 0, 0, 600, 400, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);

        check("predicate: top-level sflRootWindow (owned) is floating", is_floating_window(float_root));
        check("predicate: top-level sflRootWindow (unowned) is floating", is_floating_window(unowned_float_root));
        check("predicate: docked sflChildWindow in unowned sflRootWindow is NOT floating", !is_floating_window(docked_child));
        check("predicate: sflChildWindow in owned secondary sflRootWindow is floating", is_floating_window(child_in_owned_root));
        check("predicate: sflChildWindow in WS_EX_TOOLWINDOW sflRootWindow is floating", is_floating_window(child_in_tool_root));
        check("predicate: WS_CHILD sflRootWindow is NOT floating", !is_floating_window(child_root_edge));
        check("predicate: STATIC WS_POPUP unit fixture is NOT floating", !is_floating_window(unit_static));
        check("predicate: null and invalid handles are NOT floating", !is_floating_window(nullptr) && !is_floating_window(HWND(1)));

        DestroyWindow(unit_static);
        DestroyWindow(child_root_edge);
        DestroyWindow(child_in_tool_root);
        DestroyWindow(tool_root);
        DestroyWindow(child_in_owned_root);
        DestroyWindow(unowned_float_root);
        DestroyWindow(float_root);
        DestroyWindow(docked_child);
        DestroyWindow(main_root);
    }

    // Create shared-document main + floating canvas windows (600x400 hidden).
    HWND main_root = CreateWindowExW(0, L"sflRootWindow", L"Main root", WS_POPUP, 50, 50, 600, 400, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND main_win = CreateWindowExW(0, L"sflChildWindow", L"Main canvas", WS_CHILD, 0, 0, 600, 400, main_root, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND float_win = CreateWindowExW(0, L"sflRootWindow", L"Floating canvas", WS_POPUP, 750, 50, 600, 400, main_root, nullptr, GetModuleHandleW(nullptr), nullptr);

    host_view = {{1, 0, 0, 1}, {300, 200}, {300, 200}, 1600, 1000};
    host_views.clear();
    document_path.clear();
    save_default_fixed_size(false);

    auto doc = std::make_shared<DocRefs>();
    doc->doc_w = 1600;
    doc->doc_h = 1000;
    auto main_owned = std::make_unique<Board>(main_win, 1, doc);
    main_owned->floating = is_floating_window(main_win);
    auto float_owned = std::make_unique<Board>(float_win, 2, doc);
    float_owned->floating = is_floating_window(float_win);
    Board& main_b = *main_owned;
    Board& float_b = *float_owned;
    boards[main_win] = std::move(main_owned);
    boards[float_win] = std::move(float_owned);
    active_canvas = main_win;

    check("setup: main_b non-floating, float_b floating, shared DocRefs", !main_b.floating && float_b.floating && main_b.doc == float_b.doc);

    // 2. Part B: zero top-right MANAGEMENT_BUTTON on both main and floating canvases
    install_input(main_win);
    install_input(float_win);
    pump_messages();
    SendMessageW(main_win, WM_SIZE, 0, MAKELPARAM(600, 400));
    SendMessageW(float_win, WM_SIZE, 0, MAKELPARAM(600, 400));
    install_management(main_win);
    position_management(main_win);
    install_management(float_win);
    position_management(float_win);
    check("Part B: no MANAGEMENT_BUTTON created on main or floating canvas",
          GetDlgItem(main_win, MANAGEMENT_BUTTON) == nullptr && GetDlgItem(float_win, MANAGEMENT_BUTTON) == nullptr);

    // 3. Visibility helpers + dual-view real Board::compose() pixel check
    // Use 140x120 refs and bottom-left interior sample points (80,140) / (330,190) so neither
    // the border outline nor the top-right "..." button overlaps sample points at any DPI (100%-250%).
    RefImage* fixed_ref = make_solid_ref(main_b, 140, 120, 50, 50, true, 0xffff0000u);   // Red at client [50..190) x [50..170)
    RefImage* free_ref = make_solid_ref(main_b, 140, 120, 300, 100, false, 0xff00ff00u); // Green at doc/client [300..440) x [100..220)
    doc->selected = {fixed_ref->id, free_ref->id};

    check("shows/pinned/visibility predicates distinguish fixed vs non-fixed across views",
          main_b.shows(*fixed_ref) && main_b.shows(*free_ref) && main_b.pinned() &&
          !float_b.shows(*fixed_ref) && float_b.shows(*free_ref) && !float_b.pinned() &&
          float_b.has_visible_refs() && float_b.has_visible_selection());
    check("shows_button hides fixed ref button in floating view",
          main_b.shows_button(*fixed_ref) && !float_b.shows_button(*fixed_ref) && float_b.shows_button(*free_ref));

    {
        TargetSurface main_surf(600, 400), float_surf(600, 400);
        Blit bg{};
        bg.kind = Blit::DIB; bg.x = 0; bg.y = 0; bg.w = 600; bg.h = 400;
        const RECT full{0, 0, 600, 400};
        main_b.last_render = 0;
        float_b.last_render = 0;
        main_b.compose(main_surf.dc, full, bg);
        float_b.compose(float_surf.dc, full, bg);
        GdiFlush();
        check("render: main view draws BOTH red fixed ref and green non-fixed ref",
              main_surf.rgb(80, 140) == 0x00ff0000u && main_surf.rgb(330, 190) == 0x0000ff00u && main_surf.rgb(10, 10) == 0x00202020u);
        check("render: floating view hides red fixed ref and its outline while keeping green non-fixed ref",
              float_surf.rgb(80, 140) == 0x00202020u && float_surf.rgb(50, 50) == 0x00202020u && float_surf.rgb(330, 190) == 0x0000ff00u);
    }

    // 4. Hit-test, eyedropper pass-through, handles, rotate, button, hover, double-click, crop
    sai::View mv{}, fv{};
    main_b.ref_view(&mv);
    float_b.ref_view(&fv);
    {
        uint32_t col = 0;
        check("hit/eyedropper: main view hits and picks fixed ref",
              main_b.hit(mv, 80, 140) == fixed_ref && main_b.pick_doc(mv, 80, 140, &col) && col == 0xffff0000u);
        col = 0;
        check("hit/eyedropper: floating view passes through hidden fixed ref to SAI canvas",
              float_b.hit(fv, 80, 140) == nullptr && float_b.hit_doc(fv, 80, 140) == nullptr && !float_b.pick_doc(fv, 80, 140, &col));
        check("hit/eyedropper: floating view still hits and picks non-fixed ref",
              float_b.hit(fv, 330, 190) == free_ref && float_b.pick_doc(fv, 330, 190, &col) && col == 0xff00ff00u);

        host_tool = 10;
        HCURSOR pipette = cursor_for(main_win, 80, 140);
        ICONINFO pipette_info{};
        const bool inspected = pipette && GetIconInfo(pipette, &pipette_info);
        const int cursor_size = std::max(24, dpi_px(main_win, 24));
        check("eyedropper cursor: reusable cursor with its hotspot at the pipette tip",
              inspected && !pipette_info.fIcon &&
              pipette_info.xHotspot == DWORD(MulDiv(3, cursor_size, 24)) &&
              pipette_info.yHotspot == DWORD(MulDiv(20, cursor_size, 24)) &&
              cursor_for(main_win, 80, 140) == pipette);
        if (pipette_info.hbmColor) DeleteObject(pipette_info.hbmColor);
        if (pipette_info.hbmMask) DeleteObject(pipette_info.hbmMask);
        check("eyedropper cursor: host cursor on bare canvas and hidden floating references",
              cursor_for(main_win, 10, 10) == nullptr && cursor_for(float_win, 80, 140) == nullptr &&
              cursor_for(float_win, 330, 190) == ref_eyedropper_cursor(float_win));
        for (auto& px : fixed_ref->argb) px &= 0x00ffffffu;
        check("eyedropper cursor: a fully transparent pixel does not offer the pipette",
              cursor_for(main_win, 80, 140) == nullptr);
        for (auto& px : fixed_ref->argb) px |= 0xff000000u;
        host_tool = 1;
        click_keys[VK_MENU] = -1;
        check("eyedropper cursor: Alt enables the pipette while normal reference input keeps its own cursor",
              cursor_for(main_win, 80, 140) == pipette);
        click_keys[VK_SPACE] = -1;
        check("eyedropper cursor: Space keeps the host view tool cursor",
              cursor_for(main_win, 80, 140) == nullptr);
        click_keys[VK_SPACE] = click_keys[VK_MENU] = 0;
        check("eyedropper cursor: releasing Alt restores the reference cursor",
              cursor_for(main_win, 80, 140) != pipette);
        pick_cursor_window = main_win;
        pick_cursor_point = {80, 140};
        pick_cursor_at = GetTickCount();
        check("eyedropper cursor: a successful shortcut pick shows at the sampled point only",
              cursor_for(main_win, 80, 140, true) == pipette &&
              cursor_for(main_win, 81, 140, true) == nullptr);
        pick_cursor_at -= PICK_CURSOR_MS;
        check("eyedropper cursor: shortcut feedback expires", cursor_for(main_win, 80, 140, true) == nullptr);
        pick_cursor_window = nullptr;

        RefImage* hr = nullptr;
        const int main_h = handle_at(main_win, main_b, mv, {50, 50}, &hr);
        RefImage* fhr = nullptr;
        const int float_h = handle_at(float_win, float_b, fv, {50, 50}, &fhr);
        check("handles: fixed ref corner handle hits main view only, ignored in floating view",
              main_h != 0 && hr == fixed_ref && float_h == 0 && fhr == nullptr);
        RefImage* ffree_hr = nullptr;
        check("handles: non-fixed ref corner handle still works in floating view",
              handle_at(float_win, float_b, fv, {300, 100}, &ffree_hr) != 0 && ffree_hr == free_ref);

        const int off = dpi_px(main_win, 13);
        const POINT rot_pt{50 - off, 50 - off};
        check("rotate zone: fixed ref corner ring hits main view only, ignored in floating view",
              rotate_at(main_win, main_b, mv, rot_pt, rot_pt.x, rot_pt.y) == fixed_ref &&
              rotate_at(float_win, float_b, fv, rot_pt, rot_pt.x, rot_pt.y) == nullptr);

        RECT fbtn{};
        main_b.button_rect(*fixed_ref, mv, &fbtn);
        const POINT bp{(fbtn.left + fbtn.right) / 2, (fbtn.top + fbtn.bottom) / 2};
        check("menu button hit: fixed ref button hits main view only, ignored in floating view",
              button_at(main_b, mv, bp) == fixed_ref && button_at(float_b, fv, bp) == nullptr);

        update_hover(float_win, 80, 140);
        set_hover(float_b, fv, fixed_ref->id);
        check("hover: floating view never hovers hidden fixed ref", float_b.hover_id == 0);
        const auto before_hover=main_b.version;
        active_root=main_root;
        update_hover(main_win,80,140);
        check("hover: active main reference gets its affordance without invalidating image pixels",
              main_b.hover_id==fixed_ref->id&&main_b.version==before_hover);
        active_root=float_win;
        for(int i=0;i<5;++i)update_hover(main_win,80+i,140);
        check("hover: an active floating view cannot repeatedly hover the inactive main reference",
              main_b.hover_id==0&&main_b.version==before_hover);
        update_hover(float_win,330,190);
        check("hover: the active floating reference still receives hover",float_b.hover_id==free_ref->id);
        active_root=main_root;
        update_hover(main_win,80,140);
        check("hover: moving into active main view immediately clears stale hover on floating view",
              main_b.hover_id==fixed_ref->id&&float_b.hover_id==0);
        simulate_visible_windows=true;
        active_root=nullptr;
        update_hover(main_win,80,140);
        check("hover: switching to an external app (active==nullptr on visible window) clears and suppresses hover",
              main_b.hover_id==0);
        HWND palette_win=CreateWindowExW(0,L"STATIC",L"Floating Color Palette",WS_POPUP,20,20,160,160,main_root,nullptr,GetModuleHandleW(nullptr),nullptr);
        active_root=palette_win;
        update_hover(main_win,80,140);
        update_hover(float_win,330,190);
        check("hover: floating non-canvas palette allows main-canvas hover for '...' button without flickering floating view",
              main_b.hover_id==fixed_ref->id&&float_b.hover_id==0);
        DestroyWindow(palette_win);
        SendMessageW(main_win,WM_ACTIVATEAPP,FALSE,0);
        check("hover: WM_ACTIVATEAPP(FALSE) immediately clears lingering hover outline",main_b.hover_id==0);
        simulate_visible_windows=false;
        active_root=float_win;
        update_hover(float_win,330,190);
        SendMessageW(float_win,WM_MOUSELEAVE,0,0);
        check("hover: native mouse leave clears the reference affordance",float_b.hover_id==0);
        active_root=nullptr;

        // Pen hover vs in-contact cursor behavior
        check("pen cursor: hovering pen (!in_contact -> pick_only=false) gets corner resize and '...' hand cursors",
              cursor_for(main_win, 50, 50, false) != nullptr && cursor_for(main_win, 50, 50, true) == nullptr);

        check("crop: floating view refuses to start crop on hidden fixed ref",
              !start_crop(float_b, fixed_ref->id) && float_b.crop_id == 0 && !crop_active());

        // Double-click at fixed ref's screen coordinates in floating view must pass through without deleting it.
        const bool d1 = mouse_down(float_win, 0, 80, 140);
        ++click_time;
        mouse_up(float_win, 0, 80, 140);
        ++click_time;
        const bool d2 = mouse_down(float_win, 0, 80, 140);
        mouse_up(float_win, 0, 80, 140);
        check("double-click: floating view passes through hidden fixed ref without deleting",
              !d1 && !d2 && main_b.find(fixed_ref->id) != nullptr);
    }

    // 5. Shared-selection isolation: ghost drag, blank click, ghost Delete, ghost menu
    {
        doc->selected = {fixed_ref->id, free_ref->id};
        const double fx0 = fixed_ref->x, fy0 = fixed_ref->y;
        const double ux0 = free_ref->x, uy0 = free_ref->y;
        const bool grabbed = on_down(float_win, 330, 190);
        const bool group_isolated = drag.group.size() == 1 && drag.group[0].id == free_ref->id;
        on_move(float_win, 370, 220);
        on_up(float_win);
        check("ghost drag: dragging non-fixed ref in floating view never moves co-selected fixed ref",
              grabbed && group_isolated &&
              close_to(free_ref->x, ux0 + 40) && close_to(free_ref->y, uy0 + 30) &&
              close_to(fixed_ref->x, fx0) && close_to(fixed_ref->y, fy0));
        // Move free_ref back for subsequent tests.
        free_ref->x = ux0; free_ref->y = uy0;

        // Blank click in floating view removes only visible selected refs, preserving main view's fixed selection.
        doc->selected = {fixed_ref->id, free_ref->id};
        const bool blank_handled = on_down(float_win, 10, 10);
        const bool kept_fixed_only = doc->selected.size() == 1 && doc->selected[0] == fixed_ref->id;
        on_down(float_win, 10, 10);
        check("blank click: floating view clears visible selection while keeping hidden fixed ref selected",
              !blank_handled && kept_fixed_only && doc->selected.size() == 1 && doc->selected[0] == fixed_ref->id);

        // Ghost context-menu actions from floating view only touch visible selected refs.
        doc->selected = {fixed_ref->id, free_ref->id};
        run_ref_command(float_b, CMD_FLIP_H);
        run_ref_command(float_b, CMD_OPACITY_50);
        run_ref_command(float_b, CMD_LOCK);
        check("ghost menu: floating view commands never mutate hidden co-selected fixed ref",
              free_ref->flip_h && !fixed_ref->flip_h &&
              free_ref->opacity == 128 && fixed_ref->opacity == 255 &&
              free_ref->locked && !fixed_ref->locked);
        free_ref->flip_h = false; free_ref->opacity = 255; free_ref->locked = false;

        // Ghost Delete isolation: Delete over/focused on floating view must not delete hidden fixed ref.
        doc->selected = {fixed_ref->id};
        active_canvas = main_win;
        POINT offscreen{-5000, -5000};
        set_sim_pointer(&offscreen);
        check("ghost Delete: floating focus with only fixed ref selected returns nullptr and does not consume Delete",
              board_with_selection(float_win) == nullptr);
        MSG del_msg{float_win, WM_KEYDOWN, VK_DELETE, 0};
        const bool del_consumed = handle(del_msg);
        check("ghost Delete: transfer::handle passes VK_DELETE to SAI2 when floating view has no visible selection",
              !del_consumed && main_b.find(fixed_ref->id) != nullptr);
        check("ghost Delete: main focus with fixed ref selected still resolves main board",
              board_with_selection(main_win) == &main_b);
        active_canvas = float_win;
        check("ghost Delete: active_canvas=floating with only fixed ref selected returns nullptr",
              board_with_selection(nullptr) == nullptr);
        active_canvas = main_win;
        set_sim_pointer(nullptr);

        // Mixed selection Delete on floating view removes ONLY visible non-fixed ref.
        RefImage* temp_free = make_solid_ref(main_b, 60, 60, 450, 220, false, 0xff0000ffu);
        const int temp_id = temp_free->id;
        doc->selected = {fixed_ref->id, temp_id};
        const bool removed_any = float_b.remove_selected();
        check("remove_selected: floating view deletes visible non-fixed ref and spares hidden fixed ref",
              removed_any && main_b.find(temp_id) == nullptr && main_b.find(fixed_ref->id) != nullptr &&
              doc->selected.size() == 1 && doc->selected[0] == fixed_ref->id);
        check("remove_selected: floating view returns false when only hidden fixed ref is selected",
              !float_b.remove_selected() && main_b.find(fixed_ref->id) != nullptr);
    }

    // 6. Floating ref menu disables pin commands and both views expose all management items.
    {
        doc->selected = {free_ref->id};
        popup_calls = 0;
        show_ref_menu(float_win, fixed_ref->id);
        check("refmenu: show_ref_menu refuses hidden fixed ref in floating view", popup_calls == 0);

        popup_calls = 0;
        show_ref_menu(float_win, free_ref->id);
        check("refmenu: floating view grays out all pin commands, shows hint, unlocks boards_lock, and exposes 7-item backup submenu",
              popup_calls == 1 && popup_unlocked &&
              !popup_fixed_enabled && !popup_all_fixed_enabled && !popup_all_free_enabled &&
              popup_floating_hint && popup_manage_submenu_ok);

        const uint64_t cv0 = doc->content_version;
        const bool def0 = default_fixed_size();
        run_ref_command(float_b, CMD_FIXED_SIZE);
        run_ref_command(float_b, CMD_ALL_FIXED);
        run_ref_command(float_b, CMD_ALL_FREE);
        check("refmenu: floating view rejects pin commands directly",
              !free_ref->fixed_size && fixed_ref->fixed_size && doc->content_version == cv0 && default_fixed_size() == def0);

        popup_calls = 0;
        show_ref_menu(main_win, fixed_ref->id);
        check("refmenu: main view enables pin commands, unlocks boards_lock, puts crop first, groups flip/rotate, and exposes 9-item backup submenu",
              popup_calls == 1 && popup_unlocked &&
              popup_fixed_enabled && popup_all_fixed_enabled && popup_all_free_enabled &&
              !popup_floating_hint && popup_crop_first_ok && popup_transform_submenu_ok && popup_manage_submenu_ok);
    }

    // 7. Board::add() in floating view under default_fixed_size() == true
    {
        save_default_fixed_size(true);
        double at[2] = {200, 200};
        std::vector<std::unique_ptr<RefImage>> items;
        auto r = std::make_unique<RefImage>(); r->w = 80; r->h = 40;
        items.push_back(std::move(r));
        float_b.add(std::move(items), at);
        const bool added_nonfixed = !doc->refs.back()->fixed_size;
        const bool pref_preserved = default_fixed_size();
        const int added_float_id = doc->refs.back()->id;

        std::vector<std::unique_ptr<RefImage>> items2;
        auto r2 = std::make_unique<RefImage>(); r2->w = 80; r2->h = 40;
        items2.push_back(std::move(r2));
        main_b.add(std::move(items2), at);
        const bool main_added_fixed = doc->refs.back()->fixed_size;
        const int added_main_id = doc->refs.back()->id;

        check("add(): floating view keeps new ref non-fixed under default_fixed_size()==true without changing pref",
              added_nonfixed && pref_preserved && main_added_fixed);
        main_b.remove(added_main_id);
        main_b.remove(added_float_id);
        save_default_fixed_size(false);
    }

    // 8. Main-view CMD_FIXED_SIZE cancels floating crop preview and clears floating hover
    {
        RefImage* free2 = make_solid_ref(main_b, 80, 60, 420, 240, false, 0xff0088ffu);
        const int free2_id = free2->id;
        free_ref->set_crop(10, 10, 90, 90, mv);
        const bool crop_started = start_crop(float_b, free_ref->id);
        float_b.hover_id = free2_id;
        doc->selected = {free_ref->id, free2_id};
        run_ref_command(main_b, CMD_FIXED_SIZE);
        check("main pin: CMD_FIXED_SIZE cancels floating crop preview, clears floating hover, and pins committed geometry",
              crop_started && float_b.crop_id == 0 && !doc->previewing && !crop_active() &&
              float_b.hover_id == 0 && free_ref->fixed_size && free2->fixed_size && free_ref->crop_l() == 10);

        // Now all refs in doc are fixed_size: floating view has ZERO visible refs and renders pure background.
        const RECT float_sel_bounds = float_b.selection_bounds(fv);
        check("all-fixed doc: floating view reports has_visible_refs()==false and empty selection_bounds",
              !float_b.has_visible_refs() && !float_b.has_visible_selection() && IsRectEmpty(&float_sel_bounds));
        TargetSurface clean_surf(600, 400);
        Blit bg{}; bg.kind = Blit::DIB; bg.x = 0; bg.y = 0; bg.w = 600; bg.h = 400;
        float_b.last_render = 0;
        float_b.compose(clean_surf.dc, {0, 0, 600, 400}, bg);
        GdiFlush();
        check("all-fixed doc: floating compose outputs pure background everywhere",
              clean_surf.rgb(80, 140) == 0x00202020u && clean_surf.rgb(330, 190) == 0x00202020u && clean_surf.rgb(440, 260) == 0x00202020u);

        main_b.remove(free2_id);
    }

    // 8b. Hover-to-open "..." menu arm, cancel, suppression after open, and re-arm after leaving button.
    {
        doc->selected = {fixed_ref->id};
        RECT fbtn{};
        main_b.button_rect(*fixed_ref, mv, &fbtn);
        const int bx = (fbtn.left + fbtn.right) / 2, by = (fbtn.top + fbtn.bottom) / 2;
        const bool prev_vis = simulate_visible_windows;
        const HWND prev_act = active_root;
        simulate_visible_windows = true;
        active_root = main_root;
        cancel_menu_hover(nullptr, true);

        update_hover(main_win, bx, by);
        const bool armed_on_btn = menu_hover_hwnd == main_win && menu_hover_id == fixed_ref->id;

        update_hover(main_win, fbtn.left - 12, fbtn.bottom + 12);
        const bool cancelled_off_btn = menu_hover_hwnd == nullptr && menu_hover_id == 0;

        menu_hover_suppressed_hwnd = main_win;
        menu_hover_suppressed_id = fixed_ref->id;
        update_hover(main_win, bx, by);
        const bool suppressed_same = menu_hover_hwnd == nullptr;

        update_hover(main_win, fbtn.left - 12, fbtn.bottom + 12);
        const bool suppress_cleared = menu_hover_suppressed_hwnd == nullptr && menu_hover_suppressed_id == 0;

        update_hover(main_win, bx, by);
        const bool rearmed_after_leave = menu_hover_hwnd == main_win && menu_hover_id == fixed_ref->id;

        cancel_menu_hover(nullptr, true);
        clear_hover(main_win);
        simulate_visible_windows = prev_vis;
        active_root = prev_act;
        check("menu hover: arms on '...' button, cancels off button, suppresses immediate reopen, and re-arms after leaving",
              armed_on_btn && cancelled_off_btn && suppressed_same && suppress_cleared && rearmed_after_leave);
    }

    // 9. sai_window_at() HWND ordering: numerically smaller floating HWND must not hijack main-window traversal
    {
        boards.clear();
        HWND w1 = CreateWindowExW(0, L"STATIC", L"Order win A", WS_POPUP, 100, 100, 300, 300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        HWND w2 = CreateWindowExW(0, L"STATIC", L"Order win B", WS_POPUP, 600, 100, 300, 300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        // Assign the numerically smaller HWND to floating and the larger HWND to main.
        HWND small_float = w1 < w2 ? w1 : w2;
        HWND large_main = w1 < w2 ? w2 : w1;
        RECT main_rc{};
        GetWindowRect(large_main, &main_rc);
        auto b_small = std::make_unique<Board>(small_float, 10, doc);
        b_small->floating = true;
        auto b_large = std::make_unique<Board>(large_main, 11, doc);
        b_large->floating = false;
        Board* expected_main = b_large.get();
        boards[small_float] = std::move(b_small);
        boards[large_main] = std::move(b_large);
        check("ordering fixture: floating HWND is truly first in std::map boards",
              boards.begin()->first == small_float && boards.begin()->second->floating);

        double dx = 0, dy = 0;
        bool outside = false;
        Board* hit_board = board_at({(main_rc.left + main_rc.right) / 2, (main_rc.top + main_rc.bottom) / 2}, &dx, &dy, &outside);
        check("sai_window_at: numerically smaller floating HWND does not hijack main-window lookup",
              hit_board == expected_main);
        check("board_for_doc: prefers non-floating main view over numerically smaller floating view",
              board_for_doc(1) == expected_main);

        boards.clear();
        DestroyWindow(w1);
        DestroyWindow(w2);
    }

    {
        // No real clipboard access. A simulated delayed renderer re-enters the paste on this window.
        HWND canvas = CreateWindowExW(0, L"sflRootWindow", L"Clipboard test", WS_POPUP,
                                     50, 50, 600, 400, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        auto original = std::make_shared<DocRefs>();
        auto replacement = std::make_shared<DocRefs>();
        boards[canvas] = std::make_unique<Board>(canvas, 1, original);
        make_solid_ref(*boards[canvas], 120, 100, 50, 50, true, 0xffff0000u);
        POINT pointer{350, 350};
        ClientToScreen(canvas, &pointer);
        set_sim_pointer(&pointer);
        set_sim_keys(1);
        MSG paste{canvas, WM_KEYDOWN, 'V', 0};
        check("clipboard: paste on the SAI canvas falls through without opening the clipboard",
              !handle(paste) && clipboard.opens == 0);

        pointer = {80, 80};
        ClientToScreen(canvas, &pointer);
        set_sim_pointer(&pointer);
        check("clipboard: delayed image data is read and released without holding the draw lock",
              handle(paste) && clipboard.open_unlocked && clipboard.read_unlocked &&
              clipboard.release_unlocked && clipboard.reads == 1 && original->refs.size() == 2);
        clipboard.empty = true;
        check("clipboard: no supported image leaves the key for SAI",
              !handle(paste) && original->refs.size() == 2);
        clipboard.empty = false;
        clipboard.on_read = [&] {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            boards[canvas] = std::make_unique<Board>(canvas, 1, replacement);
        };
        check("clipboard: a document switch during the read cannot redirect the paste",
              handle(paste) && clipboard.reads == 2 && original->refs.size() == 2 &&
              replacement->refs.empty());
        clipboard.on_read = {};
        set_sim_keys(0);
        set_sim_pointer(nullptr);
        boards.clear();
        DestroyWindow(canvas);
    }

    boards.clear();
    DestroyWindow(float_win);
    DestroyWindow(main_win);
    DestroyWindow(main_root);

    printf("failures=%d\n", failures);
    return failures ? 1 : 0;
}
