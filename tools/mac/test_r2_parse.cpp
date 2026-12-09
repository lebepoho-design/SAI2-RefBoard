// R2: .refs row/record parsing in the shared production core (refcore::read_rows / read_record).
// The file bytes live in memory here; FakeFile is only the I/O adapter (the Windows product reads
// the same layout through HANDLEs in refsfile.cpp parse_file). Parsing, sharing and budgets under
// test are refcore.cpp's.
#include <atomic>
#include <cstdlib>
#include <new>
#include <set>
#include "mac_check.h"
#include "refcore.h"
#include "image_budget.h"

// ---- live/peak heap bytes through operator new (a real measurement of what parsing allocates)
static std::atomic<long long> g_live{0}, g_peak{0};
static void note(long long d) {
    long long now = g_live += d;
    long long p = g_peak.load();
    while (now > p && !g_peak.compare_exchange_weak(p, now)) {}
}
void* operator new(size_t n) {
    void* p = std::malloc(n + 16);
    if (!p) throw std::bad_alloc();
    *static_cast<size_t*>(p) = n;
    note((long long)n);
    return static_cast<char*>(p) + 16;
}
void operator delete(void* p) noexcept {
    if (!p) return;
    char* b = static_cast<char*>(p) - 16;
    note(-(long long)*reinterpret_cast<size_t*>(b));
    std::free(b);
}
void operator delete(void* p, size_t) noexcept { operator delete(p); }
void* operator new[](size_t n) { return operator new(n); }
void operator delete[](void* p) noexcept { operator delete(p); }
void operator delete[](void* p, size_t) noexcept { operator delete(p); }

using refcore::Bytes;
template <class T> static void put(Bytes& b, const T& v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    b.insert(b.end(), p, p + sizeof v);
}

struct FakeFile {
    Bytes data;
    int fills = 0;
    uint64_t filled = 0;
    refcore::RecordSource source() {
        refcore::RecordSource s;
        s.header = [this](uint64_t at, std::wstring* name, uint64_t* n, uint64_t* data_at) {
            if (at + 12 > data.size()) return false;
            uint32_t len;
            memcpy(&len, &data[at], 4);
            if (len > 4096 || at + 4 + len * 2ull + 8 > data.size()) return false;
            name->clear();
            for (uint32_t i = 0; i < len; ++i) {
                uint16_t c;
                memcpy(&c, &data[at + 4 + i * 2], 2);
                name->push_back(wchar_t(c));
            }
            memcpy(n, &data[at + 4 + len * 2], 8);
            *data_at = at + 12 + len * 2ull;
            return *data_at <= data.size() && *n <= data.size() - *data_at;
        };
        s.fill = [this](uint64_t pos, void* out, size_t n) {
            if (pos > data.size() || n > data.size() - pos) return false;
            ++fills;
            filled += n;
            if (n) memcpy(out, &data[pos], n);
            return true;
        };
        return s;
    }
    uint64_t add_record(const std::u16string& name, const Bytes& bytes) {
        if (data.size() < refcore::HEADER) data.resize(refcore::HEADER);
        const uint64_t at = data.size();
        put(data, uint32_t(name.size()));
        for (char16_t c : name) put(data, uint16_t(c));
        put(data, uint64_t(bytes.size()));
        data.insert(data.end(), bytes.begin(), bytes.end());
        return at;
    }
};

struct Row {
    double x, y, scale;
    uint64_t record;
    double rot;
    int32_t crop[4];
    uint32_t flags, opacity;
};
static Bytes table(const std::vector<Row>& rows, uint32_t version) {
    Bytes t;
    put(t, int32_t(800)); put(t, int32_t(600)); put(t, uint32_t(rows.size()));
    for (const Row& r : rows) {
        put(t, r.x); put(t, r.y); put(t, r.scale); put(t, r.record);
        if (version >= 4) {
            put(t, r.rot);
            for (int32_t c : r.crop) put(t, c);
            put(t, r.flags); put(t, r.opacity);
        }
    }
    return t;
}
static Bytes pattern(size_t n, uint8_t seed) {
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(seed + i * 131);
    return b;
}
static bool same_bytes(const refcore::Entry& e, const Bytes& want) {
    return refcore::entry_size(e) == want.size() && (want.empty() || !memcmp(refcore::entry_data(e), want.data(), want.size()));
}

