// Image decoding/encoding via GDI+ (PNG, JPEG, BMP, GIF, TIFF). Kept in its own file: gdiplus.h
// relies on the min/max macros from windows.h.
#include <windows.h>
#include <new>
#include <objidl.h>
#include <shlwapi.h>
#include <gdiplus.h>
#include "board.h"
#include "image_budget.h"

static bool gdiplus_ready() {
    static ULONG_PTR token = 0;
    static bool ok = [] {
        Gdiplus::GdiplusStartupInput in;
        return Gdiplus::GdiplusStartup(&token, &in, nullptr) == Gdiplus::Ok;
    }();
    return ok;
}

bool is_image_file(const std::wstring& path) {
    const wchar_t* ext = PathFindExtensionW(path.c_str());
    for (const wchar_t* e : {L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".tif", L".tiff", L".jfif"})
        if (!_wcsicmp(ext, e)) return true;
    return false;
}

// GDI+ failures that may say nothing about the image itself. refsfile.cpp looks for "memory".
static const char* gdiplus_error(Gdiplus::Status status, const char* otherwise) {
    return status == Gdiplus::OutOfMemory || status == Gdiplus::InsufficientBuffer || status == Gdiplus::Win32Error ? "out of memory" : otherwise;
}

// The ref's full-size level, which the decoder then fills directly.
static uint32_t* make_dib(RefImage& ref, std::string* error) {
    Level l;
    l.bits.reset(new (std::nothrow) uint32_t[size_t(ref.w) * ref.h]);
    if (!l.bits) { *error = "out of memory"; return nullptr; }
    l.w = ref.w;
    l.h = ref.h;
    ref.levels.push_back(std::move(l));
    return ref.levels.back().bits.get();
}

// Decoded pixels are in the DIB. If any are not fully opaque, keep the originals for picking and
// flatten the DIB on white for drawing.
static void flatten_if_transparent(RefImage& ref, uint32_t* px) {
    const size_t n = size_t(ref.w) * ref.h;
    size_t i = 0;
    while (i < n && (px[i] >> 24) == 255) ++i;
    if (i == n) return;
    ref.argb.assign(px, px + n);
    for (; i < n; ++i) {
        const uint32_t c = px[i], a = c >> 24;
        auto ch = [&](int s) { return (((c >> s) & 255) * a + 255 * (255 - a)) / 255; };
        px[i] = 0xff000000u | (ch(16) << 16) | (ch(8) << 8) | ch(0);
    }
}

std::unique_ptr<RefImage> decode_image(refcore::SharedBytes bytes, const std::wstring& name, std::string* error) {
    try {
    if (!gdiplus_ready()) { *error = "GDI+ unavailable"; return nullptr; }
    auto memory=std::make_shared<image_memory::Lease>();
    const uint64_t encoded_cost=uint64_t(bytes->size())*3+65536;
    if(bytes->size()>UINT_MAX||!memory->resize(encoded_cost)){*error="image memory budget exceeded";return nullptr;}
    IStream* stream = SHCreateMemStream(bytes->data(), UINT(bytes->size()));
    if (!stream) { *error = "out of memory"; return nullptr; }
    struct Release{IStream* s;~Release(){s->Release();}} release{stream};
    std::unique_ptr<RefImage> ref;
    {
        Gdiplus::Bitmap bmp(stream);
        const int w = int(bmp.GetWidth()), h = int(bmp.GetHeight());
        if (bmp.GetLastStatus() != Gdiplus::Ok) *error = gdiplus_error(bmp.GetLastStatus(), "cannot decode image");
        else if (w <= 0 || h <= 0 || w > 30000 || h > 30000) *error = "unsupported image size";
        else if(!memory->resize(uint64_t(w)*h*16+encoded_cost)){*error="image memory budget exceeded";}
        else {
            ref = std::make_unique<RefImage>();
            ref->memory=memory;
            ref->w = w; ref->h = h;
            uint32_t* px = make_dib(*ref, error);
            Gdiplus::Rect rect(0, 0, w, h);
            // Decode straight into the DIB: no intermediate copy of a possibly huge image.
            Gdiplus::BitmapData data{};
            data.Width = w; data.Height = h; data.Stride = w * 4;
            data.PixelFormat = PixelFormat32bppARGB; data.Scan0 = px;
            if (!px) {
                ref.reset();
            } else if (const Gdiplus::Status status = bmp.LockBits(&rect, Gdiplus::ImageLockModeRead | Gdiplus::ImageLockModeUserInputBuf, PixelFormat32bppARGB, &data); status != Gdiplus::Ok) {
                *error = gdiplus_error(status, "cannot read pixels");
                ref.reset();
            } else {
                bmp.UnlockBits(&data);
                flatten_if_transparent(*ref, px);
                if (!build_levels(*ref)) { *error = "out of memory"; ref.reset(); }
            }
        }
    }
    if (!ref) return nullptr;
    ref->name = name;
    ref->encoded = std::move(bytes);
    uint64_t resident=ref->encoded->size()+uint64_t(ref->argb.size())*4+65536;
    for(const auto& l:ref->levels)if(l.bits)resident+=uint64_t(l.w)*l.h*4;
    memory->resize(resident); // releases the codec/stream working-set margin
    return ref;
    }catch(const std::bad_alloc&){*error="out of memory";return nullptr;}
}

