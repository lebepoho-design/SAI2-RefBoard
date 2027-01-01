#include "dropfix.h"
#include <shlobj.h>
#include <shlwapi.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include "board.h"

namespace dropfix {
namespace {

std::mutex g_config_lock;
std::wstring g_test_temp_dir;
uint64_t g_prune_age_secs = 24ULL * 60 * 60;
std::atomic<unsigned> g_tmp_seq{0};

bool is_candidate_extension(const wchar_t* ext) {
    if (!ext || !*ext) return false;
    for (const wchar_t* e : {L".png", L".jpg", L".jpeg", L".jpe", L".jfif", L".bmp", L".webp", L".gif"})
        if (!_wcsicmp(ext, e)) return true;
    return false;
}

enum class RealFormat { Unknown, Jpeg, Png, Bmp, Webp, Gif };

RealFormat detect_magic(const uint8_t* h, DWORD n) {
    if (n >= 3 && h[0] == 0xFF && h[1] == 0xD8 && h[2] == 0xFF) return RealFormat::Jpeg;
    if (n >= 8 && h[0] == 0x89 && h[1] == 0x50 && h[2] == 0x4E && h[3] == 0x47 &&
        h[4] == 0x0D && h[5] == 0x0A && h[6] == 0x1A && h[7] == 0x0A)
        return RealFormat::Png;
    if (n >= 2 && h[0] == 0x42 && h[1] == 0x4D) return RealFormat::Bmp;
    if (n >= 12 && memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WEBP", 4) == 0) return RealFormat::Webp;
    if (n >= 6 && (memcmp(h, "GIF87a", 6) == 0 || memcmp(h, "GIF89a", 6) == 0)) return RealFormat::Gif;
    return RealFormat::Unknown;
}

bool extension_matches_sai(const wchar_t* ext, RealFormat fmt) {
    switch (fmt) {
    case RealFormat::Jpeg:
        return !_wcsicmp(ext, L".jpg") || !_wcsicmp(ext, L".jpeg") || !_wcsicmp(ext, L".jpe");
    case RealFormat::Png:
        return !_wcsicmp(ext, L".png");
    case RealFormat::Bmp:
        return !_wcsicmp(ext, L".bmp");
    case RealFormat::Webp:
    case RealFormat::Gif:
        return false;  // SAI2 does not open WebP or GIF natively under any extension.
    case RealFormat::Unknown:
        return true;
    }
    return true;
}

const wchar_t* target_extension(RealFormat fmt) {
    switch (fmt) {
    case RealFormat::Jpeg: return L".jpg";
    case RealFormat::Png: return L".png";
    case RealFormat::Bmp: return L".bmp";
    case RealFormat::Webp:
    case RealFormat::Gif: return L".png";
    case RealFormat::Unknown: return L"";
    }
    return L"";
}

uint64_t fnv1a_update(uint64_t h, const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::wstring hash_subdir_name(const std::wstring& path, uint64_t size, const FILETIME& mtime, const wchar_t* target_ext) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : path) {
        const wchar_t low = (ch >= L'A' && ch <= L'Z') ? wchar_t(ch - L'A' + L'a') : ch;
        h = fnv1a_update(h, &low, sizeof low);
    }
    h = fnv1a_update(h, &size, sizeof size);
    h = fnv1a_update(h, &mtime.dwLowDateTime, sizeof mtime.dwLowDateTime);
    h = fnv1a_update(h, &mtime.dwHighDateTime, sizeof mtime.dwHighDateTime);
    h = fnv1a_update(h, target_ext, wcslen(target_ext) * sizeof(wchar_t));
    wchar_t buf[20];
    swprintf(buf, 20, L"%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::wstring sanitize_stem(const std::wstring& path) {
    const wchar_t* base = PathFindFileNameW(path.c_str());
    const wchar_t* ext = PathFindExtensionW(base);
    std::wstring stem(base, ext > base ? size_t(ext - base) : wcslen(base));
    std::wstring clean;
    clean.reserve((std::min)(stem.size(), size_t(64)));
    for (wchar_t ch : stem) {
        if (clean.size() >= 64) break;
        if (ch < 32 || wcschr(L"<>:\"/\\|?*", ch)) clean.push_back(L'_');
        else clean.push_back(ch);
    }
    while (!clean.empty() && (clean.back() == L' ' || clean.back() == L'.')) clean.pop_back();
    if (clean.empty()) return L"image";
    return clean;
}

std::wstring temp_root_dir() {
    {
        std::lock_guard<std::mutex> g(g_config_lock);
        if (!g_test_temp_dir.empty()) return g_test_temp_dir;
    }
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetTempPathW(DWORD(sizeof(buf) / sizeof(buf[0])), buf);
    if (!n || n >= sizeof(buf) / sizeof(buf[0])) return {};
    std::wstring root(buf, n);
    while (!root.empty() && (root.back() == L'\\' || root.back() == L'/')) root.pop_back();
    return root + L"\\SAI2-RefBoard-drop";
}

uint64_t filetime_u64(const FILETIME& ft) {
    return (uint64_t(ft.dwHighDateTime) << 32) | uint64_t(ft.dwLowDateTime);
}

void remove_dir_shallow(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            const std::wstring child = dir + L"\\" + fd.cFileName;
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(child.c_str());
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    RemoveDirectoryW(dir.c_str());
}

void prune_stale_subdirs(const std::wstring& root, const std::wstring& keep_name) {
    uint64_t max_age_secs = 0;
    {
        std::lock_guard<std::mutex> g(g_config_lock);
        max_age_secs = g_prune_age_secs;
    }
    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);
    const uint64_t now = filetime_u64(now_ft);
    const uint64_t threshold = max_age_secs * 10000000ULL;

    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((root + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (!_wcsicmp(fd.cFileName, keep_name.c_str())) continue;
        const uint64_t mt = filetime_u64(fd.ftLastWriteTime);
        if (now >= mt && (now - mt) >= threshold) {
            const std::wstring entry = root + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_dir_shallow(entry);
            else DeleteFileW(entry.c_str());
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

bool ensure_dir(const std::wstring& path) {
    if (CreateDirectoryW(path.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

bool file_matches_size(const std::wstring& path, uint64_t expected_size) {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) return false;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    const uint64_t actual = (uint64_t(info.nFileSizeHigh) << 32) | uint64_t(info.nFileSizeLow);
    return expected_size == 0 ? actual > 0 : actual == expected_size;
}

bool write_bytes_atomic(const std::wstring& dest, const uint8_t* data, size_t size, std::wstring* final_path) {
    const unsigned seq = ++g_tmp_seq;
    const std::wstring tmp = dest + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(seq);
    HANDLE out = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return false;
    size_t written_total = 0;
    bool ok = true;
    while (written_total < size) {
        const DWORD chunk = DWORD((std::min)(size - written_total, size_t(1u << 20)));
        DWORD wrote = 0;
        if (!WriteFile(out, data + written_total, chunk, &wrote, nullptr) || wrote != chunk) {
            ok = false;
            break;
        }
        written_total += wrote;
    }
    CloseHandle(out);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        *final_path = dest;
        return true;
    }
    // If dest is locked by an already-open canvas, place beside it with a fresh suffix.
    const wchar_t* ext = PathFindExtensionW(dest.c_str());
    const std::wstring alt = dest.substr(0, size_t(ext - dest.c_str())) + L"_" + std::to_wstring(seq) + ext;
    if (MoveFileExW(tmp.c_str(), alt.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        *final_path = alt;
        return true;
    }
    DeleteFileW(tmp.c_str());
    return false;
}

bool copy_shared_atomic(const std::wstring& src, const std::wstring& dest, uint64_t expected_size, std::wstring* final_path) {
    if (file_matches_size(dest, expected_size)) {
        *final_path = dest;
        return true;
    }
    HANDLE in = CreateFileW(src.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (in == INVALID_HANDLE_VALUE) return false;
    const unsigned seq = ++g_tmp_seq;
    const std::wstring tmp = dest + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(seq);
    HANDLE out = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        CloseHandle(in);
        return false;
    }
    std::vector<uint8_t> buf(65536);
    bool ok = true;
    uint64_t copied = 0;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(in, buf.data(), DWORD(buf.size()), &got, nullptr)) { ok = false; break; }
        if (!got) break;
        DWORD wrote = 0;
        if (!WriteFile(out, buf.data(), got, &wrote, nullptr) || wrote != got) { ok = false; break; }
        copied += wrote;
    }
    CloseHandle(out);
    CloseHandle(in);
    if (!ok || copied == 0) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        *final_path = dest;
        return true;
    }
    const wchar_t* ext = PathFindExtensionW(dest.c_str());
    const std::wstring alt = dest.substr(0, size_t(ext - dest.c_str())) + L"_" + std::to_wstring(seq) + ext;
    if (MoveFileExW(tmp.c_str(), alt.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        *final_path = alt;
        return true;
    }
    DeleteFileW(tmp.c_str());
    return false;
}

bool fix_single_file(const std::wstring& path, std::wstring* out_path) {
    const wchar_t* ext = PathFindExtensionW(path.c_str());
    if (!is_candidate_extension(ext)) return false;

    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    uint8_t header[16]{};
    DWORD got = 0;
    const bool meta_ok = GetFileInformationByHandle(f, &info) != FALSE &&
                         !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    const uint64_t size = meta_ok ? ((uint64_t(info.nFileSizeHigh) << 32) | uint64_t(info.nFileSizeLow)) : 0;
    const bool read_ok = meta_ok && size > 0 && size < (1ULL << 30) && ReadFile(f, header, sizeof header, &got, nullptr) != FALSE;
    CloseHandle(f);
    if (!read_ok || got == 0) return false;

    const RealFormat fmt = detect_magic(header, got);
    if (fmt == RealFormat::Unknown || extension_matches_sai(ext, fmt)) return false;

    const std::wstring root = temp_root_dir();
    if (root.empty() || !ensure_dir(root)) return false;
    const wchar_t* target_ext = target_extension(fmt);
    const std::wstring subname = hash_subdir_name(path, size, info.ftLastWriteTime, target_ext);
    const std::wstring subdir = root + L"\\" + subname;
    if (!ensure_dir(subdir)) return false;

    const std::wstring dest = subdir + L"\\" + sanitize_stem(path) + target_ext;
    std::wstring written;
    bool ok = false;
    if (fmt == RealFormat::Webp || fmt == RealFormat::Gif) {
        if (file_matches_size(dest, 0)) {
            written = dest;
            ok = true;
        } else {
            std::string err;
            auto img = load_image(path, &err);
            std::vector<uint32_t> pixels;
            std::vector<uint8_t> png;
            if (img && ref_pixels(*img, &pixels) && encode_png_bytes(img->w, img->h, pixels.data(), &png, &err))
                ok = write_bytes_atomic(dest, png.data(), png.size(), &written);
        }
    } else {
        ok = copy_shared_atomic(path, dest, size, &written);
    }
    if (!ok) return false;
    prune_stale_subdirs(root, subname);
    *out_path = std::move(written);
    return true;
}

class FixedDropDataObject : public IDataObject {
public:
    FixedDropDataObject(IDataObject* inner, std::vector<std::wstring> files)
        : inner_(inner), files_(std::move(files)) {
        if (inner_) inner_->AddRef();
    }
    ~FixedDropDataObject() {
        if (inner_) inner_->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        if (id == IID_IUnknown || id == IID_IDataObject) {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = InterlockedDecrement(&refs_);
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* fe, STGMEDIUM* out) override {
        if (!fe || !out) return E_INVALIDARG;
        if (fe->cfFormat == CF_HDROP && (fe->tymed & TYMED_HGLOBAL) &&
            (fe->dwAspect == DVASPECT_CONTENT || fe->dwAspect == 0) && fe->lindex == -1) {
            HDROP drop = build_hdrop(files_, {0, 0}, FALSE);
            if (!drop) return E_OUTOFMEMORY;
            out->tymed = TYMED_HGLOBAL;
            out->hGlobal = static_cast<HGLOBAL>(drop);
            out->pUnkForRelease = nullptr;
            return S_OK;
        }
        return inner_ ? inner_->GetData(fe, out) : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC* fe, STGMEDIUM* out) override {
        return inner_ ? inner_->GetDataHere(fe, out) : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* fe) override {
        if (!fe) return E_INVALIDARG;
        if (fe->cfFormat == CF_HDROP && (fe->tymed & TYMED_HGLOBAL) &&
            (fe->dwAspect == DVASPECT_CONTENT || fe->dwAspect == 0) && fe->lindex == -1)
            return S_OK;
        return inner_ ? inner_->QueryGetData(fe) : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC* in, FORMATETC* out) override {
        if (inner_) return inner_->GetCanonicalFormatEtc(in, out);
        if (!out) return E_INVALIDARG;
        out->ptd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC* fe, STGMEDIUM* m, BOOL release) override {
        return inner_ ? inner_->SetData(fe, m, release) : E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD dir, IEnumFORMATETC** out) override {
        return inner_ ? inner_->EnumFormatEtc(dir, out) : E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC* fe, DWORD advf, IAdviseSink* sink, DWORD* conn) override {
        return inner_ ? inner_->DAdvise(fe, advf, sink, conn) : OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD conn) override {
        return inner_ ? inner_->DUnadvise(conn) : OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA** out) override {
        return inner_ ? inner_->EnumDAdvise(out) : OLE_E_ADVISENOTSUPPORTED;
    }

private:
    IDataObject* inner_;
    std::vector<std::wstring> files_;
    LONG refs_ = 1;
};

}  // namespace

std::vector<std::wstring> hdrop_all_files(HDROP drop) {
    std::vector<std::wstring> files;
    if (!drop) return files;
    const UINT n = DragQueryFileW(drop, 0xffffffff, nullptr, 0);
    files.reserve(n);
    for (UINT i = 0; i < n; ++i) {
        const UINT len = DragQueryFileW(drop, i, nullptr, 0);
        if (!len) continue;
        std::wstring path(len, L'\0');
        if (DragQueryFileW(drop, i, path.data(), len + 1)) files.push_back(std::move(path));
    }
    return files;
}

HDROP build_hdrop(const std::vector<std::wstring>& files, POINT pt, BOOL nc) {
    size_t total_chars = 1;  // final double-null terminator
    for (const auto& f : files) total_chars += f.size() + 1;
    const size_t bytes = sizeof(DROPFILES) + total_chars * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GHND, bytes);
    if (!g) return nullptr;
    auto* df = static_cast<DROPFILES*>(GlobalLock(g));
    if (!df) {
        GlobalFree(g);
        return nullptr;
    }
    df->pFiles = sizeof(DROPFILES);
    df->pt = pt;
    df->fNC = nc;
    df->fWide = TRUE;
    auto* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES));
    for (const auto& f : files) {
        memcpy(dst, f.c_str(), (f.size() + 1) * sizeof(wchar_t));
        dst += f.size() + 1;
    }
    *dst = L'\0';
    GlobalUnlock(g);
    return reinterpret_cast<HDROP>(g);
}

bool prepare_sai_drop_files(const std::vector<std::wstring>& in, std::vector<std::wstring>* out) {
    if (!out) return false;
    out->clear();
    out->reserve(in.size());
    bool any_fixed = false;
    for (const auto& path : in) {
        std::wstring fixed;
        if (fix_single_file(path, &fixed)) {
            out->push_back(std::move(fixed));
            any_fixed = true;
        } else {
            out->push_back(path);
        }
    }
    return any_fixed;
}

HDROP rewrite_hdrop_for_sai(HDROP drop) {
    if (!drop) return nullptr;
    const auto files = hdrop_all_files(drop);
    if (files.empty()) return nullptr;
    std::vector<std::wstring> fixed;
    if (!prepare_sai_drop_files(files, &fixed)) return nullptr;

    POINT pt{};
    BOOL nc = FALSE;
    if (const auto* df = static_cast<const DROPFILES*>(GlobalLock(drop))) {
        pt = df->pt;
        nc = df->fNC;
        GlobalUnlock(drop);
    } else {
        DragQueryPoint(drop, &pt);
    }
    return build_hdrop(fixed, pt, nc);
}

IDataObject* create_fixed_drop_data_object(IDataObject* inner, std::vector<std::wstring> fixed_files) {
    return new FixedDropDataObject(inner, std::move(fixed_files));
}

HRESULT forward_sai_drop(IDropTarget* inner, IDataObject* d, DWORD keys, POINTL pt, DWORD* effect, DWORD offered_effect) {
    if (!inner) return E_INVALIDARG;
    if (!d) return inner->Drop(d, keys, pt, effect);

    FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM m{};
    std::vector<std::wstring> files;
    if (d->GetData(&fe, &m) == S_OK) {
        if (m.tymed == TYMED_HGLOBAL && m.hGlobal) files = hdrop_all_files(static_cast<HDROP>(m.hGlobal));
        ReleaseStgMedium(&m);
    }
    std::vector<std::wstring> fixed;
    if (files.empty() || !prepare_sai_drop_files(files, &fixed))
        return inner->Drop(d, keys, pt, effect);

    IDataObject* wrapped = create_fixed_drop_data_object(d, std::move(fixed));
    // SAI2's IDropTarget caches the CF_HDROP STGMEDIUM during DragEnter and ignores the Drop
    // IDataObject argument, so refresh inner via DragLeave -> DragEnter(wrapped) before Drop.
    inner->DragLeave();
    DWORD enter_effect = offered_effect ? offered_effect : (effect && *effect ? *effect : DROPEFFECT_COPY);
    inner->DragEnter(wrapped, keys, pt, &enter_effect);
    const HRESULT hr = inner->Drop(wrapped, keys, pt, effect);
    wrapped->Release();
    return hr;
}

void set_temp_dir_for_test(const std::wstring& dir) {
    std::lock_guard<std::mutex> g(g_config_lock);
    g_test_temp_dir = dir;
}

void set_prune_age_seconds_for_test(uint64_t secs) {
    std::lock_guard<std::mutex> g(g_config_lock);
    g_prune_age_secs = secs;
}

}  // namespace dropfix