static void characterization() {
    FakeFile f;
    const Bytes a = pattern(5, 1), b = pattern(3, 7);
    const uint64_t ra = f.add_record(u"a.png", a), rb = f.add_record(u"b.jpg", b);
    auto src = f.source();
    {
        refcore::ParseBudget budget;
        budget.limit = 1 << 20;
        std::vector<refcore::Entry> out;
        const Bytes t = table({{10, 20, 1.5, ra, 90, {1, 2, 3, 4}, 1 | 4, 128}, {-5, 6, 2, rb, 0, {0, 0, 0, 0}, 0, 255}, {7, 8, 0.5, ra, 45, {0, 0, 0, 0}, 32, 200}}, 4);
        const auto r = refcore::read_rows(t, 64, 4, budget, &out, src);
        CHECK("char: v4 rows parse ok", r == refcore::Rows::ok && out.size() == 3);
        CHECK("char: record bytes and names", out.size() == 3 && same_bytes(out[0], a) && same_bytes(out[1], b) && same_bytes(out[2], a) &&
                                                  out[0].name == L"a.png" && out[1].name == L"b.jpg" && out[2].name == L"a.png");
        CHECK("char: edits and place read", out.size() == 3 && out[0].x == 10 && out[0].y == 20 && out[0].scale == 1.5 && out[0].e.rot == 90 &&
                                                out[0].e.crop[3] == 4 && out[0].e.flags == 5 && out[0].e.opacity == 128 && out[2].e.flags == 32 &&
                                                out[2].record == ra);
    }
    {
        refcore::ParseBudget budget;
        budget.limit = 1 << 20;
        std::vector<refcore::Entry> out;
        const auto r = refcore::read_rows(table({{1, 2, 1, ra, 0, {0, 0, 0, 0}, 0, 0}}, 3), 32, 3, budget, &out, src);
        CHECK("char: v3 rows keep default edits", r == refcore::Rows::ok && out.size() == 1 && out[0].e.opacity == 255 && out[0].e.flags == 0);
    }
    auto invalid = [&](const Row& row, uint64_t limit) {
        refcore::ParseBudget budget;
        budget.limit = limit;
        std::vector<refcore::Entry> out;
        return refcore::read_rows(table({row}, 4), 64, 4, budget, &out, src) == refcore::Rows::invalid;
    };
    CHECK("char: record offset inside header is invalid", invalid({0, 0, 1, 8, 0, {0, 0, 0, 0}, 0, 255}, 1 << 20));
    CHECK("char: non-finite position is invalid", invalid({1.0 / 0.0, 0, 1, ra, 0, {0, 0, 0, 0}, 0, 255}, 1 << 20));
    CHECK("char: record past the end is invalid", invalid({0, 0, 1, f.data.size() + 4, 0, {0, 0, 0, 0}, 0, 255}, 1 << 20));
    CHECK("char: record over the byte limit is invalid", invalid({0, 0, 1, ra, 0, {0, 0, 0, 0}, 0, 255}, 4));
}

int main() {
    characterization();
    // 32 rows, one 2 MiB record: measure actual heap growth, not a theoretical GiB case.
    FakeFile f; const Bytes payload = pattern(2 << 20, 19);
    const auto rec = f.add_record(u"large.png", payload);
    std::vector<Row> rows(32, Row{0,0,1,rec,0,{0,0,0,0},0,255});
    const auto tb = table(rows,4);
    refcore::ParseBudget budget; budget.limit = 128 << 20;
    int admissions=0; budget.admit=[&](uint64_t){++admissions;return true;};
    std::vector<refcore::Entry> out;
    const auto start=g_live.load(); g_peak=start;
    const auto result=refcore::read_rows(tb,64,4,budget,&out,f.source());
    const auto peak=g_peak.load()-start;
    std::printf("MEASURE parse_peak_bytes=%lld unique_bytes=%llu admissions=%d\n", peak, (unsigned long long)budget.total, admissions);
    CHECK("R2 duplicate rows share one immutable encoding", result==refcore::Rows::ok && out.size()==32 &&
          refcore::entry_data(out.front())==refcore::entry_data(out.back()));
    CHECK("R2 allocation peak stays below two payloads", peak < 4*1024*1024);
    CHECK("R2 unique admission precedes allocation", admissions==1 && budget.total==payload.size() && f.fills==1);
    refcore::ParseBudget denied; denied.limit=128<<20; denied.admit=[](uint64_t){return false;};
    std::vector<refcore::Entry> rejected; const int fills=f.fills;
    CHECK("R2 denied budget does not allocate or read payload", refcore::read_rows(tb,64,4,denied,&rejected,f.source())==refcore::Rows::resource && f.fills==fills);
    {
        const auto before=image_memory::used();refcore::SharedBytes kept;
        {
            refcore::ParseBudget held;held.limit=128<<20;
            auto lease=std::make_shared<image_memory::Lease>();held.reservation=lease;
            held.admit=[lease](uint64_t n){return lease->resize(n);};
            std::vector<refcore::Entry> parsed;
            refcore::read_rows(tb,64,4,held,&parsed,f.source());kept=parsed.front().bytes;
        }
        CHECK("R2 encoded admission survives parser and entries", image_memory::used()==before+payload.size() && kept->back()==payload.back());
        kept.reset();CHECK("R2 encoded admission releases with final immutable owner",image_memory::used()==before);
    }
    return DONE();
}