std::unique_ptr<RefImage> decode_image(std::vector<uint8_t> bytes, const std::wstring& name, std::string* error) {
    return decode_image(std::make_shared<const std::vector<uint8_t>>(std::move(bytes)), name, error);
}

std::unique_ptr<RefImage> load_image(const std::wstring& path, std::string* error) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { *error = "cannot open file"; return nullptr; }
    LARGE_INTEGER size{};
    std::vector<uint8_t> bytes;
    DWORD got = 0;
    const bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (1ll << 30) &&
                    (bytes.resize(size_t(size.QuadPart)), ReadFile(f, bytes.data(), DWORD(bytes.size()), &got, nullptr)) && got == bytes.size();
    CloseHandle(f);
    if (!ok) { *error = "cannot read file"; return nullptr; }
    return decode_image(std::move(bytes), PathFindFileNameW(path.c_str()), error);
}

std::unique_ptr<RefImage> image_from_pixels(int w, int h, const uint32_t* argb, std::string* error) {
    try {
    if (!gdiplus_ready()) { *error = "GDI+ unavailable"; return nullptr; }
    if(w<=0||h<=0||w>30000||h>30000){*error="unsupported image size";return nullptr;}
    image_memory::Lease encoding;
    if(!encoding.resize(uint64_t(w)*h*16+65536)){*error="image memory budget exceeded";return nullptr;}
    // PNG encoder: {557CF406-1A04-11D3-9A73-0000F81EF32E}
    const CLSID png = {0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
    Gdiplus::Bitmap bmp(w, h, w * 4, PixelFormat32bppARGB, reinterpret_cast<BYTE*>(const_cast<uint32_t*>(argb)));
    IStream* stream = nullptr;
    if (CreateStreamOnHGlobal(nullptr, TRUE, &stream) != S_OK) { *error = "out of memory"; return nullptr; }
    struct Release{IStream* s;~Release(){s->Release();}} release{stream};
    std::vector<uint8_t> bytes;
    if (bmp.Save(stream, &png, nullptr) == Gdiplus::Ok) {
        STATSTG st{};
        stream->Stat(&st, STATFLAG_NONAME);
        bytes.resize(size_t(st.cbSize.QuadPart));
        LARGE_INTEGER zero{};
        stream->Seek(zero, STREAM_SEEK_SET, nullptr);
        ULONG got = 0;
        stream->Read(bytes.data(), ULONG(bytes.size()), &got);
        bytes.resize(got);
    }
    if (bytes.empty()) { *error = "cannot encode PNG"; return nullptr; }
    encoding.resize(0);
    return decode_image(std::move(bytes), L"pasted.png", error);
    }catch(const std::bad_alloc&){*error="out of memory";return nullptr;}
}

bool ref_pixels(const RefImage& r, std::vector<uint32_t>* out) {
    if (!r.argb.empty()) { *out = r.argb; return true; }
    if (!r.levels.empty() && r.levels[0].bits) {
        out->assign(r.levels[0].bits.get(), r.levels[0].bits.get() + size_t(r.w) * r.h);
        for (uint32_t& c : *out) c |= 0xff000000u;
        return true;
    }
    if (!r.encoded) return false;
    std::string err;
    auto full = decode_image(r.encoded, r.name, &err);  // the fine level was dropped to save memory
    if (!full || full->levels.empty() || !full->levels[0].bits) return false;
    return ref_pixels(*full, out);
}
