// User data lives in the LocalAppData library, not beside projects. Legacy sidecars are
// read-only migration inputs. Immutable complete commits preserve mapping and board together.
// All save/load/close paths, including untitled and raster export, use this lifecycle.
// Format v4, little endian:
//   "SAIREFS\0"  u32 version=4  u32 0  u64 table_offset  u64 table_size
//   image records, appended over time: { u32 name_len  utf16 name[name_len]  u64 size  bytes[size] }
//   table (the last one written is current):
//     i32 doc_w  i32 doc_h  u32 count  count x { f64 x  f64 y  f64 scale  u64 record_offset
//       f64 rotation  i32 crop_left crop_top crop_right crop_bottom  u32 flags  u32 opacity }
//   flags: 1 flip horizontal, 2 flip vertical, 4 locked, 8 stay at the bottom, 32 pinned to the window (x y in client pixels, scale
//   in screen pixels). 16 was 0.4.6's size-only pin: read as not pinned. Crop all 0: whole
//   image. x, y: top-left of the visible box before rotation. Originals are never changed.
// bytes = the original image file (PNG, JPEG, ...), so nothing is re-encoded. doc_w x doc_h is
// the canvas size the positions refer to; the table lists refs bottom to top.
// Each table is followed by a footer { "SAIRTAB\0"  u64 table_offset  u64 table_size  u64 fnv1a64 }.
// Moving, resizing or restacking refs appends a new table (a few KB) and then repoints the
// header; added images are appended. Only when unused bytes pile up is the file rewritten whole
// (to a temp file swapped in). The header is written last: a crash before it keeps the previous
// state, and a header torn by a crash is recovered from the footer at the end of the file.
// Files without footers (written by 0.4.0) read the same; 0.4.0 ignores the footers.
//
// A file that cannot be understood is never overwritten: it is renamed aside and kept.
// Version 3 is the same with rows of just { x y scale record_offset }. Versions 1 and 2 (count,
// then { x y scale name size bytes } in stacking order; v2 adds doc_w doc_h after count) are still
// read. Older files are replaced by a whole v4 file on the next save.
#include <windows.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <iterator>
#include <list>
#include <new>
#include <stdexcept>
#include <thread>
#include "board.h"
#include "canvas.h"
#include "perf.h"
#include "input.h"
#include "refsfile.h"
#include "image_budget.h"
#include "library.h"
#include "workers.h"

#ifdef REFBOARD_PROBE
std::atomic<bool> probe_persist_paused{false};  // tests: only what closing a view writes reaches the file
#endif

#ifdef REFBOARD_TEST
// Fault injection for tools/unit/refs_test.cpp.
int test_fail_reads = 0;             // this many reads fail with an I/O error
std::function<void()> test_save_snapshot_ready;  // unlocked, after snapshot and before save I/O
int test_throw_saves = 0;            // this many saves throw
std::wstring test_fail_writes;       // writes to paths containing this fail
DWORD test_attr_error = 0;           // file attribute queries fail with this error
bool test_no_aside = false;          // files cannot be moved aside, though nothing else stops writing them
int test_last_notice = -1;
int test_notice_count = 0;
std::wstring test_last_notice_text;
int test_file_reads = 0;             // read_file() calls that opened a file
#endif

namespace {

const char MAGIC[8] = {'S', 'A', 'I', 'R', 'E', 'F', 'S', 0};
constexpr uint32_t VERSION = 4;
constexpr uint64_t HEADER = 32;
const char FOOTER_MAGIC[8] = {'S', 'A', 'I', 'R', 'T', 'A', 'B', 0};
constexpr uint64_t FOOTER = 32;
constexpr uint64_t MAX_IMAGE_BYTES = 16ull << 30;  // all images of one file, once read from it
constexpr uint32_t MAX_REFS = 100000;
constexpr double MAX_EXTENT = 1e8;                 // document units; refs past this cannot be drawn

using refcore::Edits;  // rows, records and their parsing are shared with the Mac tests (refcore.cpp)
using refcore::Entry;
using refcore::sane;
using refcore::Rows;
using Read = refcore::LoadResult;

struct Saved {
    double x, y, scale;
    Edits e;
    std::wstring name;
    std::shared_ptr<const std::vector<uint8_t>> bytes;
};
using Stored = DocRefs::StoredFile;

std::wstring sidecar(const std::wstring& doc_path) { return doc_path + L".refs"; }

template <class T> void put(std::vector<uint8_t>& out, const T& v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + sizeof v);
}

uint64_t fnv(const uint8_t* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

std::vector<uint8_t> footer(uint64_t at, const std::vector<uint8_t>& table) {
    std::vector<uint8_t> out(FOOTER_MAGIC, FOOTER_MAGIC + 8);
    put(out, at); put(out, uint64_t(table.size())); put(out, fnv(table.data(), table.size()));
    return out;
}

// offset + length within the file, without overflowing.
bool in_file(uint64_t at, uint64_t len, uint64_t size) { return at <= size && len <= size - at; }

void put_row(std::vector<uint8_t>& table, const Saved& s, uint64_t record) {
    put(table, s.x); put(table, s.y); put(table, s.scale); put(table, record);
    put(table, s.e.rot);
    for (int32_t c : s.e.crop) put(table, c);
    put(table, s.e.flags); put(table, s.e.opacity);
}

bool write_at(HANDLE f, uint64_t pos, const void* data, size_t n) {
    OVERLAPPED o{};
    o.Offset = DWORD(pos);
    o.OffsetHigh = DWORD(pos >> 32);
    for (size_t done = 0; done < n;) {
        const DWORD chunk = DWORD(std::min<size_t>(n - done, 64u << 20));
        DWORD w = 0;
        if (!WriteFile(f, static_cast<const char*>(data) + done, chunk, &w, &o) || !w) return false;
        done += w;
        const uint64_t at = pos + done;
        o.Offset = DWORD(at);
        o.OffsetHigh = DWORD(at >> 32);
    }
    return true;
}

thread_local bool read_error;  // a read failed for a reason other than the end of the file

bool read_at(HANDLE f, uint64_t pos, void* data, size_t n) {
#ifdef REFBOARD_TEST
    if (test_fail_reads > 0) { --test_fail_reads; read_error = true; return false; }
#endif
    OVERLAPPED o{};
    for (size_t done = 0; done < n;) {
        const uint64_t at = pos + done;
        o.Offset = DWORD(at);
        o.OffsetHigh = DWORD(at >> 32);
        DWORD r = 0;
        const DWORD chunk = DWORD(std::min<size_t>(n - done, 64u << 20));
        if (!ReadFile(f, static_cast<char*>(data) + done, chunk, &r, &o)) {
            if (GetLastError() != ERROR_HANDLE_EOF) read_error = true;
            return false;
        }
        if (!r) return false;
        done += r;
    }
    return true;
}

std::vector<uint8_t> record(const Saved& s) {
    std::vector<uint8_t> out;
    put(out, uint32_t(s.name.size()));
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(s.name.data()), reinterpret_cast<const uint8_t*>(s.name.data() + s.name.size()));
    put(out, uint64_t(s.bytes->size()));
    return out;  // the image bytes follow
}

bool file_state(HANDLE f, uint64_t* size, FILETIME* t) {
    LARGE_INTEGER sz;
    return GetFileSizeEx(f, &sz) && GetFileTime(f, nullptr, nullptr, t) && (*size = uint64_t(sz.QuadPart), true);
}

// Append what is missing and a new table to the file described by `st`, then repoint the header.
// False if the file is not as we left it (or anything fails): the caller rewrites it whole.
bool append_save(const std::wstring& path, const std::vector<Saved>& items, int doc_w, int doc_h, Stored& st) {
    if (st.path != path || !st.size) return false;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    uint64_t size;
    FILETIME t;
    bool ok = file_state(f, &size, &t) && size == st.size && !CompareFileTime(&t, &st.time);
    decltype(Stored::blobs) blobs;
    uint64_t live = 0, end = size;
    std::vector<uint8_t> table;
    put(table, int32_t(doc_w)); put(table, int32_t(doc_h)); put(table, uint32_t(items.size()));
    for (size_t i = 0; ok && i < items.size(); ++i) {
        const Saved& s = items[i];
        auto it = std::find_if(st.blobs.begin(), st.blobs.end(), [&](auto& b) { return b.first == s.bytes; });
        const bool counted = std::any_of(blobs.begin(), blobs.end(), [&](auto& b) { return b.first == s.bytes; });
        uint64_t at;
        const std::vector<uint8_t> head = record(s);
        if (it != st.blobs.end()) {
            at = it->second;
        } else {
            at = end;
            ok = write_at(f, end, head.data(), head.size()) && write_at(f, end + head.size(), s.bytes->data(), s.bytes->size());
            end += head.size() + s.bytes->size();
        }
        if (!counted) live += head.size() + s.bytes->size();
        blobs.push_back({s.bytes, at});
        put_row(table, s, at);
    }
    const uint64_t table_at = end;
    const std::vector<uint8_t> foot = footer(table_at, table);
    ok = ok && write_at(f, table_at, table.data(), table.size()) && write_at(f, table_at + table.size(), foot.data(), foot.size()) && FlushFileBuffers(f);
    const uint64_t pointer[2] = {table_at, table.size()};
    ok = ok && write_at(f, 16, pointer, sizeof pointer) && FlushFileBuffers(f);
    CloseHandle(f);
    WIN32_FILE_ATTRIBUTE_DATA a;  // after closing: the write time may only be final then
    if (ok && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) {
        PERF_BYTES(refs_write_bytes, table_at + table.size() + FOOTER - size);
        st.size = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
        st.time = a.ftLastWriteTime;
        const uint64_t used = HEADER + live + table.size();
        st.garbage = st.size > used ? st.size - used : 0;
        st.blobs = std::move(blobs);
        return true;
    }
    return false;
}

