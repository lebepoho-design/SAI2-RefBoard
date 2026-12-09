// SAI's eyedropper sampler (sai::host->sample) runs for every pick, whatever triggers it: Alt,
// right click, the eyedropper tool or a custom shortcut. Off the canvas it finds nothing. When the
// picked doc point is on a reference image we answer with that image's pixel and queue SAI's own
// "apply picked color" step, so the user's eyedropper settings keep working on refs.
#include <windows.h>
#include <string.h>
#include "board.h"
#include "eyedropper.h"
#include "input.h"
#include "sai.h"

namespace {

const unsigned char PROLOGUE[14] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x30, 0x4c, 0x8b, 0x51, 0x60, 0x48, 0x8b, 0x51, 0x68};

using SampleFn = uint64_t (*)(void*);
SampleFn original;

template <class T> T field(const void* p, size_t off) {
    T v;
    memcpy(&v, static_cast<const char*>(p) + off, sizeof v);
    return v;
}

// 8-bit ARGB -> SAI's 16-bit Q14 RGBA (B low word, then G, R, A).
uint64_t to_q14(uint32_t argb) {
    auto q = [&](int shift) { return uint64_t((((argb >> shift) & 255) * 16384 + 127) / 255); };
    return q(0) | (q(8) << 16) | (q(16) << 32) | (q(24) << 48);
}

uint64_t hook_sample(void* ctx) {
    const uint16_t flags = field<uint16_t>(ctx, 0x72);
    auto* point = field<char*>(ctx, (flags & 0x100) ? 0xc0 : 0xc8);
    auto* request = field<char*>(ctx, 0x68);
    if (point && request) {
        const int x = field<int>(point, 0x10), y = field<int>(point, 0x14);
        uint32_t argb = 0;
        HWND picked_canvas = nullptr;
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            if (Board* b = board_for_pick(field<uintptr_t>(ctx, 0x60))) {
                // SAI's point is on the canvas; the refs lie where the window shows them.
                sai::View real, v;
                if (sai::read_view(b->view_obj, b->hwnd, &real) && b->ref_view(&v)) {
                    double cx, cy, fx, fy;
                    sai::to_client_d(real, x + 0.5, y + 0.5, &cx, &cy);
                    sai::to_doc(v, cx, cy, &fx, &fy);
                    if (b->pick_doc(v, fx, fy, &argb)) picked_canvas = b->hwnd;
                }
            }
        }
        if (picked_canvas) {
            const uint64_t px = to_q14(argb);
            memcpy(request + 8, &px, 8);
            reinterpret_cast<void (*)(void*, void*)>(sai::base + sai::host->post)(ctx, reinterpret_cast<void*>(sai::base + sai::host->apply_pick));
            const POINT pointer = pointer_pos();
            PostMessageW(picked_canvas, WM_RB_PICK_CURSOR, GetTickCount(), MAKELPARAM(pointer.x, pointer.y));
            return 1;
        }
    }
    return original(ctx);
}

}  // namespace

bool install_eyedropper_hook() {
    original = reinterpret_cast<SampleFn>(sai::inline_hook(sai::host->sample, PROLOGUE, sizeof PROLOGUE, reinterpret_cast<void*>(&hook_sample)));
    return original != nullptr;
}
