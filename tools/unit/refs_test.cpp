// .refs reading and writing against the real src/refsfile.cpp, with no SAI behind it.
//   zig c++ -std=c++17 -target x86_64-windows-gnu -O1 -w -DREFBOARD_TEST -Isrc tools\unit\refs_test.cpp src\refsfile.cpp src\refgeom.cpp src\canvas.cpp
//       src\preferences.cpp -o build\refs_test.exe -municode -luser32 -lgdi32
//   build\refs_test.exe <empty scratch folder>
// (preferences.cpp: save_default_fixed_size below.) 0.5.2's export cases need no other sources.
#include <stdio.h>
#include <string.h>
#include <fstream>
#include <limits>
#include <atomic>
#include "board.h"
#include "canvas.h"
#include "library.h"

// What refsfile.cpp and canvas.cpp need from the rest of the plugin, as small as can be.
// Fake image bytes: 0xEE first means undecodable, 0xEF a huge image.
std::recursive_mutex boards_lock;
std::map<HWND, std::unique_ptr<Board>> boards;
static std::wstring host_path;  // what SAI's document object says
static std::map<uintptr_t,std::wstring> host_paths;
static int host_w = 1600, host_h = 1000;
#ifndef REFBOARD_REAL_REFMEM
RefImage::~RefImage() {}
void loaded_ref(RefImage&) {}
#endif
int next_ref_id() { static int n; return ++n; }
RefImage* Board::find(int id) {
    for (auto& r : refs)
        if (r->id == id) return r.get();
    return nullptr;
}
void Board::changed() {}
Board::~Board() {}
void cancel_crop(Board&) {}
Board* board_for_doc(uintptr_t) { return boards.empty() ? nullptr : boards.begin()->second.get(); }
static DWORD host_ui_thread = 0;          // r1 closeout: when set, host object reads off this thread are counted
static std::atomic<int> host_reads_off_ui{0};
static void host_read_seen() { if (host_ui_thread && GetCurrentThreadId() != host_ui_thread) ++host_reads_off_ui; }
namespace sai {
uintptr_t base;
const Host* host;
uintptr_t view_doc(uintptr_t view) { host_read_seen(); return host_paths.empty()?1:view; }
std::wstring doc_path(uintptr_t doc) { host_read_seen(); return host_paths.empty()?host_path:host_paths[doc]; }
bool doc_size(uintptr_t, int* w, int* h) { *w = host_w; *h = host_h; return true; }
bool safe_read(uintptr_t, void*, size_t) { return false; }
void* inline_hook(uintptr_t, const unsigned char*, size_t, void*) { return nullptr; }
void* inline_hook_at(void*, const unsigned char*, size_t, void*) { return nullptr; }
}
static int memory_failures = 0;
static std::function<void()> test_during_decode;
std::unique_ptr<RefImage> decode_image(refcore::SharedBytes bytes, const std::wstring& name, std::string* err) {
    if(test_during_decode){auto once=std::move(test_during_decode);test_during_decode={};once();}
    if (!bytes->empty() && (*bytes)[0] == 0xED && memory_failures > 0) { --memory_failures; *err = "out of memory"; return nullptr; }
    if (bytes->empty() || (*bytes)[0] == 0xEE) return nullptr;
    auto r = std::make_unique<RefImage>();
    r->w = (*bytes)[0] == 0xEF ? 30000 : 100; r->h = 50; r->name = name;
    r->encoded = std::move(bytes);
    return r;
}
std::unique_ptr<RefImage> decode_image(std::vector<uint8_t> bytes,const std::wstring& name,std::string* err){return decode_image(std::make_shared<const std::vector<uint8_t>>(std::move(bytes)),name,err);}

int test_read(const std::wstring&, std::vector<std::unique_ptr<RefImage>>*, int*, int*, DocRefs::StoredFile*);
bool test_write(const std::wstring&, const std::vector<std::unique_ptr<RefImage>>&, int, int, DocRefs::StoredFile*);
void test_sync();
size_t test_retries();
bool test_late_snapshot(Board&, const std::wstring&, uint64_t);
void test_forget_retries();
bool test_same_file(const std::wstring&, const std::wstring&);
extern int test_fail_reads, test_throw_saves, test_last_notice;
extern std::wstring test_fail_writes, test_last_notice_text;
extern DWORD test_attr_error;
extern bool test_no_aside;
#include "refsfile.h"