bool write_file(const std::wstring& path, const std::vector<Saved>& items, int doc_w, int doc_h, Stored& st) {
    PERF_SCOPE(refs_write);
#ifdef REFBOARD_TEST
    if (!test_fail_writes.empty() && path.find(test_fail_writes) != std::wstring::npos) return false;
#endif
    // Incremental unless unused bytes would outweigh half the file.
    if (st.garbage < 16u << 20 || st.garbage * 2 < st.size)
        if (append_save(path, items, doc_w, doc_h, st)) return true;
    // Whole file, streamed to a temp file that is then swapped in.
    const std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    decltype(Stored::blobs) blobs;
    std::vector<uint8_t> table;
    put(table, int32_t(doc_w)); put(table, int32_t(doc_h)); put(table, uint32_t(items.size()));
    uint64_t at = HEADER;
    bool ok = true;
    for (size_t i = 0; ok && i < items.size(); ++i) {
        const Saved& s = items[i];
        auto it = std::find_if(blobs.begin(), blobs.end(), [&](auto& b) { return b.first == s.bytes; });
        uint64_t rec = it != blobs.end() ? it->second : at;
        if (it == blobs.end()) {
            const std::vector<uint8_t> head = record(s);
            ok = write_at(f, at, head.data(), head.size()) && write_at(f, at + head.size(), s.bytes->data(), s.bytes->size());
            at += head.size() + s.bytes->size();
            blobs.push_back({s.bytes, rec});
        }
        put_row(table, s, rec);
    }
    std::vector<uint8_t> header(MAGIC, MAGIC + 8);
    put(header, VERSION); put(header, uint32_t(0)); put(header, at); put(header, uint64_t(table.size()));
    const std::vector<uint8_t> foot = footer(at, table);
    ok = ok && write_at(f, at, table.data(), table.size()) && write_at(f, at + table.size(), foot.data(), foot.size()) &&
         write_at(f, 0, header.data(), header.size()) && FlushFileBuffers(f);
    uint64_t size = 0;
    FILETIME t{};
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    PERF_BYTES(refs_write_bytes, at + table.size() + FOOTER);
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) {
        size = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
        t = a.ftLastWriteTime;
    }
    st = {path, size, t, 0, std::move(blobs)};
    return true;
}

// Decode many images at once: with dozens of photos this is most of the load time. Four threads
// keep the decoders' temporary memory moderate even for 8K images. Failures stay nullptr.
std::vector<std::unique_ptr<RefImage>> decode_all(std::vector<Entry>& entries, std::atomic<bool>* out_of_memory) {
    std::vector<std::unique_ptr<RefImage>> out(entries.size());
    std::atomic<size_t> next{0};
    auto work = [&] {
        for (size_t i; (i = next++) < entries.size();) {
            try {
                std::string err;
                auto r = decode_image(entries[i].bytes, entries[i].name, &err);
                if (r) {
                    const Edits& e = entries[i].e;
                    r->x = entries[i].x; r->y = entries[i].y; r->scale = entries[i].scale > 0 ? entries[i].scale : 1;
                    r->set_rot(e.rot);
                    r->flip_h = e.flags & 1; r->flip_v = e.flags & 2;
                    r->locked = e.flags & 4; r->keep_low = e.flags & 8; r->fixed_size = e.flags & 32;
                    r->opacity = uint8_t(std::clamp<uint32_t>(e.opacity, 1, 255));
                    // A crop that does not fit this image is ignored rather than trusted.
                    if (e.crop[0] >= 0 && e.crop[1] >= 0 && e.crop[2] <= r->w && e.crop[3] <= r->h && e.crop[0] < e.crop[2] && e.crop[1] < e.crop[3])
                        memcpy(r->crop, e.crop, sizeof r->crop);
                    if (std::max(r->w, r->h) * r->scale > MAX_EXTENT) r = nullptr;  // fine alone, unusable together
                    else loaded_ref(*r);  // over the memory budget: keep only the small levels for now
                } else if (err.find("memory") != std::string::npos || err.find("GDI+ unavailable") != std::string::npos) {
                    *out_of_memory = true;
                }
                out[i] = std::move(r);
            } catch (const std::bad_alloc&) {
                *out_of_memory = true;
            } catch (const std::exception&) {
                out[i] = nullptr;
            }
        }
    };
    const size_t n = std::min<size_t>(entries.size(), std::clamp<unsigned>(std::thread::hardware_concurrency() / 2, 1, 4));
    // Threads that could not be started leave their share to the others (all take from `next`).
    Workers pool;
    for (size_t i = 1; i < n && pool.start(work); ++i) {}
    work();
    pool.join();
    return out;
}

// The bytes of a table, if they are one: checked against the footer behind it when there is one,
// or `want_fnv` when given. Its row count must then fill it exactly, so a header written only in
// part (new offset, old length) is not taken for a table.
bool take_table(HANDLE f, uint64_t size, uint32_t row_size, uint64_t at, uint64_t len, const uint64_t* want_fnv, std::vector<uint8_t>* tb) {
    const uint64_t max_len = 12 + uint64_t(MAX_REFS) * row_size;
    if (at < HEADER || len < 12 || len > max_len || !in_file(at, len, size)) return false;
    tb->resize(size_t(len));
    if (!read_at(f, at, tb->data(), tb->size())) return false;
    if (want_fnv) {
        if (fnv(tb->data(), tb->size()) != *want_fnv) return false;
    } else {
        char foot[FOOTER];
        if (in_file(at + len, FOOTER, size) && read_at(f, at + len, foot, FOOTER) && !memcmp(foot, FOOTER_MAGIC, 8)) {
            uint64_t stored;
            memcpy(&stored, foot + 24, 8);
            if (stored != fnv(tb->data(), tb->size())) return false;
        }
    }
    uint32_t count;
    memcpy(&count, tb->data() + 8, 4);
    return count <= MAX_REFS && len == 12 + uint64_t(count) * row_size;
}

Read parse_file(HANDLE f, const std::wstring& path, std::vector<std::unique_ptr<RefImage>>* out, int* doc_w, int* doc_h, Stored* st) {
    uint64_t size = 0;
    FILETIME t{};
    char magic[8];
    uint32_t version = 0, count = 0;
    std::vector<Entry> entries;
    read_error = false;
    if (!file_state(f, &size, &t)) return Read::retry;
    bool ok = size >= 16 && read_at(f, 0, magic, 8) && !memcmp(magic, MAGIC, 8) && read_at(f, 8, &version, 4) && version >= 1 && version <= VERSION;
    refcore::ParseBudget budget;
    budget.limit = MAX_IMAGE_BYTES;
    auto encoded_memory=std::make_shared<image_memory::Lease>();
    budget.reservation=encoded_memory;
    budget.admit=[encoded_memory](uint64_t n){return encoded_memory->resize(n);};
    bool resource = false;  // a record was refused for want of memory: says nothing about the file
    refcore::RecordSource source;
    source.header = [&](uint64_t at, std::wstring* name, uint64_t* n, uint64_t* data) {
        uint32_t name_len;
        if (!in_file(at, 12, size) || !read_at(f, at, &name_len, 4) || name_len > 4096 || !in_file(at + 4, name_len * 2ull + 8, size)) return false;
        name->assign(name_len, L'\0');
        if (!read_at(f, at + 4, name->data(), name_len * 2) || !read_at(f, at + 4 + name_len * 2, n, 8)) return false;
        *data = at + 12 + name_len * 2ull;
        return in_file(*data, *n, size);
    };
    source.fill = [&](uint64_t pos, void* data, size_t n) { return read_at(f, pos, data, n); };
    auto rows = [&](const std::vector<uint8_t>& tb) {
        const Rows r = refcore::read_rows(tb, version >= 4 ? 64 : 32, version, budget, &entries, source);
        if (r == Rows::resource) resource = true;
        return r == Rows::ok;
    };
    const uint32_t row_size = version >= 4 ? 64 : 32;
    bool from_footer = false;
    if (ok && version >= 3) {
        // The header's table if it stands up as a whole, else the one the last footer names.
        std::vector<uint8_t> tb;
        uint64_t table[2];
        ok = read_at(f, 16, table, sizeof table) && take_table(f, size, row_size, table[0], table[1], nullptr, &tb) && rows(tb);
        if (!ok && !resource) {
            char foot[FOOTER];
            entries.clear();
            budget.total = 0;
            if (size >= HEADER + FOOTER && read_at(f, size - FOOTER, foot, FOOTER) && !memcmp(foot, FOOTER_MAGIC, 8)) {
                uint64_t at, len, want;
                memcpy(&at, foot + 8, 8); memcpy(&len, foot + 16, 8); memcpy(&want, foot + 24, 8);
                ok = take_table(f, size, row_size, at, len, &want, &tb) && rows(tb);
                from_footer = ok;
            }
        }
        if (ok) { memcpy(doc_w, &tb[0], 4); memcpy(doc_h, &tb[4], 4); }
    } else if (ok) {
        uint64_t pos = 16;
        ok = read_at(f, 8 + 4, &count, 4) && count <= MAX_REFS;
        if (ok && version >= 2) { ok = in_file(16, 8, size) && read_at(f, 16, doc_w, 4) && read_at(f, 20, doc_h, 4); pos = 24; }
        for (uint32_t i = 0; ok && i < count; ++i) {
            Entry e;
            ok = in_file(pos, 24, size) && read_at(f, pos, &e.x, 8) && read_at(f, pos + 8, &e.y, 8) && read_at(f, pos + 16, &e.scale, 8) && sane(e);
            if (ok) {
                const Rows r = refcore::read_record(pos + 24, e, budget, source, &pos);
                resource = r == Rows::resource;
                ok = r == Rows::ok;
            }
            e.record = 0;
            if (ok) entries.push_back(std::move(e));
        }
    }
    if (!ok) return resource ? Read::low_memory : read_error ? Read::retry : Read::damaged;
    PERF_BYTES(refs_read_bytes, size);
    std::vector<uint64_t> records;
    for (auto& e : entries) records.push_back(e.record);
    std::atomic<bool> out_of_memory{false};
    std::vector<std::unique_ptr<RefImage>> refs = decode_all(entries, &out_of_memory);
    if (out_of_memory) return Read::low_memory;
    decltype(Stored::blobs) blobs;
    bool all = true;
    for (size_t i = 0; i < refs.size(); ++i) {
        if (!refs[i]) { all = false; continue; }
        if (version >= 3) blobs.push_back({refs[i]->encoded, records[i]});
        out->push_back(std::move(refs[i]));
    }
    if (!all) return Read::damaged;  // the images that did decode are in *out; one is not
    // Only an intact file of the current version can be appended to; others get rewritten on the next save.
    if (version == VERSION && !from_footer) *st = {path, size, t, 0, std::move(blobs)};
    return Read::ok;
}

