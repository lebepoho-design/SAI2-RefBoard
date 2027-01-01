// Image decoding/encoding via GDI+ with WIC fallback (PNG, JPEG/CMYK, WebP, BMP, GIF, TIFF).
// Kept in its own file: gdiplus.h relies on the min/max macros from windows.h.
#include <windows.h>
#include <algorithm>
#include <new>
#include <objidl.h>
#include <wincodec.h>
#include <shlwapi.h>
#include <gdiplus.h>
#include "board.h"
#include "image_budget.h"

namespace {

template <class T> struct ComPtr {
    T* p = nullptr;
    ~ComPtr() { if (p) p->Release(); }
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    T** put() { if (p) { p->Release(); p = nullptr; } return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

struct CoInitScope {
    bool initialized = false;
    CoInitScope() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized = SUCCEEDED(hr);
    }
    ~CoInitScope() { if (initialized) CoUninitialize(); }
};

// Avoid requiring -lwindowscodecs across all unit tests by defining the 3 WIC GUIDs inline.
const GUID WIC_CLSID_FACTORY = {0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
const GUID WIC_IID_FACTORY = {0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
const GUID WIC_FMT_32BGRA = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f}};

}  // namespace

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
    for (const wchar_t* e : {L".png", L".jpg", L".jpeg", L".jpe", L".jfif", L".webp", L".bmp", L".gif", L".tif", L".tiff"})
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

// Reserve pixel budget, allocate full-resolution DIB, and finalize levels after pixel fill.
static std::unique_ptr<RefImage> allocate_ref(int w, int h, const std::shared_ptr<image_memory::Lease>& memory,
                                              uint64_t encoded_cost, uint32_t** px_out, std::string* error, bool* fatal) {
    if (w <= 0 || h <= 0 || w > 30000 || h > 30000 || uint64_t(w) * h * 4 > UINT_MAX) {
        *error = "unsupported image size";
        *fatal = true;
        return nullptr;
    }
    if (!memory->resize(uint64_t(w) * h * 16 + encoded_cost)) {
        *error = "image memory budget exceeded";
        *fatal = true;
        return nullptr;
    }
    auto ref = std::make_unique<RefImage>();
    ref->memory = memory;
    ref->w = w;
    ref->h = h;
    uint32_t* px = make_dib(*ref, error);
    if (!px) {
        *fatal = true;
        return nullptr;
    }
    *px_out = px;
    return ref;
}

static bool finalize_ref(RefImage& ref, uint32_t* px, std::string* error, bool* fatal) {
    flatten_if_transparent(ref, px);
    if (!build_levels(ref)) {
        *error = "out of memory";
        *fatal = true;
        return false;
    }
    return true;
}

// Fallback decoder using Windows Imaging Component (handles CMYK/YCCK JPEGs, large progressive JPEGs, WebP).
static std::unique_ptr<RefImage> decode_with_wic(const refcore::SharedBytes& bytes,
                                                 const std::shared_ptr<image_memory::Lease>& memory,
                                                 uint64_t encoded_cost, std::string* error) {
    CoInitScope com;
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(WIC_CLSID_FACTORY, nullptr, CLSCTX_INPROC_SERVER, WIC_IID_FACTORY,
                                  reinterpret_cast<void**>(factory.put()));
    ComPtr<IWICStream> stream;
    if (SUCCEEDED(hr)) hr = factory->CreateStream(stream.put());
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(const_cast<BYTE*>(bytes->data()), DWORD(bytes->size()));
    ComPtr<IWICBitmapDecoder> decoder;
    if (SUCCEEDED(hr)) hr = factory->CreateDecoderFromStream(stream.p, nullptr, WICDecodeMetadataCacheOnDemand, decoder.put());
    ComPtr<IWICBitmapFrameDecode> frame;
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, frame.put());
    UINT uw = 0, uh = 0;
    if (SUCCEEDED(hr)) hr = frame->GetSize(&uw, &uh);
    if (FAILED(hr)) {
        *error = hr == E_OUTOFMEMORY ? "out of memory" : "cannot decode image";
        return nullptr;
    }
    uint32_t* px = nullptr;
    bool fatal = false;
    auto ref = allocate_ref(int(uw), int(uh), memory, encoded_cost, &px, error, &fatal);
    if (!ref) return nullptr;
    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(converter.put());
    if (SUCCEEDED(hr))
        hr = converter->Initialize(frame.p, WIC_FMT_32BGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr))
        hr = converter->CopyPixels(nullptr, UINT(ref->w) * 4, UINT(size_t(ref->w) * ref->h * 4), reinterpret_cast<BYTE*>(px));
    if (FAILED(hr)) {
        *error = hr == E_OUTOFMEMORY ? "out of memory" : "cannot decode image";
        return nullptr;
    }
    if (!finalize_ref(*ref, px, error, &fatal)) return nullptr;
    return ref;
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
    bool try_wic = false;
    {
        Gdiplus::Bitmap bmp(stream);
        const int w = int(bmp.GetWidth()), h = int(bmp.GetHeight());
        if (bmp.GetLastStatus() != Gdiplus::Ok) {
            *error = gdiplus_error(bmp.GetLastStatus(), "cannot decode image");
            try_wic = true;
        } else {
            uint32_t* px = nullptr;
            bool fatal = false;
            ref = allocate_ref(w, h, memory, encoded_cost, &px, error, &fatal);
            if (ref) {
                Gdiplus::Rect rect(0, 0, w, h);
                // Decode straight into the DIB: no intermediate copy of a possibly huge image.
                Gdiplus::BitmapData data{};
                data.Width = w; data.Height = h; data.Stride = w * 4;
                data.PixelFormat = PixelFormat32bppARGB; data.Scan0 = px;
                if (const Gdiplus::Status status = bmp.LockBits(&rect, Gdiplus::ImageLockModeRead | Gdiplus::ImageLockModeUserInputBuf, PixelFormat32bppARGB, &data); status != Gdiplus::Ok) {
                    *error = gdiplus_error(status, "cannot read pixels");
                    ref.reset();
                    try_wic = true;
                } else {
                    bmp.UnlockBits(&data);
                    if (!finalize_ref(*ref, px, error, &fatal)) ref.reset();
                }
            }
        }
    }
    if (!ref && try_wic) {
        std::string wic_err;
        ref = decode_with_wic(bytes, memory, encoded_cost, &wic_err);
        if (!ref && !wic_err.empty()) *error = wic_err;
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
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) { *error = "cannot open file"; return nullptr; }
    LARGE_INTEGER size{};
    std::vector<uint8_t> bytes;
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (1ll << 30);
    if (ok) {
        bytes.resize(size_t(size.QuadPart));
        size_t total = 0;
        while (total < bytes.size()) {
            const DWORD chunk = DWORD((std::min)(bytes.size() - total, size_t(16u << 20)));
            DWORD got = 0;
            if (!ReadFile(f, bytes.data() + total, chunk, &got, nullptr) || !got) { ok = false; break; }
            total += got;
        }
    }
    CloseHandle(f);
    if (!ok) { *error = "cannot read file"; return nullptr; }
    return decode_image(std::move(bytes), PathFindFileNameW(path.c_str()), error);
}