enum { MISSING, OK, RETRY, LOW_MEMORY, DAMAGED };
static int failed = 0;
static std::wstring dir;
static void yes(const char* what, bool ok) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); failed += !ok; }
using Bytes = std::vector<uint8_t>;
static Bytes load(const std::wstring& p) { std::ifstream f(p.c_str(), std::ios::binary); return Bytes(std::istreambuf_iterator<char>(f), {}); }
static std::wstring save(const wchar_t* name, const Bytes& b) {
    const std::wstring p = dir + L"\\" + name;
    std::ofstream f(p.c_str(), std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(b.data()), b.size());
    return p;
}
template <class T> static void put(Bytes& b, T v) { const auto* p = reinterpret_cast<const uint8_t*>(&v); b.insert(b.end(), p, p + sizeof v); }
template <class T> static void poke(Bytes& b, size_t at, T v) { memcpy(&b[at], &v, sizeof v); }
template <class T> static T peek(const Bytes& b, size_t at) { T v; memcpy(&v, &b[at], sizeof v); return v; }
static int read(const std::wstring& p, std::vector<std::unique_ptr<RefImage>>* out = nullptr, DocRefs::StoredFile* st = nullptr) {
    std::vector<std::unique_ptr<RefImage>> items;
    DocRefs::StoredFile s;
    int w = -1, h = -1;
    const int r = test_read(p, out ? out : &items, &w, &h, st ? st : &s);
    return r;
}

static std::unique_ptr<RefImage> ref(uint8_t mark) {
    std::string err;
    auto r = decode_image({mark, 1, 2, 3}, L"a.png", &err);
    r->x = -700; r->y = 100; r->scale = 1.5;
    r->set_rot(30); r->flip_h = true; r->locked = true; r->opacity = 128;
    r->crop[0] = 10; r->crop[1] = 5; r->crop[2] = 90; r->crop[3] = 45;
    return r;
}

static Bytes v3_file() {
    const std::wstring name = L"old.png";
    Bytes img = {7, 7, 7}, b(32);
    memcpy(b.data(), "SAIREFS\0", 8);
    poke<uint32_t>(b, 8, 3);
    const uint64_t rec = b.size();
    put<uint32_t>(b, uint32_t(name.size()));
    for (wchar_t c : name) put<uint16_t>(b, uint16_t(c));
    put<uint64_t>(b, img.size());
    b.insert(b.end(), img.begin(), img.end());
    const uint64_t at = b.size();
    put<int32_t>(b, 1600); put<int32_t>(b, 1000); put<uint32_t>(b, 1);
    put<double>(b, -700); put<double>(b, 100); put<double>(b, 1); put<uint64_t>(b, rec);
    poke<uint64_t>(b, 16, at); poke<uint64_t>(b, 24, b.size() - at);
    return b;
}

static Bytes v12_file(uint32_t version) {
    Bytes img = {7, 7, 7}, b;
    const char magic[8] = {'S', 'A', 'I', 'R', 'E', 'F', 'S', 0};
    b.insert(b.end(), magic, magic + 8);
    put<uint32_t>(b, version); put<uint32_t>(b, 2);
    if (version >= 2) { put<int32_t>(b, 1600); put<int32_t>(b, 1000); }
    for (double x : {-700.0, 1700.0}) {
        put<double>(b, x); put<double>(b, 100); put<double>(b, 1);
        put<uint32_t>(b, 1); put<uint16_t>(b, uint16_t(L'a'));
        put<uint64_t>(b, img.size());
        b.insert(b.end(), img.begin(), img.end());
    }
    return b;
}