Read read_file(const std::wstring& path, std::vector<std::unique_ptr<RefImage>>* out, int* doc_w, int* doc_h, Stored* st) {
    *doc_w = *doc_h = 0;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? Read::missing : Read::retry;
    }
    PERF_SCOPE(refs_read);
#ifdef REFBOARD_TEST
    ++test_file_reads;
#endif
    Read r;
    try {
        r = parse_file(f, path, out, doc_w, doc_h, st);
    } catch (const std::exception&) {  // out of memory: says nothing about the file
        out->clear();
        r = Read::low_memory;
    }
    CloseHandle(f);
    return r;
}

bool written_at(const std::wstring& path, FILETIME* t) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return false;
    *t = a.ftLastWriteTime;
    return true;
}

Board* board_of(const DocRefs* doc) {
    for (auto& [hwnd, b] : boards)
        if (b->doc.get() == doc) return b.get();
    return nullptr;
}

bool not_there(DWORD error) { return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND; }

// One file under two names? Compared by identity, so case, short names and links do not fool it;
// if it cannot be told, the answer is yes: this guards files against being written over.
bool same_file(const std::wstring& a, const std::wstring& b) {
    if (!_wcsicmp(a.c_str(), b.c_str())) return true;
    auto id = [](const std::wstring& path, BY_HANDLE_FILE_INFORMATION* info, bool* missing) {
        HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) { *missing = not_there(GetLastError()); return false; }
        const bool ok = GetFileInformationByHandle(h, info);
        CloseHandle(h);
        return ok;
    };
    BY_HANDLE_FILE_INFORMATION ia, ib;
    bool missing_a = false, missing_b = false;
    const bool has_a = id(a, &ia, &missing_a), has_b = id(b, &ib, &missing_b);
    if (missing_a || missing_b) return false;  // what does not exist is not the other file
    if (!has_a || !has_b) return true;
    return ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber && ia.nFileIndexHigh == ib.nFileIndexHigh && ia.nFileIndexLow == ib.nFileIndexLow;
}

// True only when the file definitely does not exist: being unable to look proves nothing.
bool definitely_gone(const std::wstring& file) {
#ifdef REFBOARD_TEST
    if (test_attr_error) return not_there(test_attr_error);
#endif
    return GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES && not_there(GetLastError());
}

// A file we could not fully read keeps its bytes under another name. False: it stays where it is,
// and nothing may be written over it.
bool set_aside(const std::wstring& file, std::wstring* moved_to) {
#ifdef REFBOARD_TEST
    if (test_no_aside) return false;
#endif
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stamp[40];
    swprintf(stamp, 40, L".damaged-%04d%02d%02d-%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    *moved_to = file + stamp;
    return MoveFileExW(file.c_str(), moved_to->c_str(), MOVEFILE_WRITE_THROUGH) != 0;
}

// Immutable library jobs carry the document ID, expected generation and stable TicketId, never just a path.
struct SaveJob {
    refcore::OwnerToken recovery_owner;
    refcore::TicketId ticket_id = 0;
    uint64_t ticket_seq = 0;
    bool resolve_supersede = false;
    std::shared_ptr<DocRefs> doc;
    std::wstring file, path;
    std::vector<Saved> items;
    uint64_t version = 0, expected = 0;
    int w = 0, h = 0;
    Stored stored;
    library::Record record;
    refcore::RecoveryMark kept;  // the recovery copy written for this job (kept.file), if any
    bool journal = false;        // a close journal: replay needs its metadata (identity, generation)
};
std::mutex write_lock, retry_run;
std::list<SaveJob> retries;         // protected by boards_lock (S); strict lock order R -> S, W -> S, R -> W -> S
refcore::ProjectGate project_gate;  // protected by boards_lock (S)

void register_job_ticket_locked(SaveJob& j, bool final_save) {
    if (!j.doc || j.record.path.empty() || j.ticket_id != 0) return;
    uint64_t seq = 0;
    j.ticket_id = project_gate.register_ticket(
        j.doc->doc_key, j.record.path, j.record.identity, j.record.id,
        j.version, final_save, final_save ? j.doc->final_version : 0, &seq);
    j.ticket_seq = seq;
}
void retire_job_ticket(const SaveJob& j) noexcept {
    if (j.ticket_id == 0) return;
    try {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        project_gate.retire_ticket(j.ticket_id);
    } catch (...) {}
}
bool has_project_extension_noalloc(const std::wstring& path) noexcept {
    const size_t name = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (name != std::wstring::npos && dot < name)) return false;
    const size_t ext_pos = dot + 1;
    const size_t ext_len = path.size() - ext_pos;
    auto eq_ci = [&](const wchar_t* lit, size_t n) noexcept {
        if (ext_len != n) return false;
        for (size_t i = 0; i < n; ++i) {
            wchar_t c = path[ext_pos + i];
            if (c >= L'A' && c <= L'Z') c = wchar_t(c - L'A' + L'a');
            if (c != lit[i]) return false;
        }
        return true;
    };
    return eq_ci(L"sai2", 4) || eq_ci(L"sai", 3) || eq_ci(L"psd", 3) || eq_ci(L"psb", 3);
}
void enumerate_live_producers_locked(const refcore::LiveProducerVisitor& visit) {
    static const std::wstring empty_path;
    for (auto it = boards.begin(); it != boards.end(); ++it) {
        const DocRefs* doc = it->second->doc.get();
        if (!doc) continue;
        bool duplicate = false;
        for (auto prev = boards.begin(); prev != it; ++prev) {
            if (prev->second->doc.get() == doc) { duplicate = true; break; }
        }
        if (duplicate) continue;
        const bool rebind = doc->pending_rebind || doc->library_needs_supersede;
        const std::wstring& primary = !doc->library_path.empty()
            ? doc->library_path
            : (has_project_extension_noalloc(doc->path) ? doc->path : empty_path);
        if (!primary.empty()) {
            refcore::LiveProducerView v;
            v.doc_key = doc->doc_key;
            v.path_ptr = &primary;
            v.live = true;
            v.loaded = doc->loaded;
            v.blocked = doc->library_blocked;
            v.content = doc->content_version;
            v.saved = doc->saved_version;
            v.force_snapshot = doc->force_snapshot;
            v.pending_rebind = rebind;
            visit(v);
        }
        if (doc->pending_rebind && !doc->pending_rebind_path.empty() &&
            _wcsicmp(doc->pending_rebind_path.c_str(), primary.c_str()) != 0) {
            refcore::LiveProducerView v;
            v.doc_key = doc->doc_key;
            v.path_ptr = &doc->pending_rebind_path;
            v.live = true;
            v.loaded = doc->loaded;
            v.blocked = doc->library_blocked;
            v.content = doc->content_version;
            v.saved = doc->saved_version;
            v.force_snapshot = doc->force_snapshot;
            v.pending_rebind = true;
            visit(v);
        }
    }
}

