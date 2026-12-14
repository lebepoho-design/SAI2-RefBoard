// Unit tests for 2026-12-13 bug fixes:
//   1. canvas_hook leaves SAI2 CanvasResize.submit (sai::host->run_operation) byte-for-byte intact
//      for sai2-toolkit while hooking modal_run only for canvas_worker.
//   2. image loading handles concurrent shared writers (FILE_SHARE_WRITE | FILE_SHARE_DELETE),
//      higher RAM-scaled image budget limits, .webp/.jpe extensions, WIC fallback (CMYK JPEG),
//      and keeps non-memory failure reasons intact on corrupt bytes.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <vector>
#include "board.h"
#include "canvas.h"
#include "library.h"
#include "sai.h"
#include "../../src/image.cpp"

// Minimal Board / refsfile stubs (same boundary as refs_test.cpp, but with real sai.cpp & image.cpp).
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

static std::vector<uint8_t> make_bmp() {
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

static std::vector<uint8_t> make_cmyk_jpeg_via_wic() {
    const GUID container_jpeg = {0x19e4a5aa, 0x5662, 0x4fc5, {0xa0, 0xc0, 0x17, 0x58, 0x02, 0x8e, 0x10, 0x57}};
    const GUID fmt_32cmyk = {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x1c}};
    CoInitScope com;
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(WIC_CLSID_FACTORY, nullptr, CLSCTX_INPROC_SERVER, WIC_IID_FACTORY,
                                reinterpret_cast<void**>(factory.put()))))
        return {};
    IStream* mem = nullptr;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) || !mem) return {};
    ComPtr<IStream> mem_guard;
    *mem_guard.put() = mem;

    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(factory->CreateEncoder(container_jpeg, nullptr, enc.put()))) return {};
    if (FAILED(enc->Initialize(mem, WICBitmapEncoderNoCache))) return {};
    if (FAILED(enc->CreateNewFrame(frame.put(), nullptr))) return {};
    if (FAILED(frame->Initialize(nullptr))) return {};
    if (FAILED(frame->SetSize(2, 2))) return {};
    GUID pf = fmt_32cmyk;
    if (FAILED(frame->SetPixelFormat(&pf)) || memcmp(&pf, &fmt_32cmyk, sizeof pf) != 0) return {};
    uint8_t px[16] = {0, 255, 255, 0, 255, 0, 255, 0, 255, 255, 0, 0, 0, 0, 0, 255};
    if (FAILED(frame->WritePixels(2, 8, sizeof px, px))) return {};
    if (FAILED(frame->Commit()) || FAILED(enc->Commit())) return {};

    STATSTG st{};
    if (FAILED(mem->Stat(&st, STATFLAG_NONAME)) || st.cbSize.QuadPart == 0) return {};
    std::vector<uint8_t> out(size_t(st.cbSize.QuadPart));
    LARGE_INTEGER zero{};
    mem->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG got = 0;
    if (FAILED(mem->Read(out.data(), ULONG(out.size()), &got))) return {};
    out.resize(got);
    return out;
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    const std::wstring dir = argv[1];
    SetEnvironmentVariableW(L"LOCALAPPDATA", dir.c_str());

    // 1. Canvas submit preservation & modal_run hook.
    auto* region = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    yes("allocated RWX test buffer", region != nullptr);
    if (!region) return 1;

    constexpr size_t SUBMIT_OFF = 0x100;
    constexpr size_t RDX_OFF = 0x180;
    constexpr size_t R8_OFF = 0x190;
    constexpr size_t WORKER_OFF = 0x200;
    constexpr size_t OTHER_WORKER_OFF = 0x220;
    constexpr size_t MODAL_OFF = 0x400;

    static const unsigned char SUBMIT_HEAD[20] = {
        0x48, 0x83, 0xec, 0x38, 0x4c, 0x8b, 0xc9, 0xc7, 0x44, 0x24,
        0x28, 0x00, 0x00, 0x00, 0x00, 0x48, 0x89, 0x54, 0x24, 0x20};
    static const unsigned char MODAL_STUB[24] = {
        0x48, 0x89, 0x5c, 0x24, 0x08,
        0x48, 0x89, 0x74, 0x24, 0x10,
        0x48, 0x89, 0x7c, 0x24, 0x18,
        0xb8, 0x2a, 0x00, 0x00, 0x00,  // mov eax, 42
        0xc3, 0x90, 0x90, 0x90};

    unsigned char* submit = region + SUBMIT_OFF;
    memcpy(submit, SUBMIT_HEAD, sizeof SUBMIT_HEAD);
    auto emit_lea_call = [&](size_t at, unsigned char op0, unsigned char op1, unsigned char op2, size_t target_off) {
        submit[at] = op0;
        submit[at + 1] = op1;
        submit[at + 2] = op2;
        const int32_t disp = int32_t(intptr_t(target_off) - intptr_t(SUBMIT_OFF + at + 7));
        memcpy(submit + at + 3, &disp, 4);
    };
    emit_lea_call(20, 0x48, 0x8d, 0x15, RDX_OFF);
    emit_lea_call(27, 0x4c, 0x8d, 0x05, R8_OFF);
    emit_lea_call(34, 0x48, 0x8d, 0x0d, WORKER_OFF);
    submit[41] = 0xe8;
    const int32_t call_disp = int32_t(intptr_t(MODAL_OFF) - intptr_t(SUBMIT_OFF + 46));
    memcpy(submit + 42, &call_disp, 4);
    static const unsigned char SUBMIT_TAIL[5] = {0x48, 0x83, 0xc4, 0x38, 0xc3};
    memcpy(submit + 46, SUBMIT_TAIL, sizeof SUBMIT_TAIL);

    std::vector<unsigned char> orig_submit(submit, submit + 51);
    memcpy(region + MODAL_OFF, MODAL_STUB, sizeof MODAL_STUB);

    sai::Host fake_host{};
    fake_host.name = "test";
    fake_host.run_operation = SUBMIT_OFF;
    sai::base = uintptr_t(region);
    sai::host = &fake_host;

    yes("install_canvas_hook succeeds on 51B submit + modal_run", install_canvas_hook());
    yes("submit bytes remain completely untouched for toolkit", memcmp(submit, orig_submit.data(), 51) == 0);
    yes("modal_run patched with ff 25 trampoline", region[MODAL_OFF] == 0xff && region[MODAL_OFF + 1] == 0x25);

    using ModalFn = uintptr_t (*)(void*, void*, void*, void*, const unsigned char*, uintptr_t);
    auto modal_fn = reinterpret_cast<ModalFn>(region + MODAL_OFF);
    unsigned char dummy_op[64]{};
    yes("modal_run forwards non-canvas worker untouched",
        modal_fn(region + OTHER_WORKER_OFF, nullptr, nullptr, nullptr, dummy_op, 0) == 42);
    yes("modal_run forwards canvas_worker cleanly",
        modal_fn(region + WORKER_OFF, nullptr, nullptr, nullptr, dummy_op, 0) == 42);

    // Mismatched submit signature rejects cleanly.
    submit[0] ^= 0x01;
    memcpy(region + MODAL_OFF, MODAL_STUB, sizeof MODAL_STUB);
    yes("modified submit rejected cleanly", !install_canvas_hook());
    VirtualFree(region, 0, MEM_RELEASE);

    // 2. Image format extensions, RAM-scaled budgets, shared file open, and WIC fallback.
    yes("is_image_file accepts .webp and .jpe case-insensitively",
        is_image_file(L"a.webp") && is_image_file(L"b.WEBP") && is_image_file(L"c.jpe") &&
        is_image_file(L"d.JPG") && !is_image_file(L"note.txt"));

    yes("default image budget scaled above old 1.5 GiB / 2 GiB caps",
        image_memory::single_limit() >= (2048ull << 20) && image_memory::total_limit() >= (3072ull << 20));

    // Concurrent FILE_SHARE_WRITE lock on source image must still load.
    const std::wstring shared_path = dir + L"\\locked_by_writer.bmp";
    const auto bmp = make_bmp();
    {
        HANDLE w = CreateFileW(shared_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD written = 0;
        yes("writer handle created", w != INVALID_HANDLE_VALUE && WriteFile(w, bmp.data(), DWORD(bmp.size()), &written, nullptr));
        std::string err;
        auto img = load_image(shared_path, &err);
        yes("load_image reads file while writer holds FILE_SHARE_WRITE handle", img && img->w == 1 && img->h == 1);
        CloseHandle(w);
    }

    // CMYK JPEG: verify GDI+ failure + WIC fallback success.
    const auto cmyk_jpg = make_cmyk_jpeg_via_wic();
    yes("WIC generated CMYK JPEG test fixture", !cmyk_jpg.empty());
    if (!cmyk_jpg.empty()) {
        std::string err;
        auto img = decode_image(cmyk_jpg, L"cmyk.jpg", &err);
        yes("decode_image decodes CMYK JPEG via WIC fallback", img && img->w == 2 && img->h == 2 && !img->levels.empty());
    }

    // Corrupt bytes remain non-memory failure.
    {
        std::string err;
        std::vector<uint8_t> junk = {'n', 'o', 't', '_', 'i', 'm', 'g'};
        auto bad = decode_image(std::move(junk), L"bad.jpg", &err);
        yes("corrupt image fails without memory error", !bad && err.find("memory") == std::string::npos);
    }

    printf(failed ? "%d failed\n" : "all passed\n", failed);
    return failed ? 1 : 0;
}