// A document with one view, as the plugin holds it. Saved long ago, so the delay before saving is over.
static Board& open_board(const std::wstring& path, bool loaded) {
    boards.clear();
    auto doc = std::make_shared<DocRefs>();
    doc->origin_observed=true;doc->origin_untitled=path.empty();
    doc->doc_w = host_w; doc->doc_h = host_h;
    host_path = path;
    auto& b = boards[HWND(1)];
    b = std::make_unique<Board>(HWND(1), uintptr_t(1), doc);
    b->loaded = loaded;
    b->saved_path = loaded ? path : L"";
    b->edited_at = GetTickCount() - 5000;
    return *b;
}
static void add(Board& b, double x) {
    auto r = ref(9);
    r->id = next_ref_id();
    r->x = x;
    b.refs.push_back(std::move(r));
    b.content_version++;
    b.edited_at = GetTickCount() - 5000;
}
static int count_in(const std::wstring& p) {
    std::vector<std::unique_ptr<RefImage>> items;
    return read(p, &items) == OK ? int(items.size()) : -1;
}
static std::wstring fresh(const wchar_t* name, int refs_in_it = 0) {
    const std::wstring p = dir + L"\\" + name;
    DeleteFileW((p + L".refs").c_str());
    if (refs_in_it) {
        std::vector<std::unique_ptr<RefImage>> r;
        for (int i = 0; i < refs_in_it; ++i) r.push_back(ref(uint8_t(i + 1)));
        DocRefs::StoredFile st;
        test_write(p + L".refs", r, 1600, 1000, &st);
    }
    save((std::wstring(name)).c_str(), {1});  // the document itself
    return p;
}

static bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