void notify(HWND hwnd, int kind, const std::wstring& text) {
#ifdef REFBOARD_TEST
    ++test_notice_count; test_last_notice = kind; test_last_notice_text = text;
#else
    PostMessageW(hwnd, WM_RB_NOTICE, WPARAM(kind), reinterpret_cast<LPARAM>(new std::wstring(text)));
#endif
}
void note_document_saved(Board& b, const std::wstring& path) {
    FILETIME t;
    if (is_project_path(path) && written_at(path, &t) && CompareFileTime(&t, &b.doc_written)) {
        b.doc_written = t;
        if (b.file_pos != b.canvas_pos) { b.file_pos = b.canvas_pos; b.edited(); }
    }
}
// Binding follows only the live host object. New named paths fork; untitled's first save binds.
void bind_live(Board& b, const std::wstring& live) {
    auto& d = *b.doc;
    const bool had_id = !d.library_id.empty();
    if (d.library_id.empty()) d.library_id = library::new_id();
    if (!is_project_path(live)) return;
    const auto p = library::canonical(live);
    const bool changed = had_id && _wcsicmp(d.library_path.c_str(), p.c_str());
    if (library::identity(p).empty()) throw std::runtime_error("saved project is missing");
    if (!d.library_path.empty() && _wcsicmp(d.library_path.c_str(), p.c_str())) {
        d.library_id = library::new_id(); d.library_revision = 0; d.final_version = 0;
        d.library_supersedes.clear();
    }
    if (changed && !d.library_revision) d.library_needs_supersede = true;
    d.library_path = p;
}
void capture_items(Board& b, SaveJob& j) {
    for (auto& p : placements_at(b, b.file_pos, &j.w, &j.h)) {
        const auto* r = b.find(p.id); Edits e; e.rot = r->rot; memcpy(e.crop, r->crop, sizeof e.crop);
        e.flags = (r->flip_h ? 1 : 0) | (r->flip_v ? 2 : 0) | (r->locked ? 4 : 0) | (r->keep_low ? 8 : 0) | (r->fixed_size ? 32 : 0);
        e.opacity = r->opacity;
        j.items.push_back({p.x, p.y, p.scale, e, r->name, r->encoded});
    }
}
void snapshot_into(Board& b, const std::wstring& path, SaveJob& j) {
    bind_live(b, path);
    j.doc = b.doc; j.path = path;
    auto captured = refcore::capture_writer(persistence_view(*b.doc), library::identity);
    j.version = captured.version; j.expected = captured.expected; j.resolve_supersede = captured.resolve_supersede;
    j.record.id = std::move(captured.id); j.record.path = std::move(captured.path);
    j.record.supersedes = std::move(captured.supersedes); j.record.identity = std::move(captured.identity);
    capture_items(b, j);
}
void capture_associated_into_locked(Board& b, const std::wstring& path, bool final_save, SaveJob& j) {
    snapshot_into(b, path, j);
    register_job_ticket_locked(j, final_save);
}
#ifdef REFBOARD_TEST
SaveJob snapshot(Board& b, const std::wstring& path) {
    SaveJob j;
    snapshot_into(b, path, j);
    return j;
}
#endif
// The board as it is, bound to no project: for a document whose path or file identity cannot be used
// (UNC/long path, reparse parent, denied query). Only ever written as a recovery copy, never committed.
SaveJob unbound_snapshot(Board& b) {
    SaveJob j; j.doc = b.doc; j.version = b.content_version;
    if (b.doc->library_id.empty()) b.doc->library_id = library::new_id();
    j.record.id = b.doc->library_id; j.expected = b.doc->library_revision;
    capture_items(b, j);
    return j;
}
// Calls the same v4 writer AND parser used for legacy files. A bad/missing image is an error.
library::Bytes encoded(SaveJob& j) {
    return library::capture([&](const std::wstring& p) {
        Stored st; if (!write_file(p, j.items, j.w, j.h, st)) return false;
        std::vector<std::unique_ptr<RefImage>> check; int w, h; Stored loaded;
        if (read_file(p, &check, &w, &h, &loaded) != Read::ok || check.size() != j.items.size()) return false;
        for (size_t i = 0; i < check.size(); ++i) if (!check[i]->encoded || *check[i]->encoded != *j.items[i].bytes) return false;
        return true;
    });
}
// The decision (reuse, payload, metadata, what counts as kept) is refcore::keep_recovery; this binds
// it to the recovery directory, the v4 writer and the library's metadata writer.
refcore::Kept keep_recovery(SaveJob& j) {
    refcore::RecoveryRequest req;
    req.id = j.record.id; req.version = j.version; req.journal_revision = j.record.revision;
    req.path = j.record.path; req.identity = j.record.identity; req.metadata_required = j.journal;
    refcore::RecoveryOps ops;
    ops.exists = [](const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; };
    ops.verify_payload = [&](const refcore::RecoveryMark& m) {
        // Ordinary failed saves already carry the exact serialized snapshot. If it isn't
        // available, refuse raw reuse rather than trusting a path/size alone.
        return !j.record.refs.empty() && library::read_legacy(m.file) == j.record.refs;
    };
    ops.verify = [&](const refcore::RecoveryMark& m) { return library::verify_recovery(j.record, m.file); };
    ops.new_file = [&] { return library::recovery_dir() + L"\\" + j.record.id + L"-" + library::new_id() + L".refs"; };
    ops.write_payload = [&](const std::wstring& p) { Stored st; return write_file(p, j.items, j.w, j.h, st); };
    ops.describe = [&](const std::wstring& p) { library::describe_recovery(j.record, p); };
    ops.load_mark = [&](refcore::RecoveryMark* m) { std::lock_guard<std::recursive_mutex> g(boards_lock); if (!j.doc) return false; *m = j.doc->recovery_mark; return true; };
    ops.store_mark = [&](const refcore::RecoveryMark& m) { std::lock_guard<std::recursive_mutex> g(boards_lock); if (j.doc && j.record.id == j.doc->library_id) j.doc->recovery_mark = m; };
    return refcore::keep_recovery(req, j.kept, ops);
}
bool kept_any(SaveJob& j) {
    const auto kept = keep_recovery(j);
    return j.journal ? kept == refcore::Kept::durable : kept != refcore::Kept::none;
}
refcore::WriteResult run_save_result(SaveJob& j, bool final_save) {
    HWND post_init_hwnd = nullptr;
    refcore::WriteResult result = refcore::WriteResult::failed;
    {
        std::lock_guard<std::mutex> writer(write_lock);
#ifdef REFBOARD_TEST
        if (test_throw_saves > 0) { --test_throw_saves; throw std::bad_alloc(); }
#endif
        auto view = j.doc ? std::make_unique<refcore::PersistenceView>(persistence_view(*j.doc)) : nullptr;
        std::wstring saved_path = j.path;  // allocate before commit, settlement only swaps
        refcore::WriterOps ops;
        ops.locked = [](const std::function<void()>& f) { std::lock_guard<std::recursive_mutex> g(boards_lock); f(); };
        ops.keep_obsolete = [&] { return j.items.empty() || kept_any(j); };
        ops.prepare = [&] {
            if (j.resolve_supersede && !j.expected && !j.record.path.empty()) {
                auto target = library::resolve(j.record.path);
                if (target.id != j.record.id) j.record.supersedes = target.id;
            }
#ifdef REFBOARD_TEST
            if (test_save_snapshot_ready) { auto once = std::move(test_save_snapshot_ready); test_save_snapshot_ready = {}; once(); }
#endif
            j.record.refs = encoded(j);
        };
        ops.commit = [&](const std::function<bool()>& valid) {
            const auto mode=final_save?library::CommitMode::new_revision:library::CommitMode::reuse_identical;
            auto c = library::commit(j.record, j.expected, valid, mode);
            j.file = std::move(c.file);
            return refcore::CommitInfo{std::move(c.id), std::move(c.identity), std::move(c.supersedes), c.revision};
        };
        ops.saved_platform = [&] {
            j.doc->saved_path.swap(saved_path);
            if (!j.doc->pending_rebind || j.doc->pending_rebind_path.empty() ||
                !_wcsicmp(j.doc->pending_rebind_path.c_str(), j.record.path.c_str())) {
                j.doc->pending_rebind = false;
                j.doc->pending_rebind_path.clear();
            }
            if (auto* active = board_of(j.doc.get())) post_init_hwnd = active->hwnd;
        };
        ops.failed_platform = [&](const std::exception& e) { if (j.doc) j.doc->library_error = library::message(e); };
        const refcore::WriterGate wgate{&project_gate, j.doc ? j.doc->doc_key : 0, j.record.path, j.ticket_id};
        result = refcore::normal_write(view.get(), {j.record.id, j.expected, j.version}, final_save, ops, j.recovery_owner, wgate);
    }
    if (result == refcore::WriteResult::saved && post_init_hwnd) PostMessageW(post_init_hwnd, WM_RB_INIT, 0, 0);
    return result;
}
#ifdef REFBOARD_TEST
bool run_save(SaveJob& j, bool final_save) {
    const auto r = run_save_result(j, final_save);
    return r == refcore::WriteResult::saved || r == refcore::WriteResult::obsolete_kept;
}
#endif
bool needs_save(Board& b, const std::wstring& path) {
    return b.loaded && !b.doc->previewing && !b.doc->library_blocked &&
        (b.doc->force_snapshot || b.content_version != b.saved_version || (is_project_path(path) &&
        (_wcsicmp(b.doc->library_path.c_str(), library::canonical(path).c_str()) ||
         ((b.doc->library_revision || !b.refs.empty() || !b.doc->library_supersedes.empty()) && b.doc->library_identity != library::identity(path)))));
}
void work_queue(const std::wstring* path, const DocRefs* loading = nullptr, uint64_t cutoff_seq = UINT64_MAX);
refcore::LoadCompletion finish_load(std::shared_ptr<DocRefs> doc, const std::wstring& path,
                                    const refcore::OwnerToken& authority = {},
                                    bool has_expected_epoch = false, uint64_t expected_epoch = 0) {
    const bool project = is_project_path(path);
    std::wstring canonical_path, canon_error;
    bool canon_ok = true;
    if (project) {
        try { canonical_path = library::canonical(path); }
        catch (const std::exception& e) { canon_ok = false; canon_error = library::message(e); }
    }

    std::vector<std::unique_ptr<RefImage>> items;
    int fw = 0, fh = 0;
    Stored st;
    Read result = Read::missing;
    library::Record record, target;
    bool migrated = false;
    std::wstring error, recovery_hint;
    uint64_t committed_time = 0;
    bool committed = false;

    uintptr_t view_obj_snapshot = 0;
    size_t start_refs_count = 0;
    size_t view_count_hint = 1;
    HWND notice_hwnd = nullptr;

    std::wstring prepared_held_file;
    uint64_t prepared_held_bytes = 0;
    FILETIME prepared_held_written{};
    std::wstring prepared_saved_path;
    FILETIME prepared_doc_written{};
    bool has_doc_written = false;
    std::wstring prepared_new_id, prepared_branch_id, prepared_bind_canon;
    std::vector<HWND> changed_hwnds;

    refcore::BarrierLoadSteps ops;
    ops.locked = [](const std::function<void()>& f) { std::lock_guard<std::recursive_mutex> g(boards_lock); f(); };
    ops.settle = [&](uint64_t cutoff_seq) {
        if (project && canon_ok) work_queue(&canonical_path, doc.get(), cutoff_seq);
    };
    ops.for_each_live_producer = [&](const refcore::LiveProducerVisitor& visit) {
        enumerate_live_producers_locked(visit);
    };
    ops.read = [&](bool first_save) {
        if (project && !canon_ok) { error = canon_error; result = Read::retry; return; }
        try {
            if (project) {
                target = library::resolve(path);
                if (!first_save) record = target;
                committed = !record.id.empty();
                committed_time = record.time;
            }
            if (record.id.empty() && project && !first_save) {
                const auto canonical = canonical_path, identity = library::identity(canonical);
                library::Record candidate; bool ambiguous = false; uint64_t candidate_base = 0;
                // The journal's generation must agree with what the library holds for its ID (refcore::journal_replay_base):
                // a new branch replays from 0, an untitled document's first save from its committed generation N.
                std::map<std::wstring, std::pair<uint64_t, bool>> known; bool listed = false;
                for (const auto& r : library::recovery_records()) if (!identity.empty() && r.identity == identity && !_wcsicmp(r.path.c_str(), canonical.c_str())) {
                    if (!listed) { for (const auto& e : library::list(false, false)) known[e.id] = {e.revision, e.path.empty()}; listed = true; }
                    refcore::JournalCandidate c; c.journal_revision = r.revision;
                    if (auto it = known.find(r.id); it != known.end()) { c.library_has_id = true; c.library_revision = it->second.first; c.library_untitled = it->second.second; }
                    uint64_t base = 0; if (!refcore::journal_replay_base(c, &base)) continue;
                    if (!candidate.id.empty() && (candidate.id != r.id || candidate.refs != r.refs)) ambiguous = true;
                    else { candidate = r; candidate_base = base; }
                }
                if (!ambiguous && !candidate.id.empty()) { record = std::move(candidate); record.revision = candidate_base; migrated = true; }
            }
            if (!record.id.empty()) {
                library::Bytes journal; bool ambiguous = false;
                for (const auto& r : library::recovery_records()) if (r.id == record.id && r.revision == record.revision + 1 && r.identity == record.identity && !_wcsicmp(r.path.c_str(), record.path.c_str())) {
                    if (!journal.empty() && journal != r.refs) ambiguous = true; else journal = r.refs;
                }
                if (!ambiguous && !journal.empty()) { record.refs = std::move(journal); migrated = true; }
                library::consume(record.refs, [&](const std::wstring& p) { result = read_file(p, &items, &fw, &fh, &st); });
            } else if (project && !first_save) {
                bool known = false;
                for (const auto& r : library::list(false, false)) if (!_wcsicmp(r.path.c_str(), canonical_path.c_str())) known = true;
                if (!known) { result = read_file(sidecar(path), &items, &fw, &fh, &st); migrated = result == Read::ok; }
            }
        } catch (const std::exception& e) { error = library::message(e); result = Read::retry; }
    };
    ops.find_recovery = [&] {
        if (!project || !canon_ok) return;
        try {
            for (const auto& recovery : library::recovery_records())
                if (!_wcsicmp(recovery.path.c_str(), canonical_path.c_str()) && !(committed && recovery.time <= committed_time)) {
                    recovery_hint = recovery.file;
                    break;
                }
        } catch (const std::exception&) {
            if (error.empty()) error = L"恢复副本暂时无法读取，请查看资料库状态。";
        }
    };
    ops.verify_identity = [&] {
        if (!project) return true;
        if (!canon_ok) return false;
        try {
            const std::wstring now_id = library::identity(canonical_path);
            if (!record.id.empty() && !record.identity.empty() && now_id != record.identity) return false;
            if (record.id.empty() && now_id.empty()) return false;
            return true;
        } catch (const std::exception& e) {
            error = library::message(e);
            return false;
        }
    };
    ops.prepare_apply = [&](bool /*first_save*/, Read r) -> bool {
        if (r == Read::damaged) {
            prepared_held_file = record.id.empty() ? sidecar(path) : std::wstring();
            prepared_held_bytes = 0;
            prepared_held_written = {};
            WIN32_FILE_ATTRIBUTE_DATA a{};
            if (!prepared_held_file.empty() && GetFileAttributesExW(prepared_held_file.c_str(), GetFileExInfoStandard, &a)) {
                prepared_held_bytes = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
                prepared_held_written = a.ftLastWriteTime;
            }
            return true;
        }
        if (r != Read::ok && r != Read::missing) return true;
        try {
            prepared_saved_path = path;
            has_doc_written = written_at(path, &prepared_doc_written);
            if (record.id.empty()) {
                prepared_new_id = library::new_id();
                prepared_branch_id = library::new_id();
                if (project) {
                    prepared_bind_canon = canonical_path;
                    if (library::identity(prepared_bind_canon).empty()) {
                        error = L"saved project is missing";
                        return false;
                    }
                }
            }
            for (auto& item : items) item->id = next_ref_id();
            if (!items.empty() && fw > 0 && fh > 0 && view_obj_snapshot != 0) {
                int doc_w = 0, doc_h = 0;
                bool got_size = false;
                auto query_size = [&] { got_size = sai::doc_size(sai::view_doc(view_obj_snapshot), &doc_w, &doc_h); };
                if (host_reads_on) host_reads_on(query_size);
                else query_size();
                if (got_size && (fw != doc_w || fh != doc_h)) {
                    auto scratch_doc = std::make_shared<DocRefs>();
                    scratch_doc->refs = std::move(items);
                    Board scratch_board(nullptr, 0, scratch_doc);
                    fit_to_canvas(scratch_board, fw, fh, doc_w, doc_h);
                    items = std::move(scratch_doc->refs);
                }
            }
            items.reserve(items.size() + start_refs_count);
            changed_hwnds.clear();
            changed_hwnds.reserve(view_count_hint + 8);
            return true;
        } catch (const std::exception& e) {
            error = library::message(e);
            return false;
        }
    };
    ops.live = [&] {
        Board* cur = board_of(doc.get());
        if (!cur) return false;
        notice_hwnd = cur->hwnd;
        view_obj_snapshot = cur->view_obj;
        start_refs_count = doc->refs.size();
        size_t views = 0;
        for (const auto& pair : boards) {
            if (pair.second->doc.get() == doc.get()) ++views;
        }
        view_count_hint = views ? views : 1;
        return true;
    };
    ops.now = [] { return GetTickCount(); };
    ops.new_id = library::new_id;
    ops.install_damaged_locked = [&] {
        doc->held_file.swap(prepared_held_file);
        doc->held_bytes = prepared_held_bytes;
        doc->held_written = prepared_held_written;
    };
    ops.install_missing_binding_locked = [&] {
        auto& d = *doc;
        const bool had_id = !d.library_id.empty();
        if (d.library_id.empty()) d.library_id.swap(prepared_new_id);
        if (!project) return;
        const bool changed = had_id && _wcsicmp(d.library_path.c_str(), prepared_bind_canon.c_str()) != 0;
        if (!d.library_path.empty() && _wcsicmp(d.library_path.c_str(), prepared_bind_canon.c_str()) != 0) {
            d.library_id.swap(prepared_branch_id);
            d.library_revision = 0;
            d.final_version = 0;
            d.library_supersedes.clear();
        }
        if (changed && !d.library_revision) d.library_needs_supersede = true;
        d.library_path.swap(prepared_bind_canon);
    };
    ops.install_prepared_locked = [&] {
        const size_t n = items.size();
        if (n > 0) {
            for (auto& existing : doc->refs) items.push_back(std::move(existing));
            doc->refs.swap(items);
            ++doc->version;
            for (const auto& pair : boards) {
                if (pair.second->doc.get() == doc.get() && changed_hwnds.size() < changed_hwnds.capacity()) {
                    changed_hwnds.push_back(pair.first);
                }
            }
        }
        doc->saved_path.swap(prepared_saved_path);
        doc->file_pos = doc->canvas_pos;
        if (has_doc_written) doc->doc_written = prepared_doc_written;
        doc->pending_rebind = false;
        doc->pending_rebind_path.clear();
        return n;
    };
    ops.notify_waiting = [&] { if (notice_hwnd) notify(notice_hwnd, NOTICE_WAITING, sidecar(path)); };
    ops.migrated_platform = [&](uint32_t at) {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        doc->edited_at = at;
    };
    ops.notify_recovery = [&] { if (notice_hwnd) notify(notice_hwnd, NOTICE_RECOVERY, recovery_hint); };
    ops.changed = [&] { for (HWND h : changed_hwnds) InvalidateRect(h, nullptr, FALSE); };
    ops.post_init = [&] { if (notice_hwnd) PostMessageW(notice_hwnd, WM_RB_INIT, 0, 0); };

    refcore::LoadTarget load_target;
    load_target.gate = &project_gate;
    load_target.doc_key = doc->doc_key;
    load_target.canonical_path = canon_ok ? canonical_path : std::wstring();
    load_target.project = project;
    load_target.authority = authority;
    load_target.has_expected_epoch = has_expected_epoch;
    load_target.expected_epoch = expected_epoch;

    refcore::LoadStateView state{
        persistence_view(*doc), doc->loading, doc->loaded, doc->load_held,
        doc->origin_observed, doc->origin_untitled, doc->load_backoff};
    refcore::LoadDataView data{
        {record.id, record.path, record.identity, record.supersedes, record.revision},
        {target.id, target.path, target.identity, target.supersedes, target.revision},
        result, migrated, error, recovery_hint};
    return refcore::load_with_barrier(load_target, state, data, ops);
}

