// Getting images in: drag & drop, clipboard paste, open dialog; plus Delete for the selected refs.
//   - drop image files / browser images on the gray area (or on a ref) -> new refs at that point;
//     drops on the document itself still go to SAI
//   - Ctrl+V with the pointer over the gray area and an image on the clipboard -> paste as ref
//   - Ctrl+Shift+R -> open dialog
//   - Delete / Backspace while refs are selected -> remove them
#include "transfer.h"
#include <windows.h>
#include <commdlg.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include "board.h"
#include "dropfix.h"
#include "input.h"
#include "refsfile.h"

extern HMODULE g_module;

namespace {

using Images = std::vector<std::unique_ptr<RefImage>>;

std::atomic<unsigned> ole_registered, ole_enter, ole_drop, ole_ours;  // debug counters

CLIPFORMAT cf(const wchar_t* name) { return CLIPFORMAT(RegisterClipboardFormatW(name)); }

bool get_bytes(IDataObject* d, CLIPFORMAT format, LONG index, std::vector<uint8_t>* out) {
    FORMATETC fe{format, nullptr, DVASPECT_CONTENT, index, TYMED_HGLOBAL | TYMED_ISTREAM};
    STGMEDIUM m{};
    if (d->GetData(&fe, &m) != S_OK) return false;
    if (m.tymed == TYMED_HGLOBAL) {
        const size_t n = GlobalSize(m.hGlobal);
        if (const void* p = GlobalLock(m.hGlobal)) {
            out->assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
            GlobalUnlock(m.hGlobal);
        }
    } else if (m.tymed == TYMED_ISTREAM) {
        uint8_t buf[65536];
        for (;;) {
            ULONG got = 0;
            const HRESULT hr = m.pstm->Read(buf, sizeof buf, &got);
            out->insert(out->end(), buf, buf + got);
            if (hr != S_OK || !got) break;
        }
    }
    ReleaseStgMedium(&m);
    return !out->empty();
}

std::vector<std::wstring> hdrop_files(HDROP drop) {
    std::vector<std::wstring> files;
    const UINT n = DragQueryFileW(drop, 0xffffffff, nullptr, 0);
    for (UINT i = 0; i < n; ++i) {
        wchar_t path[MAX_PATH * 4];
        if (DragQueryFileW(drop, i, path, MAX_PATH * 4) && is_image_file(path)) files.push_back(path);
    }
    return files;
}

std::vector<std::wstring> data_files(IDataObject* d) {
    FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM m{};
    if (d->GetData(&fe, &m) != S_OK) return {};
    auto files = hdrop_files(static_cast<HDROP>(m.hGlobal));
    ReleaseStgMedium(&m);
    return files;
}

// Packed DIB (CF_DIB / CF_DIBV5) -> ref.
std::unique_ptr<RefImage> from_dib(const std::vector<uint8_t>& dib, std::string* err) {
    int w, h;
    std::vector<uint32_t> px;
    return parse_dib(dib, &w, &h, &px) ? image_from_pixels(w, h, px.data(), err) : nullptr;
}

std::wstring describe_image_error(const std::string& err, int failed_count) {
    std::wstring reason;
    if (err.find("memory") != std::string::npos) {
        reason = L"这张图片占用内存过大（超过当前内存限制）。";
    } else if (err == "unsupported image size") {
        reason = L"图片尺寸超出支持范围（宽或高超过 30000 像素）。";
    } else if (err == "cannot open file" || err == "cannot read file") {
        reason = L"无法读取图片文件（文件可能被占用、已移动或没有权限）。";
    } else {
        reason = L"不支持该图片格式或图片数据已损坏。";
    }
    if (failed_count > 1) {
        reason = L"有 " + std::to_wstring(failed_count) + L" 张参考图未能载入：\n" + reason;
    } else {
        reason = L"参考图未能载入：\n" + reason;
    }
    return reason;
}

void report_image_failure(HWND canvas, const std::string& err, int failed_count) {
    if (!canvas || failed_count <= 0) return;
    PostMessageW(canvas, WM_RB_NOTICE, NOTICE_IMAGE_FAILED,
                 reinterpret_cast<LPARAM>(new std::wstring(describe_image_error(err, failed_count))));
}

// Everything image-like a drag or the clipboard carries, best source first.
Images images_from(IDataObject* d, bool probe_only, bool* found, std::string* last_err = nullptr, int* failed_count = nullptr) {
    Images out;
    std::string err;
    *found = false;
    if (last_err) last_err->clear();
    if (failed_count) *failed_count = 0;
    auto record_fail = [&] {
        if (last_err && !err.empty()) *last_err = err;
        if (failed_count) ++(*failed_count);
    };
    if (auto files = data_files(d); !files.empty()) {
        *found = true;
        if (!probe_only) {
            for (auto& f : files) {
                err.clear();
                if (auto r = load_image(f, &err)) out.push_back(std::move(r));
                else record_fail();
            }
        }
        return out;
    }
    // Virtual files (e.g. images dragged out of a browser or an archive).
    std::vector<uint8_t> desc;
    if (get_bytes(d, cf(L"FileGroupDescriptorW"), -1, &desc) && desc.size() >= sizeof(UINT)) {
        const auto* group = reinterpret_cast<const FILEGROUPDESCRIPTORW*>(desc.data());
        for (UINT i = 0; i < group->cItems && sizeof(UINT) + (i + 1) * sizeof(FILEDESCRIPTORW) <= desc.size(); ++i) {
            if (!is_image_file(group->fgd[i].cFileName)) continue;
            *found = true;
            if (probe_only) return out;
            std::vector<uint8_t> bytes;
            err.clear();
            if (get_bytes(d, cf(L"FileContents"), LONG(i), &bytes)) {
                if (auto r = decode_image(std::move(bytes), group->fgd[i].cFileName, &err)) out.push_back(std::move(r));
                else record_fail();
            } else {
                err = "cannot read file";
                record_fail();
            }
        }
        if (*found) return out;
    }
    FORMATETC png{cf(L"PNG"), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL | TYMED_ISTREAM};
    FORMATETC v5{CF_DIBV5, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    FORMATETC dib{CF_DIB, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    for (FORMATETC* fe : {&png, &v5, &dib}) {
        if (d->QueryGetData(fe) != S_OK) continue;
        *found = true;
        if (probe_only) return out;
        std::vector<uint8_t> bytes;
        if (!get_bytes(d, fe->cfFormat, -1, &bytes)) continue;
        err.clear();
        auto r = fe == &png ? decode_image(std::move(bytes), L"pasted.png", &err) : from_dib(bytes, &err);
        if (r) { out.push_back(std::move(r)); return out; }
        record_fail();
    }
    return out;
}

// Place new refs at a screen point on a board (centered there), or left of the document.
void place(Board& b, Images items, const double* at) {
    if (!items.empty()) b.add(std::move(items), at);
}

// ---- OLE drag & drop: wrap every drop target SAI registers -----------------------------
class DropProxy : public IDropTarget {
public:
    explicit DropProxy(IDropTarget* inner) : inner_(inner) { inner_->AddRef(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id == IID_IUnknown || id == IID_IDropTarget) { *out = this; AddRef(); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = InterlockedDecrement(&refs_);
        if (!n) { inner_->Release(); delete this; }
        return n;
    }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* d, DWORD keys, POINTL pt, DWORD* effect) override {
        bool found;
        images_from(d, true, &found);
        candidate_ = found;
        offered_ = effect ? *effect : DROPEFFECT_COPY;
        ++ole_enter;
        const DWORD offered = offered_;
        const HRESULT hr = inner_->DragEnter(d, keys, pt, effect);
        if (ours(pt)) *effect = offered & DROPEFFECT_COPY ? DROPEFFECT_COPY : offered & DROPEFFECT_LINK;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL pt, DWORD* effect) override {
        if (ours(pt)) {
            *effect = *effect & DROPEFFECT_COPY ? DROPEFFECT_COPY : *effect & DROPEFFECT_LINK;
            return S_OK;
        }
        return inner_->DragOver(keys, pt, effect);
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override { return inner_->DragLeave(); }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* d, DWORD keys, POINTL pt, DWORD* effect) override {
        ++ole_drop;
        if (!ours(pt)) return dropfix::forward_sai_drop(inner_, d, keys, pt, effect, offered_);
        ++ole_ours;
        inner_->DragLeave();
        bool found;
        std::string err;
        int failed_count = 0;
        Images items = images_from(d, false, &found, &err, &failed_count);
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        double at[2];
        bool outside;
        if (Board* b = board_at({pt.x, pt.y}, &at[0], &at[1], &outside)) {
            place(*b, std::move(items), at);
            if (failed_count > 0) report_image_failure(b->hwnd, err, failed_count);
        }
        *effect = DROPEFFECT_COPY;
        return S_OK;
    }

private:
    bool ours(POINTL pt) const {
        if (!candidate_) return false;
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        double dx, dy;
        bool outside = false;
        return board_at({pt.x, pt.y}, &dx, &dy, &outside) && outside;
    }
    IDropTarget* inner_;
    LONG refs_ = 1;
    bool candidate_ = false;
    DWORD offered_ = DROPEFFECT_COPY;
};

using RegisterDragDropFn = HRESULT(WINAPI*)(HWND, IDropTarget*);
using DragAcceptFilesFn = void(WINAPI*)(HWND, BOOL);
RegisterDragDropFn real_register;
DragAcceptFilesFn real_drag_accept;

HRESULT WINAPI hook_register(HWND hwnd, IDropTarget* target) {
    if (hwnd) install_key_hook(GetWindowThreadProcessId(hwnd, nullptr));
    if (!target) return real_register(hwnd, target);
    ++ole_registered;
    auto* proxy = new DropProxy(target);
    const HRESULT hr = real_register(hwnd, proxy);
    proxy->Release();  // RegisterDragDrop holds its own reference
    return hr;
}

void WINAPI hook_drag_accept(HWND hwnd, BOOL accept) {
    if (real_drag_accept) real_drag_accept(hwnd, accept);
    else DragAcceptFiles(hwnd, accept);
    if (accept && hwnd) {
        install_key_hook(GetWindowThreadProcessId(hwnd, nullptr));
        ChangeWindowMessageFilterEx(hwnd, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(hwnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(hwnd, 0x0049 /* WM_COPYGLOBALDATA */, MSGFLT_ALLOW, nullptr);
    }
}

// ---- keyboard and WM_DROPFILES, seen before SAI dispatches them ---------------------------
std::mutex msg_hook_lock;
HHOOK msg_hook;
DWORD hook_error;
std::atomic<unsigned> seen_msgs, seen_keys, seen_drops, seen_pointer;

Board* board_with_selection(HWND target) {
    POINT p = pointer_pos();
    double dx, dy;
    bool outside;
    if (Board* b = board_at(p, &dx, &dy, &outside)) {
        if (b->has_visible_selection()) return b;
        if (b->floating) return nullptr;
    }
    if (Board* focused = board_for(target)) {
        if (focused->has_visible_selection()) return focused;
        if (focused->floating) return nullptr;
    }
    Board* b = board_for(active_canvas);
    return b && b->has_visible_selection() ? b : nullptr;
}

// True when the message was consumed.
bool handle(MSG& m) {
    if (m.message == WM_DROPFILES) {
        auto drop = reinterpret_cast<HDROP>(m.wParam);
        POINT p;
        DragQueryPoint(drop, &p);
        ClientToScreen(m.hwnd, &p);
        bool to_board = false;
        double at[2]{};
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            bool outside = false;
            if (Board* b = board_at(p, &at[0], &at[1], &outside); b && outside) to_board = true;
        }
        if (to_board) {
            auto files = hdrop_files(drop);
            if (!files.empty()) {
                Images items;
                std::string err, last_err;
                int failed_count = 0;
                for (auto& f : files) {
                    err.clear();
                    if (auto r = load_image(f, &err)) items.push_back(std::move(r));
                    else { last_err = err; ++failed_count; }
                }
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                bool outside = false;
                if (Board* b = board_at(p, &at[0], &at[1], &outside); b && outside) {
                    place(*b, std::move(items), at);
                    if (failed_count > 0) report_image_failure(b->hwnd, last_err, failed_count);
                }
                DragFinish(drop);
                return true;
            }
        }
        if (HDROP fixed = dropfix::rewrite_hdrop_for_sai(drop)) {
            DragFinish(drop);
            m.wParam = reinterpret_cast<WPARAM>(fixed);
        }
        return false;
    }
    if (m.message != WM_KEYDOWN) return false;
    // Keys typed into one of SAI's text fields (layer name, brush size ...) are never ours: those
    // have keyboard focus then, instead of the main window or a canvas.
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        if (GetParent(m.hwnd) && !board_for(m.hwnd)) return false;
    }
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        if (crop_key(int(m.wParam))) return true;
    }
    const bool ctrl = key_held(VK_CONTROL), shift = key_held(VK_SHIFT), alt = key_held(VK_MENU);
    if (m.wParam == 'V' && ctrl && !shift && !alt) {
        POINT p = pointer_pos();
        HWND target;
        uintptr_t view, native_doc;
        std::shared_ptr<DocRefs> doc;
        double at[2];
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            bool outside;
            Board* b = board_at(p, &at[0], &at[1], &outside);
            if (!b || !outside) return false;
            target = b->hwnd;
            view = b->view_obj;
            native_doc = sai::view_doc(view);
            doc = b->doc;
        }
        Images items;
        {
            // Delayed clipboard rendering can call back into SAI and wait for its drawing threads.
            IDataObject* d = nullptr;
            if (OleGetClipboard(&d) != S_OK || !d) return false;
            const auto release = [](IDataObject* object) { object->Release(); };
            const std::unique_ptr<IDataObject, decltype(release)> clipboard(d, release);
            bool found;
            items = images_from(clipboard.get(), false, &found);
        }
        if (items.empty()) return false;
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_for(target);
        if (b && b->doc == doc && b->view_obj == view && sai::view_doc(view) == native_doc)
            place(*b, std::move(items), at);
        // The paste was claimed for the original document, even if the view closed during the read.
        return true;
    }
    if (m.wParam == 'R' && ctrl && shift && !alt) {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        POINT p = pointer_pos();
        double dx, dy;
        bool outside;
        Board* b = board_at(p, &dx, &dy, &outside);
        if (!b) b = board_for(active_canvas);
        if (!b) return false;
        PostMessageW(b->hwnd, WM_RB_OPEN, 0, 0);
        return true;
    }
    if ((m.wParam == VK_DELETE || m.wParam == VK_BACK) && !ctrl && !alt && !sai::edit_mode() && !crop_active()) {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        Board* b = board_with_selection(m.hwnd);
        return b && b->remove_selected();
    }
    return false;
}

LRESULT CALLBACK msg_proc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && wp == PM_REMOVE) {
        MSG& m = *reinterpret_cast<MSG*>(lp);
        ++seen_msgs;
        if (m.message == WM_KEYDOWN) ++seen_keys;
        if (m.message == WM_DROPFILES) ++seen_drops;
        if (m.message >= WM_POINTERUPDATE && m.message <= WM_POINTERUP) ++seen_pointer;
        if (m.wParam == VK_MENU && (m.message == WM_SYSKEYDOWN || m.message == WM_SYSKEYUP ||
                                   m.message == WM_KEYDOWN || m.message == WM_KEYUP))
            refresh_ref_cursor();
        if (handle(m)) m.message = WM_NULL;
    }
    return CallNextHookEx(msg_hook, code, wp, lp);
}

}  // namespace