static int count_damaged(const std::wstring& doc) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((doc + L".refs.damaged-*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do ++n; while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

static library::Record lib_record(const std::wstring& p){return library::resolve(p);}
static int lib_count(const std::wstring& p){auto r=lib_record(p);if(r.id.empty())return -1;int n=-1;
    library::consume(r.refs,[&](const auto& f){n=count_in(f);});return n;}
static HANDLE lock_library(){library::list();return CreateFileW((library::root()+L"\\library.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,0,nullptr);}
int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    dir = argv[1];
    yes("no file is missing, not damaged", read(dir + L"\\nothing.refs") == MISSING);

    // Round trip keeps every edit
    std::vector<std::unique_ptr<RefImage>> refs;
    refs.push_back(ref(1));
    refs.push_back(ref(2));
    const std::wstring path = dir + L"\\good.refs";
    DocRefs::StoredFile st;
    yes("write", test_write(path, refs, 1600, 1000, &st));
    std::vector<std::unique_ptr<RefImage>> back;
    DocRefs::StoredFile st2;
    yes("read back", read(path, &back, &st2) == OK && back.size() == 2);
    yes("edits survive", back.size() == 2 && back[0]->rot == 30 && back[0]->flip_h && back[0]->locked && back[0]->opacity == 128 && back[0]->crop[2] == 90 && back[0]->x == -700);
    yes("intact file may be appended to", st2.size != 0);
    const Bytes good = load(path);
    const uint64_t tat = peek<uint64_t>(good, 16), tlen = peek<uint64_t>(good, 24);
    yes("footer follows the table", !memcmp(&good[size_t(tat + tlen)], "SAIRTAB", 7));

    // Global mode is only an insertion default. Real old v4 files retain per-image flags.
    yes("set isolated global fixed preference", save_default_fixed_size(true));
    { std::vector<std::unique_ptr<RefImage>> old;
      yes("old refs load under fixed preference",read(path,&old)==OK&&old.size()==2);
      yes("ordinary flags not overwritten by default",!old[0]->fixed_size&&!old[1]->fixed_size);
      old[1]->fixed_size=true;old[1]->keep_low=true;old[1]->set_rot(123);
      const auto mixed=dir+L"\\mixed.refs";DocRefs::StoredFile mixed_st;
      yes("save mixed fixed with legacy keep_low",test_write(mixed,old,1600,1000,&mixed_st));
      old.clear();yes("reopen preserves mixed flags angle and stacking",read(mixed,&old)==OK&&old.size()==2&&!old[0]->fixed_size&&old[1]->fixed_size&&old[1]->keep_low&&old[1]->rot==123);
    }
    yes("restore isolated global ordinary preference",save_default_fixed_size(false));

    // Appending again: position moves, file still reads
    refs[0]->x = -900;
    yes("append", test_write(path, refs, 1600, 1000, &st2) );
    back.clear();
    yes("appended file reads", read(path, &back) == OK && back.size() == 2 && back[0]->x == -900);
    const Bytes appended = load(path);

    // A header torn by a crash: the footer brings back the last complete table
    { Bytes b = appended; poke<uint64_t>(b, 16, 0xdeadbeefdeadbeefull); poke<uint64_t>(b, 24, 0x1234567812345678ull);
      back.clear(); DocRefs::StoredFile s;
      yes("torn header recovered", read(save(L"torn.refs", b), &back, &s) == OK && back.size() == 2 && back[0]->x == -900);
      yes("recovered file is rewritten, not appended to", s.size == 0); }
    { Bytes b = good; b.resize(size_t(tat + tlen + 32)); poke<uint8_t>(b, size_t(tat + 20), uint8_t(b[size_t(tat + 20)] ^ 0xff));
      yes("table not matching its footer, nothing else valid", read(save(L"flip.refs", b)) == DAMAGED); }
    { Bytes b = good; b.resize(size_t(tat + tlen));   // as 0.4.0 wrote it: no footer
      back.clear();
      yes("file without footer reads", read(save(L"nofoot.refs", b), &back) == OK && back.size() == 2); }

    // Headers written only in part, with a table of a different row count than the old one
    { Bytes b = good;
      std::vector<std::unique_ptr<RefImage>> three;
      three.push_back(ref(1)); three.push_back(ref(2)); three.push_back(ref(3));
      const std::wstring p = save(L"half.refs", good);
      DocRefs::StoredFile s;
      back.clear();
      read(p, &back, &s);
      yes("append a third ref", test_write(p, three, 1600, 1000, &s));
      const Bytes done = load(p);
      const uint64_t new_at = peek<uint64_t>(done, 16), new_len = peek<uint64_t>(done, 24);
      Bytes half = done;
      poke<uint64_t>(half, 24, tlen);  // new offset, old length
      back.clear();
      yes("new offset, old length: the complete table is found", read(save(L"half1.refs", half), &back) == OK && back.size() == 3);
      half = done;
      poke<uint64_t>(half, 16, tat);   // old offset, new length
      back.clear();
      yes("old offset, new length: the complete table is found", read(save(L"half2.refs", half), &back) == OK && back.size() == 3);
      yes("(the tables really differ in size)", new_len != tlen && new_at != tat); }

    // Damage
    { Bytes b = good; poke<uint64_t>(b, 16, 32); poke<uint64_t>(b, 24, UINT64_MAX - 31); b.resize(size_t(tat + tlen));
      yes("table range wrapping around", read(save(L"wrap.refs", b)) == DAMAGED); }
    { Bytes b = good; poke<uint64_t>(b, 24, uint64_t(1) << 40); b.resize(size_t(tat + tlen));
      yes("table past the end", read(save(L"long.refs", b)) == DAMAGED); }
    { Bytes b = good; b.resize(40); yes("truncated", read(save(L"cut.refs", b)) == DAMAGED); }
    { Bytes b = good; b.resize(size_t(tat + 40)); yes("truncated in the table", read(save(L"cut2.refs", b)) == DAMAGED); }
    { Bytes b = good; poke<uint32_t>(b, size_t(tat + 8), 0xffffffffu); b.resize(size_t(tat + tlen)); yes("absurd count", read(save(L"count.refs", b)) == DAMAGED); }
    { Bytes b = good; poke<uint64_t>(b, size_t(tat + 12 + 24), UINT64_MAX - 3); b.resize(size_t(tat + tlen)); yes("record offset wrapping", read(save(L"rec.refs", b)) == DAMAGED); }
    { Bytes b = good; poke<uint64_t>(b, 32 + 4 + 5 * 2, UINT64_MAX); b.resize(size_t(tat + tlen)); yes("image size past the end", read(save(L"size.refs", b)) == DAMAGED); }
    { Bytes b = good; b.resize(size_t(tat + tlen)); poke<double>(b, size_t(tat + 12), std::numeric_limits<double>::quiet_NaN()); yes("NaN position", read(save(L"nan.refs", b)) == DAMAGED); }
    { Bytes b = good; b.resize(size_t(tat + tlen)); poke<double>(b, size_t(tat + 12 + 8), std::numeric_limits<double>::infinity()); yes("infinite position", read(save(L"inf.refs", b)) == DAMAGED); }
    { Bytes b = good; b.resize(size_t(tat + tlen)); poke<double>(b, size_t(tat + 12 + 16), std::numeric_limits<double>::infinity()); yes("infinite scale", read(save(L"scale.refs", b)) == DAMAGED); }
    { Bytes b = good; b.resize(size_t(tat + tlen)); poke<double>(b, size_t(tat + 12 + 16), 1e-300); yes("vanishing scale", read(save(L"tiny.refs", b)) == DAMAGED); }
    { Bytes b = good; b.resize(size_t(tat + tlen)); poke<double>(b, size_t(tat + 12 + 32), std::numeric_limits<double>::quiet_NaN()); yes("NaN rotation", read(save(L"rot.refs", b)) == DAMAGED); }
    { Bytes b = good; poke<uint32_t>(b, 8, 99); yes("newer version is not overwritten", read(save(L"new.refs", b)) == DAMAGED); }
    { Bytes b = good; b[0] = 'X'; yes("not a refs file", read(save(L"magic.refs", b)) == DAMAGED); }
    { Bytes b = good; yes("empty file", read(save(L"empty.refs", {})) == DAMAGED); }

    // One undecodable image: the others load, and the file counts as damaged so it is never rewritten
    { std::vector<std::unique_ptr<RefImage>> two;
      two.push_back(ref(1)); two.push_back(ref(2));
      two[1]->encoded = std::make_shared<const std::vector<uint8_t>>(Bytes{0xEE, 1, 2, 3});
      DocRefs::StoredFile s;
      const std::wstring p = dir + L"\\partial.refs";
      yes("write with a bad image", test_write(p, two, 1600, 1000, &s));
      back.clear();
      yes("bad image: damaged, others loaded", read(p, &back) == DAMAGED && back.size() == 1); }

    // Each number fine alone, the two together not
    { std::vector<std::unique_ptr<RefImage>> big;
      big.push_back(ref(0xEF));
      big[0]->crop[2] = big[0]->crop[3] = 0; big[0]->crop[0] = big[0]->crop[1] = 0;
      big[0]->scale = 99999;
      DocRefs::StoredFile s;
      const std::wstring p = dir + L"\\big.refs";
      yes("write huge", test_write(p, big, 1600, 1000, &s));
      yes("size times scale past what can be drawn", read(p) == DAMAGED); }

    // Older formats
    back.clear();
    yes("v1 reads", read(save(L"v1.refs", v12_file(1)), &back) == OK && back.size() == 2 && back[1]->x == 1700);
    back.clear();
    yes("v2 reads", read(save(L"v2.refs", v12_file(2)), &back) == OK && back.size() == 2);
    back.clear();
    { DocRefs::StoredFile s;
      yes("v3 reads", read(save(L"v3.refs", v3_file()), &back, &s) == OK && back.size() == 1 && back[0]->x == -700 && back[0]->rot == 0 && back[0]->opacity == 255);
      yes("v3 is rewritten on save, not appended to", s.size == 0); }

    // In use by another program: not damaged, try later
    { const std::wstring p = save(L"busy.refs", good);
      HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
      yes("file in use means retry", read(p) == RETRY);
      CloseHandle(f); }
    // Lifecycle assertions moved to library targets; codec/legacy inputs above remain unchanged.
#include "library_regress.inc"
#include "library_restore.inc"
    boards.clear();printf(failed ? "%d failed\n" : "all passed\n", failed);return failed!=0;
}