bool load_due(const DocRefs& d) {
    if (d.load_held) {  // only a changed legacy file ends the hold by itself
        if (d.held_file.empty()) return false;
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!GetFileAttributesExW(d.held_file.c_str(), GetFileExInfoStandard, &a)) return not_there(GetLastError());
        return ((uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow) != d.held_bytes || CompareFileTime(&a.ftLastWriteTime, &d.held_written);
    }
    return refcore::load_due(d.load_backoff, GetTickCount());
}
// All queued jobs, or (settling, `path` given) only the finite cut (seq <= cutoff_seq) of EARLIER
// documents bound to that project, run before it is loaded again.
void work_queue(const std::wstring* path, const DocRefs* loading, uint64_t cutoff_seq) {
    std::wstring want;
    if (path) {
        try { want = library::canonical(*path); }
        catch (const std::exception&) { return; }
    }
    const refcore::QueueTarget target{path != nullptr, want, loading};
    refcore::settle_queue_pass(
        retries, retry_run, boards_lock, path != nullptr,
        [&](const SaveJob& j) {
            if (path != nullptr && j.ticket_seq > cutoff_seq) return false;
            return refcore::queue_targets(target, j.record.path, j.doc.get(),
                [](const std::wstring& a, const std::wstring& b) { return !_wcsicmp(a.c_str(), b.c_str()); });
        },
        [&](SaveJob& j) {
            try { return run_save_result(j, true); }
            catch (const std::exception&) { return refcore::WriteResult::failed; }
        },
        [&](SaveJob& j) { return kept_any(j); },
        [&](const SaveJob& j) {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            return j.doc && j.doc->library_blocked;
        },
        [&](const SaveJob& j) { retire_job_ticket(j); });
}
void notify_failure_once(const SaveJob& j) {
    HWND hwnd = nullptr;
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        if (auto* b = board_of(j.doc.get()); b && !b->doc->failure_notified) {
            b->doc->failure_notified = true;
            hwnd = b->hwnd;
        }
    }
    if (hwnd) notify(hwnd, NOTICE_RECOVERY, j.kept.file.empty() ? L"-" : j.kept.file);
}
// One pass. Each document is isolated: a path or identity failure of one board never stops the others,
// and every load marked `loading` here is either run or rolled back, whatever fails in between.
void sync_once() {
    struct Load { std::shared_ptr<DocRefs> doc; std::wstring path; uint64_t epoch; };
    std::vector<Load> loads;
    std::list<SaveJob> saves;
    std::vector<SaveJob> unbound;
    struct ReturnSaves {
        std::list<SaveJob>& jobs;
        ~ReturnSaves() {
            std::lock_guard<std::recursive_mutex> q(boards_lock);
            retries.splice(retries.end(), jobs);
        }
    } return_saves{saves};

    struct Rollback {
        std::vector<Load>& loads;
        size_t done = 0;
        ~Rollback() {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            for (size_t i = done; i < loads.size(); ++i) {
                if (loads[i].doc->loading && loads[i].doc->load_epoch == loads[i].epoch) {
                    loads[i].doc->loading = false;
                    // No allocating notification from an unwinding destructor; defer it to the next result.
                    if (refcore::load_aborted(loads[i].doc->load_backoff, GetTickCount()))
                        loads[i].doc->load_backoff.notified = false;
                }
            }
        }
    } rollback{loads};
    {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        std::vector<const DocRefs*> seen;
        for (auto& pair : boards) {
            Board& b = *pair.second;
            if (std::find(seen.begin(), seen.end(), b.doc.get()) != seen.end()) continue;
            seen.push_back(b.doc.get());
            if (refcore::recovery_pending(persistence_view(*b.doc))) continue;
            try {
                const auto path = sai::doc_path(sai::view_doc(b.view_obj));
                b.doc->path = path;
                if (!b.loaded) {
                    if (!b.doc->loading && !b.doc->library_blocked && load_due(*b.doc)) {
                        loads.push_back({b.doc, path, b.doc->load_epoch + 1});
                        b.doc->loading = true;
                        ++b.doc->load_epoch;
                    }
                    continue;
                }
                note_document_saved(b, path);
                if (is_project_path(path) && !b.doc->previewing && !b.doc->library_blocked) {
                    const auto canon = library::canonical(path);
                    const bool path_diff = _wcsicmp(b.doc->library_path.c_str(), canon.c_str()) != 0;
                    const bool id_diff = !path_diff &&
                        (b.doc->library_revision || !b.refs.empty() || !b.doc->library_supersedes.empty()) &&
                        b.doc->library_identity != library::identity(canon);
                    b.doc->pending_rebind = path_diff || id_diff;
                    b.doc->pending_rebind_path = b.doc->pending_rebind ? canon : std::wstring();
                } else {
                    b.doc->pending_rebind = false;
                    b.doc->pending_rebind_path.clear();
                }
                if (needs_save(b, path) && GetTickCount() - b.edited_at >= 800) {
                    std::list<SaveJob> slot(1);
                    capture_associated_into_locked(b, path, false, slot.front());
                    saves.splice(saves.end(), slot);
                }
            } catch (const std::exception& e) {
                if (!b.loaded || b.doc->previewing) continue;
                b.doc->library_error = L"当前作品位置无法关联参考资料（" + library::message(e) + L"）；参考已保留为恢复副本，请使用找回参考。";
                try { unbound.push_back(unbound_snapshot(b)); } catch (const std::exception&) {}
            }
        }
    }
    for (; rollback.done < loads.size(); ++rollback.done) {
        auto& l = loads[rollback.done];
        try {
            (void)finish_load(l.doc, l.path, {}, true, l.epoch);
        } catch (const std::exception& e) {
            bool tell = false;
            HWND hwnd = nullptr;
            {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                if (l.doc->load_epoch == l.epoch) {
                    if (l.doc->loading) {
                        l.doc->loading = false;
                        tell = refcore::load_aborted(l.doc->load_backoff, GetTickCount());
                        if (auto* b = board_of(l.doc.get())) hwnd = b->hwnd;
                    }
                    l.doc->library_error = library::message(e);
                }
            }
            if (tell && hwnd) notify(hwnd, NOTICE_WAITING, sidecar(l.path));
        }
    }
    for (auto it = saves.begin(); it != saves.end();) {
        auto result = refcore::WriteResult::failed;
        try { result = run_save_result(*it, false); }
        catch (const std::exception&) {}
        if (result == refcore::WriteResult::deferred) {
            auto keep = it++;
            std::lock_guard<std::recursive_mutex> q(boards_lock);
            retries.splice(retries.end(), saves, keep);
        } else if (result == refcore::WriteResult::saved || result == refcore::WriteResult::obsolete_kept) {
            it = saves.erase(it);
        } else {
            const bool kept = kept_any(*it);
            notify_failure_once(*it);
            if (kept) {
                retire_job_ticket(*it);
                it = saves.erase(it);
            } else {
                auto keep = it++;
                std::lock_guard<std::recursive_mutex> q(boards_lock);
                retries.splice(retries.end(), saves, keep);
            }
        }
    }
    for (auto& j : unbound) { keep_recovery(j); notify_failure_once(j); }
    work_queue(nullptr);
}