void install_drop_hook(void* (*patch_iat)(const char*, const char*, void*)) {
    real_register = reinterpret_cast<RegisterDragDropFn>(patch_iat("ole32.dll", "RegisterDragDrop", reinterpret_cast<void*>(hook_register)));
    real_drag_accept = reinterpret_cast<DragAcceptFilesFn>(patch_iat("SHELL32.dll", "DragAcceptFiles", reinterpret_cast<void*>(hook_drag_accept)));
}

void allow_low_integrity_drops(HWND canvas) {
    // If SAI runs elevated, OLE drags from normal apps are blocked by Windows; plain
    // WM_DROPFILES can still be let through for the canvas and its root window.
    for (HWND h : {canvas, GetAncestor(canvas, GA_ROOT)}) {
        ChangeWindowMessageFilterEx(h, WM_DROPFILES, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(h, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
        ChangeWindowMessageFilterEx(h, 0x0049 /* WM_COPYGLOBALDATA */, MSGFLT_ALLOW, nullptr);
    }
}

void install_key_hook(DWORD ui_thread) {
    if (!ui_thread) return;
    std::lock_guard<std::mutex> g(msg_hook_lock);
    if (!msg_hook) msg_hook = SetWindowsHookExW(WH_GETMESSAGE, msg_proc, g_module, ui_thread);
    if (!msg_hook) hook_error = GetLastError();
}

std::string transfer_stats() {
    char buf[200];
    snprintf(buf, sizeof buf, "hook=%p err=%lu msgs=%u keys=%u pointer=%u wm_dropfiles=%u ole: registered=%u enter=%u drop=%u ours=%u\n", (void*)msg_hook, hook_error,
             seen_msgs.load(), seen_keys.load(), seen_pointer.load(), seen_drops.load(), ole_registered.load(), ole_enter.load(), ole_drop.load(), ole_ours.load());
    return buf;
}

void open_refs_dialog(HWND canvas) {
    std::vector<wchar_t> buf(32768, L'\0');
    OPENFILENAMEW ofn{sizeof ofn};
    ofn.hwndOwner = GetAncestor(canvas, GA_ROOT);
    ofn.lpstrFilter = L"图片 (*.png;*.jpg;*.jpeg;*.webp;*.bmp;*.gif;*.tif;*.tiff)\0*.png;*.jpg;*.jpeg;*.jpe;*.jfif;*.webp;*.bmp;*.gif;*.tif;*.tiff\0所有文件\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = DWORD(buf.size());
    ofn.lpstrTitle = L"添加参考图";
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    // Multi-select: directory, then file names, double-NUL terminated. Single: full path.
    std::vector<std::wstring> files;
    const std::wstring first = buf.data();
    for (const wchar_t* p = buf.data() + first.size() + 1; *p; p += wcslen(p) + 1) files.push_back(first + L"\\" + p);
    if (files.empty()) files.push_back(first);
    Images items;
    std::string err, last_err;
    int failed_count = 0;
    for (auto& f : files) {
        err.clear();
        if (auto r = load_image(f, &err)) items.push_back(std::move(r));
        else { last_err = err; ++failed_count; }
    }
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    Board* b = board_for(canvas);
    if (!b) return;
    POINT p = pointer_pos();
    double at[2];
    bool outside;
    const bool at_pointer = board_at(p, &at[0], &at[1], &outside) == b && outside;
    place(*b, std::move(items), at_pointer ? at : nullptr);
    if (failed_count > 0) report_image_failure(b->hwnd, last_err, failed_count);
}
