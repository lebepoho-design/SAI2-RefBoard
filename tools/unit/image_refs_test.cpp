// Resource failures through the real image.cpp and refsfile.cpp: valid images, real GDI+ decoding,
// only build_levels (refmem.cpp) failing the way an allocation does.
//   zig c++ -std=c++17 -target x86_64-windows-gnu -O1 -w -DREFBOARD_TEST -Isrc tools\unit\image_refs_test.cpp
//       src\refsfile.cpp src\refgeom.cpp src\canvas.cpp src\preferences.cpp -o build\image_refs_test.exe -municode -luser32 -lgdi32 -lgdiplus -lole32 -lshlwapi
//   build\image_refs_test.exe <empty scratch folder>
#define decode_image fixture_decode_image
#define wmain original_refs_wmain
#include "refs_test.cpp"
#undef wmain
#undef decode_image
#include "../../src/image.cpp"

static bool fail_levels = false;
bool build_levels(RefImage&) { return !fail_levels; }

static Bytes bmp_bytes() {
    Bytes b(58, 0);
    b[0] = 'B'; b[1] = 'M'; poke<uint32_t>(b, 2, 58); poke<uint32_t>(b, 10, 54);
    poke<uint32_t>(b, 14, 40); poke<int32_t>(b, 18, 1); poke<int32_t>(b, 22, 1);
    poke<uint16_t>(b, 26, 1); poke<uint16_t>(b, 28, 24); poke<uint32_t>(b, 34, 4);
    b[54] = 0x33; b[55] = 0x22; b[56] = 0x11;
    return b;
}

static std::wstring sidecar_with(const wchar_t* name, const Bytes* encoded) {
    const std::wstring a = fresh(name);
    std::string err;
    std::vector<std::unique_ptr<RefImage>> one;
    one.push_back(decode_image(bmp_bytes(), L"valid.bmp", &err));
    if (encoded) one[0]->encoded = std::make_shared<const std::vector<uint8_t>>(*encoded);
    DocRefs::StoredFile st;
    yes("sidecar written", test_write(a + L".refs", one, 1600, 1000, &st));
    return a;
}

#ifndef REFBOARD_IMAGE_FIXTURE_ONLY
int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    dir = argv[1];
    SetEnvironmentVariableW(L"LOCALAPPDATA", dir.c_str());
    std::string err;
    auto image = decode_image(bmp_bytes(), L"valid.bmp", &err);
    yes("real GDI+ decodes the valid BMP", image && image->w == 1 && image->h == 1 && image->encoded);
    if (!image) return 2;

    const std::wstring a = sidecar_with(L"memory.sai2", nullptr);
    const Bytes before = load(a + L".refs");
    Board& b = open_board(a, false);
    fail_levels = true;
    test_last_notice = -1;
    for (int i = 0; i < 6; ++i) test_sync();
    yes("six resource failures keep valid sidecar in place", !b.loaded && load(a + L".refs") == before && count_damaged(a) == 0);
    yes("six resource failures tell the user", test_last_notice == NOTICE_WAITING && test_last_notice_text == a + L".refs");
    test_last_notice = -1;
    for (int i = 0; i < 30; ++i) test_sync();
    yes("thirty more change nothing and say nothing new", !b.loaded && load(a + L".refs") == before && count_damaged(a) == 0 && test_last_notice == -1);
    fail_levels = false;
    Sleep(10100);  // r1: the production back-off (10 s) applies in tests too; the next due pass retries
    test_sync();
    yes("next pass rediscovers resource-failed valid image", b.loaded && b.refs.size() == 1 && b.refs[0]->w == 1);
    yes("loaded file still as it was", load(a + L".refs") == before && count_damaged(a) == 0);

    // Failing once in the middle: the tries start over.
    const std::wstring c = sidecar_with(L"again.sai2", nullptr);
    Board& d = open_board(c, false);
    fail_levels = true;
    test_sync();
    fail_levels = false;
    test_sync();
    yes("one failure, then loaded, tries reset", d.loaded && d.doc->load_backoff.tries == 0);

    // Not an image at all: whichever way GDI+ words it, the bytes stay.
    const Bytes junk = {'n', 'o', 't', ' ', 'a', 'n', ' ', 'i', 'm', 'a', 'g', 'e'};
    const std::wstring e = sidecar_with(L"junk.sai2", &junk);
    const Bytes broken = load(e + L".refs");
    Board& f = open_board(e, false);
    for (int i = 0; i < 8; ++i) test_sync();
    printf("broken image: loaded=%d damaged=%d\n", f.loaded, count_damaged(e));
    yes("broken image: its bytes are never lost", load(e + L".refs") == broken || count_damaged(e) == 1);
    printf(failed ? "%d failed\n" : "all passed\n", failed);
    return failed != 0;
}
#endif