DWORD WINAPI persist_loop(void*) {
    for (;;) {
        Sleep(500);
#ifdef REFBOARD_PROBE
        if (probe_persist_paused) continue;
#endif
        try {
            sync_once();
        } catch (const std::exception&) {  // out of memory, say: next pass tries again
        }
    }
}

}  // namespace

#if defined(REFBOARD_PROBE) || defined(REFBOARD_TEST)
int probe_refs_load(const std::wstring& path, uint64_t* bytes) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a);
    *bytes = (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
    std::vector<std::unique_ptr<RefImage>> items;
    int w, h;
    Stored st;
    read_file(path, &items, &w, &h, &st);
    return int(items.size());
}
#endif
#ifdef REFBOARD_TEST
// tools/unit/refs_test.cpp: reading and writing without a running SAI.
bool test_capture_then_close(Board& b) {
    auto earlier=snapshot(b,b.doc->path);
    b.refs[0]->x-=100;++b.content_version;
    auto closing=snapshot(b,b.doc->path);
    return run_save(earlier,false)&&run_save(closing,true);
}
void test_sync() { sync_once(); }
size_t test_retries() { std::lock_guard<std::recursive_mutex> r(boards_lock); return retries.size(); }
void test_forget_retries() { std::lock_guard<std::recursive_mutex> r(boards_lock); retries.clear(); project_gate.reset(); }  // what exiting SAI does to the queue
bool test_same_file(const std::wstring& a, const std::wstring& b) { return same_file(a, b); }
// A background snapshot of `version` arriving late: true if it left the file alone.
bool test_late_snapshot(Board& b, const std::wstring& path, uint64_t version) {
    SaveJob j = snapshot(b, path);
    j.version = version;
    j.items.clear();  // writing this would delete the file
    return run_save(j, false);
}
int test_read(const std::wstring& path, std::vector<std::unique_ptr<RefImage>>* out, int* w, int* h, DocRefs::StoredFile* st) {
    return int(read_file(path, out, w, h, st));
}
bool test_write(const std::wstring& path, const std::vector<std::unique_ptr<RefImage>>& refs, int w, int h, DocRefs::StoredFile* st) {
    std::vector<Saved> items;
    for (auto& r : refs) {
        Edits e;
        e.rot = r->rot;
        memcpy(e.crop, r->crop, sizeof e.crop);
        e.flags = (r->flip_h ? 1 : 0) | (r->flip_v ? 2 : 0) | (r->locked ? 4 : 0) | (r->keep_low ? 8 : 0) | (r->fixed_size ? 32 : 0);
        e.opacity = r->opacity;
        items.push_back({r->x, r->y, r->scale, e, r->name, r->encoded});
    }
    return write_file(path, items, w, h, *st);
}
#endif

