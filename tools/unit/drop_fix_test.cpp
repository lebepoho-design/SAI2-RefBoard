// Unit tests for dropfix (QQ NT fake-.png, .jfif, mismatched extensions, GIF/WebP conversion,
// WM_DROPFILES HDROP rewriting, and SAI2-modeled OLE IDropTarget refresh).
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include "board.h"
#include "dropfix.h"
#include "../../src/image.cpp"

// Minimal stubs matching bugfix_20261213_test.cpp so refsfile/refmem link cleanly.
std::recursive_mutex boards_lock;
std::map<HWND, std::unique_ptr<Board>> boards;
int next_ref_id() { static int n; return ++n; }
RefImage* Board::find(int id) {
    for (auto& r : refs)
        if (r->id == id) return r.get();
    return nullptr;
}
void Board::changed() {}
Board::~Board() {}
void cancel_crop(Board&) {}
Board* board_for_doc(uintptr_t) { return nullptr; }

static int failed = 0;
static void yes(const char* what, bool ok) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failed += !ok;
}

static bool write_all(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    const bool ok = WriteFile(f, bytes.data(), DWORD(bytes.size()), &wrote, nullptr) && wrote == bytes.size();
    CloseHandle(f);
    return ok;
}

static std::vector<uint8_t> read_all(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    std::vector<uint8_t> out;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0) {
        out.resize(size_t(sz.QuadPart));
        DWORD got = 0;
        if (!ReadFile(f, out.data(), DWORD(out.size()), &got, nullptr) || got != out.size()) out.clear();
    }
    CloseHandle(f);
    return out;
}

static std::vector<uint8_t> encode_gdiplus_2x2(const CLSID& clsid) {
    gdiplus_ready();
    uint32_t px[4] = {0xffff2233u, 0xff22cc44u, 0xff3355ffu, 0xffffffffu};
    Gdiplus::Bitmap bmp(2, 2, 8, PixelFormat32bppARGB, reinterpret_cast<BYTE*>(px));
    IStream* s = nullptr;
    if (CreateStreamOnHGlobal(nullptr, TRUE, &s) != S_OK || !s) return {};
    std::vector<uint8_t> out;
    if (bmp.Save(s, &clsid, nullptr) == Gdiplus::Ok) {
        STATSTG st{};
        s->Stat(&st, STATFLAG_NONAME);
        out.resize(size_t(st.cbSize.QuadPart));
        LARGE_INTEGER z{};
        s->Seek(z, STREAM_SEEK_SET, nullptr);
        ULONG got = 0;
        s->Read(out.data(), ULONG(out.size()), &got);
        out.resize(got);
    }
    s->Release();
    return out;
}

static std::vector<uint8_t> make_bmp_1x1() {
    std::vector<uint8_t> b(58, 0);
    b[0] = 'B'; b[1] = 'M';
    uint32_t sz = 58, off = 54, hs = 40, img = 4;
    int32_t w = 1, h = 1;
    uint16_t pl = 1, bpp = 24;
    memcpy(&b[2], &sz, 4); memcpy(&b[10], &off, 4); memcpy(&b[14], &hs, 4);
    memcpy(&b[18], &w, 4); memcpy(&b[22], &h, 4); memcpy(&b[26], &pl, 2);
    memcpy(&b[28], &bpp, 2); memcpy(&b[34], &img, 4);
    b[54] = 0x11; b[55] = 0x22; b[56] = 0x33;
    return b;
}

static int count_entries(const std::wstring& dir) {
    int count = 0;
    WIN32_FIND_DATAW fd{};
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        ++count;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return count;
}

static bool ends_with_ci(const std::wstring& s, const wchar_t* suffix) {
    const size_t n = wcslen(suffix);
    return s.size() >= n && !_wcsicmp(s.c_str() + s.size() - n, suffix);
}

// Minimal IDataObject carrying CF_HDROP.
class FakeDataObject : public IDataObject {
public:
    explicit FakeDataObject(std::vector<std::wstring> files) : files_(std::move(files)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id == IID_IUnknown || id == IID_IDataObject) { *out = this; AddRef(); return S_OK; }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = InterlockedDecrement(&refs_);
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* fe, STGMEDIUM* out) override {
        if (!fe || !out) return E_INVALIDARG;
        if (fe->cfFormat == CF_HDROP && (fe->tymed & TYMED_HGLOBAL)) {
            HDROP drop = dropfix::build_hdrop(files_, {0, 0}, FALSE);
            out->tymed = TYMED_HGLOBAL;
            out->hGlobal = static_cast<HGLOBAL>(drop);
            out->pUnkForRelease = nullptr;
            return S_OK;
        }
        return DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return DV_E_FORMATETC; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* fe) override {
        return fe && fe->cfFormat == CF_HDROP && (fe->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr; return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }
private:
    std::vector<std::wstring> files_;
    LONG refs_ = 1;
};