bool encode_png_bytes(int w, int h, const uint32_t* argb, std::vector<uint8_t>* out, std::string* error) {
    try {
    if (!out || !argb) { if (error) *error = "invalid argument"; return false; }
    out->clear();
    if (!gdiplus_ready()) { if (error) *error = "GDI+ unavailable"; return false; }
    if (w <= 0 || h <= 0 || w > 30000 || h > 30000) { if (error) *error = "unsupported image size"; return false; }
    image_memory::Lease encoding;
    if (!encoding.resize(uint64_t(w) * h * 16 + 65536)) { if (error) *error = "image memory budget exceeded"; return false; }
    // PNG encoder: {557CF406-1A04-11D3-9A73-0000F81EF32E}
    const CLSID png = {0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
    Gdiplus::Bitmap bmp(w, h, w * 4, PixelFormat32bppARGB, reinterpret_cast<BYTE*>(const_cast<uint32_t*>(argb)));
    IStream* stream = nullptr;
    if (CreateStreamOnHGlobal(nullptr, TRUE, &stream) != S_OK) { if (error) *error = "out of memory"; return false; }
    struct Release { IStream* s; ~Release() { s->Release(); } } release{stream};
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
    if (bytes.empty()) { if (error) *error = "cannot encode PNG"; return false; }
    *out = std::move(bytes);
    return true;
    } catch (const std::bad_alloc&) { if (error) *error = "out of memory"; return false; }
}

std::unique_ptr<RefImage> image_from_pixels(int w, int h, const uint32_t* argb, std::string* error) {
    std::vector<uint8_t> bytes;
    if (!encode_png_bytes(w, h, argb, &bytes, error)) return nullptr;
    return decode_image(std::move(bytes), L"pasted.png", error);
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