void retry_refs_load(Board& b) {
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    b.doc->load_held=false;refcore::load_retry_requested(b.doc->load_backoff);
}

void start_persistence() {
    if (HANDLE t = CreateThread(nullptr, 0, persist_loop, nullptr, 0, nullptr)) CloseHandle(t);
}
void decode_refs_snapshot(const std::vector<unsigned char>& bytes,std::vector<std::unique_ptr<RefImage>>* out,int* w,int* h) {
    library::consume(bytes,[&](const std::wstring& p){Stored st;
        if(read_file(p,out,w,h,&st)!=Read::ok){out->clear();throw std::runtime_error("reference snapshot incomplete or resources unavailable");}});
}
void validate_refs_snapshot(const std::vector<unsigned char>& bytes) {
    std::vector<std::unique_ptr<RefImage>> refs;int w,h;decode_refs_snapshot(bytes,&refs,&w,&h);
}

// The document's path while its objects still exist. Read from SAI's memory, so believed only if it
// is the path we knew or a file that is really there: a save-as moments ago makes a new file.
thread_local std::function<void(const std::function<void()>&)> host_reads_on;
// The caller must not hold boards_lock: on a management worker the read waits for the UI thread.
static std::wstring closing_path(Board& b) {
    uintptr_t view;std::wstring known;
    {std::lock_guard<std::recursive_mutex> g(boards_lock);view=b.view_obj;known=b.doc->path;}
    std::wstring live;auto read=[&]{live=sai::doc_path(sai::view_doc(view));};
    if(host_reads_on)host_reads_on(read);else read();
    if (!live.empty() && (live == known || GetFileAttributesW(live.c_str()) != INVALID_FILE_ATTRIBUTES)) return live;
    return known;
}

#ifdef REFBOARD_PROBE
std::wstring probe_closing_path;
#endif

refcore::ProjectGate& refs_project_gate() { return project_gate; }

