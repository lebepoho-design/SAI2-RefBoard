// Ref pixel memory: the level chain (full size, then halvings) and a budget for it.
// A ref only needs its fine levels while it is shown large. When the fine levels of all refs
// together exceed the budget, those of refs not drawn for a while are dropped; drawing one again
// at a size that needs them shows the next coarser level and queues a background decode from the
// stored image bytes, then repaints. Levels up to 1024 px on the long side are always kept, so
// every ref can be drawn at any time. Images with transparency are never trimmed: their original
// pixels must stay exact for color picking.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <new>
#include <thread>
#include "board.h"
#include "image_budget.h"

#ifdef REFBOARD_TEST
int test_reload_start_failures=0,test_reload_queue_failures=0;
#endif
namespace {

constexpr int PREVIEW_SIDE = 1024;
constexpr DWORD IDLE_MS = 3000;  // not drawn for this long: may be trimmed
std::atomic<int64_t> fine_total{0};

struct Reload {
    int id;
    std::wstring name;
    std::shared_ptr<const std::vector<uint8_t>> bytes;
};
std::mutex queue_lock;
std::condition_variable queue_cv;
std::deque<Reload> queue;

RefImage* find_ref(int id) {
    for (auto& [h, b] : boards)
        if (RefImage* r = b->find(id)) return r;
    return nullptr;
}

// Decode dropped fine levels again, one image at a time, off the UI thread.
void reload_loop() {
    for (;;) {
        Reload job;
        {
            std::unique_lock<std::mutex> g(queue_lock);
            queue_cv.wait(g, [] { return !queue.empty(); });
            job = std::move(queue.front());
            queue.pop_front();
        }
        std::string err;
        std::unique_ptr<RefImage> fresh;
        try{fresh=decode_image(job.bytes,job.name,&err);}
        catch(const std::exception&){} // allocation/codec refusal is retryable, never escapes the worker
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        RefImage* r = find_ref(job.id);
        if (!r) continue;
        r->reloading = false;
        if (!fresh || fresh->levels.size() != r->levels.size()) continue;
        // Moving levels between the two keeps the total; fresh's destructor subtracts what it keeps.
        for (int k = 0, keep = r->preview_level(); k < keep; ++k)
            if (!r->levels[k].bits) std::swap(r->levels[k], fresh->levels[k]);
        const auto moved=r->fine_bytes()-r->fine_accounted;
        if(r->memory&&fresh->memory)fresh->memory->transfer_to(*r->memory,moved);
        fresh->fine_accounted-=moved;r->fine_accounted+=moved;
        r->used = GetTickCount();
        for (auto& [h, b] : boards)
            if (b->find(job.id)) { b->changed(); break; }  // all views of that document
    }
}

void request_reload(RefImage& r) {
    if (r.reloading || !r.encoded) return;
    r.reloading = true;
    try {
    static std::once_flag started;
    std::call_once(started, [] {
#ifdef REFBOARD_TEST
        if(test_reload_start_failures>0){--test_reload_start_failures;throw std::bad_alloc();}
#endif
        std::thread(reload_loop).detach(); });
    {
        std::lock_guard<std::mutex> g(queue_lock);
#ifdef REFBOARD_TEST
        if(test_reload_queue_failures>0){--test_reload_queue_failures;throw std::bad_alloc();}
#endif
        queue.push_back({r.id, r.name, r.encoded});
    }
    queue_cv.notify_one();
    }catch(const std::exception&){r.reloading=false;}
}

size_t level_bytes(const Level& l) { return l.bits ? size_t(l.w) * l.h * 4 : 0; }

}  // namespace

RefImage::~RefImage() {
    fine_total -= int64_t(fine_accounted);
}

int RefImage::preview_level() const {
    for (size_t k = 0; k < levels.size(); ++k)
        if (std::max(levels[k].w, levels[k].h) <= PREVIEW_SIDE) return int(k);
    return levels.empty() ? 0 : int(levels.size()) - 1;
}