// Models SAI2's exact IDropTarget (0x140165c20-0x140165e2c): caches CF_HDROP STGMEDIUM during
// DragEnter, releases it in DragLeave, and in Drop ignores `d` and opens ONLY the cached STGMEDIUM.
class SaiLikeDropTarget : public IDropTarget {
public:
    int enter_calls = 0;
    int leave_calls = 0;
    int drop_calls = 0;
    bool has_cached = false;
    std::vector<std::wstring> opened_files;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id == IID_IUnknown || id == IID_IDropTarget) { *out = this; AddRef(); return S_OK; }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override { return InterlockedDecrement(&refs_); }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* d, DWORD, POINTL, DWORD* effect) override {
        ++enter_calls;
        if (has_cached) { ReleaseStgMedium(&cached_); has_cached = false; }
        FORMATETC fe{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (d->GetData(&fe, &cached_) == S_OK) {
            has_cached = true;
            if (effect) *effect = DROPEFFECT_COPY;
        } else {
            if (effect) *effect = DROPEFFECT_NONE;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* effect) override {
        if (effect) *effect = has_cached ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        ++leave_calls;
        if (has_cached) { ReleaseStgMedium(&cached_); has_cached = false; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject*, DWORD, POINTL, DWORD* effect) override {
        ++drop_calls;
        opened_files.clear();
        if (has_cached) {
            opened_files = dropfix::hdrop_all_files(static_cast<HDROP>(cached_.hGlobal));
            ReleaseStgMedium(&cached_);
            has_cached = false;
        }
        if (effect) *effect = DROPEFFECT_COPY;
        return S_OK;
    }
private:
    STGMEDIUM cached_{};
    LONG refs_ = 1;
};

int wmain(int argc, wchar_t** argv) {
    const std::wstring scratch = argc > 1 ? argv[1] : L".";
    const std::wstring src_dir = scratch + L"\\src_files";
    const std::wstring tmp_dir = scratch + L"\\drop_tmp";
    CreateDirectoryW(src_dir.c_str(), nullptr);
    CreateDirectoryW(tmp_dir.c_str(), nullptr);
    dropfix::set_temp_dir_for_test(tmp_dir);

    const CLSID clsid_jpg = {0x557cf401, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
    const CLSID clsid_gif = {0x557cf402, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
    const std::vector<uint8_t> jpg_bytes = encode_gdiplus_2x2(clsid_jpg);
    const std::vector<uint8_t> gif_bytes = encode_gdiplus_2x2(clsid_gif);
    const std::vector<uint8_t> bmp_bytes = make_bmp_1x1();
    std::vector<uint8_t> png_bytes;
    uint32_t px[4] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffffffu};
    std::string enc_err;
    yes("encode_png_bytes works", encode_png_bytes(2, 2, px, &png_bytes, &enc_err) && png_bytes.size() > 8 && png_bytes[0] == 0x89 && png_bytes[1] == 'P');
    yes("test fixtures built", jpg_bytes.size() > 3 && jpg_bytes[0] == 0xFF && jpg_bytes[1] == 0xD8 && gif_bytes.size() > 6 && memcmp(gif_bytes.data(), "GIF8", 4) == 0);

    // 1. Normal matching files must be untouched and create zero temp entries.
    const std::wstring real_png = src_dir + L"\\real.png";
    const std::wstring real_jpg = src_dir + L"\\real.jpg";
    const std::wstring real_bmp = src_dir + L"\\real.bmp";
    const std::wstring fake_sai = src_dir + L"\\canvas.sai2";
    write_all(real_png, png_bytes);
    write_all(real_jpg, jpg_bytes);
    write_all(real_bmp, bmp_bytes);
    write_all(fake_sai, {1, 2, 3, 4});
    std::vector<std::wstring> out;
    const std::vector<std::wstring> normals = {real_png, real_jpg, real_bmp, fake_sai, src_dir + L"\\missing.png"};
    yes("normal matching files untouched", !dropfix::prepare_sai_drop_files(normals, &out) && out == normals);
    yes("zero temp files created for normal drops", count_entries(tmp_dir) == 0);

    // 2. QQ NT bug: JPEG saved with .png extension -> lossless copy to .jpg with original stem.
    const std::wstring qq_fake_png = src_dir + L"\\qq_chat_photo.png";
    write_all(qq_fake_png, jpg_bytes);
    yes("QQ fake-.png detected and fixed", dropfix::prepare_sai_drop_files({qq_fake_png}, &out) && out.size() == 1 && out[0] != qq_fake_png);
    yes("QQ fake-.png output ends with qq_chat_photo.jpg", ends_with_ci(out[0], L"\\qq_chat_photo.jpg"));
    yes("QQ fake-.png copy is byte-identical", read_all(out[0]) == jpg_bytes);

    // 3. PNG saved as .jpg -> lossless copy to .png.
    const std::wstring fake_jpg = src_dir + L"\\alpha.jpg";
    write_all(fake_jpg, png_bytes);
    yes("PNG-as-.jpg fixed to .png", dropfix::prepare_sai_drop_files({fake_jpg}, &out) && ends_with_ci(out[0], L"\\alpha.png") && read_all(out[0]) == png_bytes);

    // 4. BMP saved as .png -> lossless copy to .bmp.
    const std::wstring fake_bmp = src_dir + L"\\bitmap.png";
    write_all(fake_bmp, bmp_bytes);
    yes("BMP-as-.png fixed to .bmp", dropfix::prepare_sai_drop_files({fake_bmp}, &out) && ends_with_ci(out[0], L"\\bitmap.bmp") && read_all(out[0]) == bmp_bytes);

    // 5. JPEG saved as .jfif (unsupported by SAI2) -> lossless copy to .jpg.
    const std::wstring jfif_file = src_dir + L"\\browser_pic.jfif";
    write_all(jfif_file, jpg_bytes);
    yes(".jfif fixed to .jpg", dropfix::prepare_sai_drop_files({jfif_file}, &out) && ends_with_ci(out[0], L"\\browser_pic.jpg") && read_all(out[0]) == jpg_bytes);

    // 6. GIF saved as .png -> decoded and converted to real PNG.
    const std::wstring gif_as_png = src_dir + L"\\sticker.png";
    write_all(gif_as_png, gif_bytes);
    const bool gif_fixed = dropfix::prepare_sai_drop_files({gif_as_png}, &out);
    const auto gif_out_bytes = gif_fixed ? read_all(out[0]) : std::vector<uint8_t>{};
    std::string dec_err;
    auto gif_decoded = gif_fixed ? load_image(out[0], &dec_err) : nullptr;
    yes("GIF-as-.png converted to valid PNG", gif_fixed && ends_with_ci(out[0], L"\\sticker.png") && out[0] != gif_as_png &&
        gif_out_bytes.size() > 8 && gif_out_bytes[0] == 0x89 && gif_out_bytes[1] == 'P' && gif_decoded && gif_decoded->w == 2 && gif_decoded->h == 2);

    // 7. Write-shared locked fake-.png (like QQ holding handle) still works.
    const std::wstring locked_fake = src_dir + L"\\qq_locked.png";
    write_all(locked_fake, jpg_bytes);
    HANDLE lock_h = CreateFileW(locked_fake.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    yes("locked fake-.png handle opened", lock_h != INVALID_HANDLE_VALUE);
    yes("write-shared locked fake-.png still fixed", dropfix::prepare_sai_drop_files({locked_fake}, &out) && ends_with_ci(out[0], L"\\qq_locked.jpg") && read_all(out[0]) == jpg_bytes);
    if (lock_h != INVALID_HANDLE_VALUE) CloseHandle(lock_h);

    // 8. Mixed drop list preserves order and untouched items.
    const std::vector<std::wstring> mixed = {fake_sai, real_png, qq_fake_png};
    yes("mixed list rewrites only mismatched entry", dropfix::prepare_sai_drop_files(mixed, &out) &&
        out.size() == 3 && out[0] == fake_sai && out[1] == real_png && ends_with_ci(out[2], L"\\qq_chat_photo.jpg"));

    // 9. WM_DROPFILES HDROP rewrite preserves pt/fNC and skips normal drops.
    HDROP normal_drop = dropfix::build_hdrop({real_png, fake_sai}, {10, 20}, FALSE);
    yes("rewrite_hdrop_for_sai returns nullptr on normal drop", dropfix::rewrite_hdrop_for_sai(normal_drop) == nullptr);
    DragFinish(normal_drop);

    HDROP mixed_drop = dropfix::build_hdrop(mixed, {123, 456}, TRUE);
    HDROP rewritten = dropfix::rewrite_hdrop_for_sai(mixed_drop);
    yes("rewrite_hdrop_for_sai rewrites mixed drop", rewritten != nullptr);
    if (rewritten) {
        const auto got_files = dropfix::hdrop_all_files(rewritten);
        POINT pt{};
        BOOL nc = FALSE;
        if (const auto* df = static_cast<const DROPFILES*>(GlobalLock(rewritten))) {
            pt = df->pt; nc = df->fNC; GlobalUnlock(rewritten);
        }
        yes("rewritten HDROP preserves pt, fNC, and fixed paths", pt.x == 123 && pt.y == 456 && nc == TRUE &&
            got_files.size() == 3 && got_files[0] == fake_sai && got_files[1] == real_png && ends_with_ci(got_files[2], L"\\qq_chat_photo.jpg"));
        DragFinish(rewritten);
    }
    DragFinish(mixed_drop);

    // 10. OLE forward_sai_drop against 1:1 SAI2-modeled IDropTarget (caches STGMEDIUM in DragEnter).
    {
        SaiLikeDropTarget sai_target;
        auto* normal_data = new FakeDataObject({real_png});
        DWORD eff = DROPEFFECT_COPY | DROPEFFECT_LINK;
        sai_target.DragEnter(normal_data, 0, {100, 100}, &eff);
        eff = DROPEFFECT_COPY | DROPEFFECT_LINK;
        const HRESULT hr = dropfix::forward_sai_drop(&sai_target, normal_data, 0, {100, 100}, &eff, DROPEFFECT_COPY);
        normal_data->Release();
        yes("OLE normal drop goes straight through without extra DragLeave/DragEnter",
            hr == S_OK && sai_target.enter_calls == 1 && sai_target.leave_calls == 0 && sai_target.drop_calls == 1 &&
            !sai_target.has_cached && sai_target.opened_files.size() == 1 && sai_target.opened_files[0] == real_png);
    }
    {
        SaiLikeDropTarget sai_target;
        auto* qq_data = new FakeDataObject({qq_fake_png});
        DWORD eff = DROPEFFECT_COPY | DROPEFFECT_LINK;
        sai_target.DragEnter(qq_data, 0, {100, 100}, &eff);
        eff = DROPEFFECT_COPY | DROPEFFECT_LINK;
        const HRESULT hr = dropfix::forward_sai_drop(&sai_target, qq_data, 0, {100, 100}, &eff, DROPEFFECT_COPY | DROPEFFECT_LINK);
        qq_data->Release();
        yes("OLE QQ fake-.png drop refreshes SAI2 cached STGMEDIUM and delivers .jpg",
            hr == S_OK && sai_target.enter_calls == 2 && sai_target.leave_calls == 1 && sai_target.drop_calls == 1 &&
            !sai_target.has_cached && sai_target.opened_files.size() == 1 &&
            ends_with_ci(sai_target.opened_files[0], L"\\qq_chat_photo.jpg") &&
            read_all(sai_target.opened_files[0]) == jpg_bytes);
    }

    // 11. Stale temp subdir pruning.
    const std::wstring stale_sub = tmp_dir + L"\\0000000000000001";
    CreateDirectoryW(stale_sub.c_str(), nullptr);
    const std::wstring stale_file = stale_sub + L"\\old.jpg";
    write_all(stale_file, jpg_bytes);
    HANDLE dh = CreateFileW(stale_sub.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (dh != INVALID_HANDLE_VALUE) {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER u{};
        u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
        u.QuadPart -= 48ULL * 3600ULL * 10000000ULL;
        ft.dwLowDateTime = u.LowPart; ft.dwHighDateTime = u.HighPart;
        SetFileTime(dh, nullptr, nullptr, &ft);
        CloseHandle(dh);
    }
    const std::wstring trigger_fake = src_dir + L"\\trigger_prune.png";
    write_all(trigger_fake, jpg_bytes);
    yes("prune trigger drop succeeds", dropfix::prepare_sai_drop_files({trigger_fake}, &out));
    yes("stale temp subdir pruned automatically", GetFileAttributesW(stale_sub.c_str()) == INVALID_FILE_ATTRIBUTES);

    // 12. Optional read-only verification on a real external sample if REFBOARD_TEST_REAL_QQ_PNG is set.
    wchar_t sample_env[1024]{};
    const DWORD sample_len = GetEnvironmentVariableW(L"REFBOARD_TEST_REAL_QQ_PNG", sample_env, 1024);
    if (sample_len > 0 && sample_len < 1024 && GetFileAttributesW(sample_env) != INVALID_FILE_ATTRIBUTES) {
        const std::wstring sample_path(sample_env, sample_len);
        const bool ok = dropfix::prepare_sai_drop_files({sample_path}, &out);
        yes("external real fake-.png sample fixed to byte-identical .jpg",
            ok && out.size() == 1 && ends_with_ci(out[0], L".jpg") && read_all(out[0]) == read_all(sample_path));
    }

    printf("RESULT failed=%d\n", failed);
    return failed ? 1 : 0;
}