// Closing always preserves untitled and exported-image boards in user data.
void with_refs_writer(const std::function<void()>& work) {
    std::lock_guard<std::mutex> writer(write_lock);
    work();
}
// A pending snapshot is independent user recovery, not an association/replay journal.
SaveJob independent_snapshot(Board& b) { SaveJob j; j.version = b.content_version; capture_items(b, j); return j; }
bool keep_pending_snapshot(SaveJob& j, std::wstring* problem) {
    try {
        j.record.id = library::new_id();
        j.record.revision = 1;
        j.journal = true;
        const auto kept = keep_recovery(j);
        if (problem) *problem = kept == refcore::Kept::none ? L"-" : j.kept.file;
    } catch (const std::exception&) {
        if (problem) *problem = j.kept.file.empty() ? L"-" : j.kept.file;
    }
    return false;  // existing close/management warning: manually findable, never auto-bound success
}
bool flush_refs(Board& b, std::wstring* problem, uint64_t* close_epoch, const refcore::OwnerToken& authority,
                refcore::FlushOutcome* outcome) {
    auto set_outcome = [&](refcore::FlushOutcome o) { if (outcome) *outcome = o; };
    // On the actual canvas UI thread, never wait for/load/decode an earlier board, and never take R or W.
    // The close journal is registered under S before I/O, streamed now, and spliced to retries via a pre-allocated node.
    if (GetWindowThreadProcessId(b.hwnd, nullptr) == GetCurrentThreadId()) {
        std::list<SaveJob> slot(1);
        SaveJob& closing = slot.front();
        bool kept = false;
        bool stale_board = false;
        bool registered = false;
        struct EnsureQueued {
            std::list<SaveJob>& slot;
            bool& registered;
            ~EnsureQueued() {
                if (registered && !slot.empty()) {
                    std::lock_guard<std::recursive_mutex> g(boards_lock);
                    retries.splice(retries.end(), slot);
                }
            }
        } ensure_queued{slot, registered};

        refcore::CloseState s;
        refcore::ClosePlan plan;
        try {
            std::wstring raw_path, path, identity;
            plan = refcore::prepare_ui_close(s, [&] {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                stale_board = board_of(b.doc.get()) == nullptr;
                s.pending_recovery = refcore::recovery_pending(persistence_view(*b.doc), authority);
                if (s.pending_recovery) {
                    refcore::request_recovery_cancel(persistence_view(*b.doc));
                    closing = independent_snapshot(b);
                } else {
                    closing = unbound_snapshot(b);  // capture before every host/path query
                }
                s.loaded = b.loaded && !b.doc->loading;
                s.unsaved = b.content_version != b.saved_version || b.doc->force_snapshot;
                s.had_path = !b.doc->library_path.empty();
                s.revision = b.doc->library_revision;
            }, [&] {
                if (s.pending_recovery || stale_board) return;
                raw_path = closing_path(b);
                s.project = is_project_path(raw_path);
                path = s.project ? library::canonical(raw_path) : raw_path;
                identity = s.project ? library::identity(path) : std::wstring();
                if (s.project && identity.empty()) throw std::runtime_error("saved project is missing");
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                s.same_binding = !s.project || (!_wcsicmp(path.c_str(), b.doc->library_path.c_str()) && identity == b.doc->library_identity);
                s.path_ok = true;
            });
            if (stale_board) {
                // Stale temporary Board after last view closed: never manufacture an associated ticket.
                closing.doc.reset();
                kept = kept_any(closing);
                if (problem) *problem = kept ? closing.kept.file : L"-";
                set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
                return false;
            }
            {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                if (board_of(b.doc.get()) == nullptr) {
                    stale_board = true;
                } else if (refcore::recovery_pending(persistence_view(*b.doc), authority)) {
                    s.pending_recovery = true;
                    refcore::request_recovery_cancel(persistence_view(*b.doc));
                    plan = refcore::plan_ui_close(s);
                }
            }
            if (stale_board) {
                closing.doc.reset();
                kept = kept_any(closing);
                if (problem) *problem = kept ? closing.kept.file : L"-";
                set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
                return false;
            }
            if (s.pending_recovery) {
                closing.doc.reset();
                set_outcome(refcore::FlushOutcome::deferred);
                return keep_pending_snapshot(closing, problem);
            }
            if (plan.action == refcore::CloseAction::nothing) {
                set_outcome(refcore::FlushOutcome::saved);
                return true;
            }
            if (plan.action != refcore::CloseAction::journal) {
                // A raw/partial board is independently findable and must never replace a binding.
                kept = kept_any(closing);
                if (problem) *problem = kept ? closing.kept.file : L"-";
                set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
                return false;
            }
            std::wstring prepared_new_id = plan.new_id ? library::new_id() : std::wstring();
            {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                // Reservation, liveness, binding mutation and JobTicket registration share this S critical section.
                if (board_of(b.doc.get()) == nullptr) {
                    stale_board = true;
                    closing.doc.reset();
                } else if (refcore::recovery_pending(persistence_view(*b.doc), authority)) {
                    s.pending_recovery = true;
                    refcore::request_recovery_cancel(persistence_view(*b.doc));
                    closing.doc.reset();
                } else {
                    closing.path = raw_path;
                    closing.record.path = s.project ? path : b.doc->library_path;
                    closing.record.identity = s.project ? identity : b.doc->library_identity;
                    closing.record.supersedes = plan.clear_supersedes ? std::wstring() : b.doc->library_supersedes;
                    if (plan.new_id) {
                        closing.record.id = prepared_new_id;
                        b.doc->library_id = closing.record.id;
                        b.doc->library_revision = 0;
                    }
                    if (plan.rebind_path) b.doc->library_path = path;
                    closing.resolve_supersede = plan.resolve_supersede;
                    closing.journal = plan.metadata_required;
                    closing.expected = plan.commit_expected;
                    closing.record.revision = plan.journal_revision;
                    b.doc->final_version = b.content_version;
                    const bool own = close_epoch && *close_epoch == b.doc->load_epoch;
                    ++b.doc->load_epoch;
                    if (own) *close_epoch = b.doc->load_epoch;
                    if (plan.queue_commit) {
                        register_job_ticket_locked(closing, true);
                        registered = true;
                    }
                }
            }
            if (stale_board) {
                kept = kept_any(closing);
                if (problem) *problem = kept ? closing.kept.file : L"-";
                set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
                return false;
            }
            if (s.pending_recovery) {
                set_outcome(refcore::FlushOutcome::deferred);
                return keep_pending_snapshot(closing, problem);
            }
            kept = keep_recovery(closing) == refcore::Kept::durable;
            if (problem) *problem = closing.kept.file.empty() ? L"-" : closing.kept.file;
        } catch (const std::exception&) {
            if (problem) *problem = closing.kept.file.empty() ? L"-" : closing.kept.file;
        }
        const bool has_kept_file = !closing.kept.file.empty();
        if (registered && !slot.empty()) {
            // Splice regardless of journal I/O result: if keep_recovery failed or threw, the registered
            // ticket stays unpaid and queued in retries (never dropped or retired).
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            retries.splice(retries.end(), slot);
        }
        if (!kept) {
            set_outcome(has_kept_file ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
            return false;
        }
        set_outcome(refcore::FlushOutcome::saved);
        return true;  // *problem still names the journal, for information only
    }

    // Non-UI flush_refs (management worker, flush_all_refs, unit tests).
    auto keep_independent_unbound = [&]() -> bool {
        SaveJob u;
        bool made = false;
        try {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            u = unbound_snapshot(b);
            made = true;
        } catch (const std::exception&) {}
        const bool kept = made && kept_any(u);
        if (problem) *problem = kept ? u.kept.file : L"-";
        return kept;
    };

    std::list<SaveJob> slot(1);
    bool have_registered_job = false;
    bool pending_copy = false;
    bool stale_board = false;
    struct EnsureNonUiQueued {
        std::list<SaveJob>& slot;
        bool& have_registered_job;
        ~EnsureNonUiQueued() {
            if (have_registered_job && !slot.empty()) {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                retries.splice(retries.end(), slot);
            }
        }
    } ensure_non_ui_queued{slot, have_registered_job};
    try {
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            if (refcore::recovery_pending(persistence_view(*b.doc), authority)) {
                slot.front() = independent_snapshot(b);
                pending_copy = true;
            } else if (board_of(b.doc.get()) == nullptr) {
                stale_board = true;
            }
        }
        if (pending_copy) {
            set_outcome(refcore::FlushOutcome::deferred);
            return keep_pending_snapshot(slot.front(), problem);
        }
        if (stale_board) {
            const bool kept = keep_independent_unbound();
            set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
            return false;
        }

        const std::wstring path = closing_path(b);
        bool held_due = false;
        {
            bool is_held = false;
            std::wstring hf;
            uint64_t hb = 0;
            FILETIME hw{};
            {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                is_held = b.doc->load_held;
                if (is_held) { hf = b.doc->held_file; hb = b.doc->held_bytes; hw = b.doc->held_written; }
            }
            if (is_held && !hf.empty()) {
                WIN32_FILE_ATTRIBUTE_DATA a{};
                if (!GetFileAttributesExW(hf.c_str(), GetFileExInfoStandard, &a)) held_due = not_there(GetLastError());
                else held_due = (((uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow) != hb || CompareFileTime(&a.ftLastWriteTime, &hw) != 0);
            }
        }

        bool load = false;
        bool already_loading = false;
        bool load_not_due = false;
        bool have_unbound = false;
        uint64_t load_epoch = 0;
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            if (refcore::recovery_pending(persistence_view(*b.doc), authority)) {
                slot.front() = independent_snapshot(b);
                pending_copy = true;
            } else if (board_of(b.doc.get()) == nullptr) {
                stale_board = true;
            } else {
                b.doc->path = path;
#ifdef REFBOARD_PROBE
                probe_closing_path = path;
#endif
                if (!b.loaded && !b.doc->library_blocked) {
                    if (b.doc->loading) {
                        already_loading = true;
                        slot.front() = unbound_snapshot(b);
                        have_unbound = true;
                    } else if (b.doc->load_held && !held_due) {
                        // Known damaged source held for manual recovery (not transient backoff):
                        // skip re-read without setting load_not_due so not_publishable keeps recovery copy.
                    } else if (!b.doc->load_held && !refcore::load_due(b.doc->load_backoff, GetTickCount())) {
                        load_not_due = true;
                        if (b.content_version != b.saved_version || b.doc->force_snapshot) {
                            slot.front() = unbound_snapshot(b);
                            have_unbound = true;
                        }
                    } else {
                        const uint64_t prev_epoch = b.doc->load_epoch;
                        b.doc->loading = true;
                        load_epoch = ++b.doc->load_epoch;
                        if (close_epoch && *close_epoch == prev_epoch) *close_epoch = load_epoch;
                        load = true;
                    }
                }
            }
        }
        if (pending_copy) {
            set_outcome(refcore::FlushOutcome::deferred);
            return keep_pending_snapshot(slot.front(), problem);
        }
        if (stale_board) {
            const bool kept = keep_independent_unbound();
            set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
            return false;
        }
        if (already_loading) {
            // An already running load owns its epoch. Preserve edits instead of waiting for it.
            if (have_unbound) keep_recovery(slot.front());
            if (problem) *problem = slot.front().kept.file.empty() ? L"-" : slot.front().kept.file;
            set_outcome(refcore::FlushOutcome::deferred);
            return false;
        }
        if (load_not_due) {
            if (have_unbound) {
                keep_recovery(slot.front());
                if (problem) *problem = slot.front().kept.file.empty() ? L"-" : slot.front().kept.file;
            } else if (problem) {
                *problem = L"-";
            }
            set_outcome(refcore::FlushOutcome::deferred);
            return false;
        }
        if (load) {
            struct LoadCleanup {
                std::shared_ptr<DocRefs> doc;
                uint64_t epoch;
                bool done = false;
                ~LoadCleanup() {
                    if (done) return;
                    std::lock_guard<std::recursive_mutex> g(boards_lock);
                    if (doc->load_epoch == epoch && doc->loading) {
                        doc->loading = false;
                        if (refcore::load_aborted(doc->load_backoff, GetTickCount()))
                            doc->load_backoff.notified = false;
                    }
                }
            } cleanup{b.doc, load_epoch};
            const auto completion = finish_load(b.doc, path, authority, true, load_epoch);
            cleanup.done = true;
            if (completion != refcore::LoadCompletion::ready) {
                const bool always_keep =
                    (completion == refcore::LoadCompletion::read_failed || completion == refcore::LoadCompletion::edited);
                bool capture_recovery = false;
                SaveJob u;
                {
                    std::lock_guard<std::recursive_mutex> g(boards_lock);
                    capture_recovery = always_keep || b.content_version != b.saved_version || b.doc->force_snapshot;
                    if (capture_recovery) u = unbound_snapshot(b);
                }
                bool kept = false;
                if (capture_recovery) {
                    kept = kept_any(u);
                    if (problem) *problem = kept ? u.kept.file : L"-";
                } else if (problem) {
                    *problem = L"-";
                }
                if (completion == refcore::LoadCompletion::deferred || completion == refcore::LoadCompletion::cancelled)
                    set_outcome(refcore::FlushOutcome::deferred);
                else if (completion == refcore::LoadCompletion::expired)
                    set_outcome(refcore::FlushOutcome::expired);
                else
                    set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
                return false;
            }
        }

        bool not_publishable = false;
        bool nothing_to_save = false;
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            if (refcore::recovery_pending(persistence_view(*b.doc), authority)) {
                slot.front() = independent_snapshot(b);
                pending_copy = true;
            } else if (board_of(b.doc.get()) == nullptr) {
                stale_board = true;
            } else if (b.doc->loading) {
                already_loading = true;
                slot.front() = unbound_snapshot(b);
            } else if (!b.loaded || b.doc->library_blocked) {
                not_publishable = true;
                slot.front() = unbound_snapshot(b);
            } else {
                note_document_saved(b, path);
                if (!needs_save(b, path)) {
                    nothing_to_save = true;
                } else {
                    capture_associated_into_locked(b, path, true, slot.front());
                    slot.front().recovery_owner = authority;
                    have_registered_job = true;
                }
            }
        }
        if (pending_copy) {
            set_outcome(refcore::FlushOutcome::deferred);
            return keep_pending_snapshot(slot.front(), problem);
        }
        if (stale_board) {
            const bool kept = keep_independent_unbound();
            set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
            return false;
        }
        if (already_loading) {
            keep_recovery(slot.front());
            if (problem) *problem = slot.front().kept.file.empty() ? L"-" : slot.front().kept.file;
            set_outcome(refcore::FlushOutcome::deferred);
            return false;
        }
        if (not_publishable) {
            const bool kept = kept_any(slot.front());
            if (problem) *problem = kept ? slot.front().kept.file : L"-";
            set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
            return false;
        }
        if (nothing_to_save) {
            set_outcome(refcore::FlushOutcome::saved);
            return true;
        }

        const auto res = run_save_result(slot.front(), true);
        if (res == refcore::WriteResult::saved || res == refcore::WriteResult::obsolete_kept) {
            have_registered_job = false;
            set_outcome(refcore::FlushOutcome::saved);
            return true;
        }
        if (res == refcore::WriteResult::deferred) {
            // Deferred: do NOT call keep_recovery and do NOT retire the ticket; splice original node to retries.
            {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                retries.splice(retries.end(), slot);
            }
            if (problem) *problem = L"-";
            set_outcome(refcore::FlushOutcome::deferred);
            return false;
        }
        // Failed: write recovery copy, keep ticket unretired, splice original node into retries.
        const bool kept = kept_any(slot.front());
        if (problem) *problem = slot.front().kept.file.empty() ? L"-" : slot.front().kept.file;
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            retries.splice(retries.end(), slot);
        }
        set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
        return false;
    } catch (const std::exception&) {}

    if (have_registered_job && !slot.empty()) {
        bool kept = false;
        try { kept = kept_any(slot.front()); } catch (const std::exception&) {}
        if (problem) *problem = slot.front().kept.file.empty() ? L"-" : slot.front().kept.file;
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            retries.splice(retries.end(), slot);
        }
        set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
    } else {
        // The path or identity failed before an associated snapshot/ticket existed: the board is still kept.
        const bool kept = keep_independent_unbound();
        set_outcome(kept ? refcore::FlushOutcome::failed_kept : refcore::FlushOutcome::failed_unkept);
    }
    return false;
}
bool flush_all_refs(std::wstring* problem) {
    struct Live {HWND hwnd;uintptr_t view;std::shared_ptr<DocRefs> doc;};std::vector<Live> docs;
    {std::lock_guard<std::recursive_mutex> g(boards_lock);
        for(const auto& pair:boards){const auto& b=*pair.second;
            if(std::any_of(docs.begin(),docs.end(),[&](const auto& v){return v.doc==b.doc;}))continue;
            if(b.doc->previewing){if(problem)*problem=L"请先完成所有文档的裁剪预览。";return false;}
            docs.push_back({b.hwnd,b.view_obj,b.doc});
        }
    }
    for(const auto& live:docs){ // owns DocRefs even if a view goes away; no borrowed Board pointer
        Board temporary(live.hwnd,live.view,live.doc);if(!flush_refs(temporary,problem))return false;
    }
    return true;
}