size_t RefImage::fine_bytes() const {
    if (!argb.empty()) return 0;  // never trimmed, not counted
    size_t n = 0;
    for (int k = 0, keep = preview_level(); k < keep; ++k) n += level_bytes(levels[k]);
    return n;
}

void RefImage::drop_fine() {
    if (!argb.empty()) return;
    const auto removed=fine_bytes();
    fine_total -= int64_t(fine_accounted);fine_accounted=0;
    if(memory)memory->resize(memory->bytes-removed);
    for (int k = 0, keep = preview_level(); k < keep; ++k) {
        levels[k].bits.reset();
    }
}

const Level& RefImage::source_for(double screen_scale) {
    static const Level none;
    if (levels.empty()) return none;
    size_t k = 0;
    while (screen_scale * 2 <= 1 && k + 1 < levels.size()) {
        screen_scale *= 2;
        ++k;
    }
    if (int(k) < preview_level()) used = GetTickCount();
    if (levels[k].bits) return levels[k];
    request_reload(*this);
    for (size_t j = k + 1; j < levels.size(); ++j)
        if (levels[j].bits) return levels[j];
    return none;
}

// Box-filter halvings down to 16 px. Called once per decode, off the UI thread when loading.
bool build_levels(RefImage& r) {
    bool ok = true;
    while (ok) {
        const Level& s = r.levels.back();
        if (s.w / 2 < 16 || s.h / 2 < 16) break;
        Level d;
        d.w = s.w / 2;
        d.h = s.h / 2;
        d.bits.reset(new (std::nothrow) uint32_t[size_t(d.w) * d.h]);
        if (!d.bits) { ok = false; break; }
        for (int y = 0; y < d.h; ++y) {
            const uint32_t* a = s.bits.get() + size_t(2 * y) * s.w;
            const uint32_t* b = a + s.w;
            uint32_t* o = d.bits.get() + size_t(y) * d.w;
            for (int x = 0; x < d.w; ++x) {
                const uint32_t p = a[2 * x], q = a[2 * x + 1], m = b[2 * x], n = b[2 * x + 1];
                auto avg = [&](int sh) { return ((((p >> sh) & 255) + ((q >> sh) & 255) + ((m >> sh) & 255) + ((n >> sh) & 255) + 2) / 4) << sh; };
                o[x] = 0xff000000u | avg(16) | avg(8) | avg(0);
            }
        }
        r.levels.push_back(std::move(d));
    }
    r.fine_accounted=r.fine_bytes();
    fine_total += int64_t(r.fine_accounted);  // what the destructor will subtract
    return ok;
}

size_t ref_memory_budget() {
    MEMORYSTATUSEX ms{sizeof ms};
    GlobalMemoryStatusEx(&ms);
    return std::clamp<uint64_t>(ms.ullTotalPhys / 8, 1ull << 30, 6ull << 30);
}

size_t ref_memory_used() { return size_t(std::max<int64_t>(0, fine_total)); }

void loaded_ref(RefImage& r) {
    if (ref_memory_used() > ref_memory_budget()) r.drop_fine();
}

void trim_ref_memory() {
    const size_t budget = ref_memory_budget();
    if (ref_memory_used() <= budget) return;
    const DWORD now = GetTickCount();
    std::vector<RefImage*> idle;
    for (auto& [h, b] : boards)
        for (auto& r : b->refs)
            if (r->fine_bytes() && !r->reloading && now - r->used > IDLE_MS &&
                std::find(idle.begin(), idle.end(), r.get()) == idle.end())
                idle.push_back(r.get());
    std::sort(idle.begin(), idle.end(), [](RefImage* a, RefImage* b) { return a->used < b->used; });
    for (RefImage* r : idle) {
        if (ref_memory_used() <= budget * 85 / 100) break;
        r->drop_fine();
    }
}
