#pragma once
// Timing counters for the performance harness (tools/perf). Test builds only: in the release DLL
// every PERF_* macro compiles to nothing.
#ifdef REFBOARD_PROBE
#include <windows.h>
#include <stdint.h>
#include <atomic>

struct PerfCounter {
    std::atomic<uint64_t> count{0}, total_ns{0}, max_ns{0};
    void add(uint64_t ns) {
        ++count;
        total_ns += ns;
        for (uint64_t m = max_ns; ns > m && !max_ns.compare_exchange_weak(m, ns);) {}
    }
    void reset() { count = 0; total_ns = 0; max_ns = 0; }
};

struct PerfStats {
    PerfCounter compose;      // one SAI blit with refs composed in
    PerfCounter passthrough;  // blits handed straight to GDI (nothing of ours in the area)
    PerfCounter rebuild;      // refs re-rendered into the view cache
    PerfCounter drag_step;    // one mouse move while dragging refs
    PerfCounter canvas_track; // refs moved along with a canvas command
    PerfCounter refs_read;    // .refs read + decode
    PerfCounter refs_write;   // .refs write
    PerfCounter blit_dc;      // canvas frames that arrived via BitBlt (another plugin presenting)
    PerfCounter blit_stretch; // ... via StretchDIBits
    PerfCounter redraw_own;   // drag redraws composed from our own clean frame
    PerfCounter redraw_fallback;  // ... that had to ask SAI to repaint
    std::atomic<uint64_t> refs_read_bytes{0}, refs_write_bytes{0};
};
extern PerfStats perf;

inline uint64_t perf_now_ns() {
    static const double ns_per_tick = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1e9 / double(f.QuadPart); }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return uint64_t(double(t.QuadPart) * ns_per_tick);
}

struct PerfScope {
    PerfCounter& c;
    uint64_t t0 = perf_now_ns();
    ~PerfScope() { c.add(perf_now_ns() - t0); }
};

// Called from the SetDIBitsToDevice hook for every blit to a board (probe.cpp).
void perf_on_blit(HWND hwnd, bool full_view);

#define PERF_CAT2(a, b) a##b
#define PERF_CAT(a, b) PERF_CAT2(a, b)
#define PERF_SCOPE(counter) PerfScope PERF_CAT(perf_scope_, __LINE__){perf.counter}
#define PERF_ADD(counter, ns) perf.counter.add(ns)
#define PERF_BLIT(hwnd, full) perf_on_blit(hwnd, full)
#define PERF_BYTES(field, n) (perf.field += (n))
#else
#define PERF_SCOPE(counter)
#define PERF_ADD(counter, ns)
#define PERF_BLIT(hwnd, full)
#define PERF_BYTES(field, n)
#endif
