// The view beyond what SAI allows, on builds whose table has the addresses (others keep SAI's behavior).
//   Hand tool: SAI pans by what its scroll bars accept, which keeps the window's middle on the
//   canvas. pan_view itself has no limit, so what the scroll bars swallowed is passed on to it.
//   Rotation is SAI's own again (0.5.2): it turns around the middle of the window, which is where
//   one draws when zoomed in. 0.4.3 to 0.5.1 hooked set_rotation and put the canvas's middle back
//   after every step whenever it was in the window, so a zoomed-in drawing swung away from the
//   spot being worked on; users asked for SAI's behavior back. set_rotation is not hooked at all.
//   Refs need nothing from here: they follow SAI's real view (flat_view in refgeom.cpp).
// Nothing here may hold boards_lock while calling into SAI: SAI's painting threads hold its locks
// when they come through present() for boards_lock, so that order deadlocks.
#include <windows.h>
#include <string.h>
#include <algorithm>
#include <cmath>
#include "board.h"

namespace {

constexpr int MODE_HAND = 5;
const unsigned char HAND_PROLOGUE[] = {0x40, 0x56, 0x48, 0x83, 0xec, 0x20, 0x83, 0xb9, 0xc, 0x7, 0x0, 0x0, 0x5, 0x48, 0x8b, 0xf1};

using HandFn = void (*)(uintptr_t view);
using PanFn = void (*)(uintptr_t view, int dx, int dy, int flag);
HandFn hand_original;

template <class T> T field(uintptr_t at) { return *reinterpret_cast<T*>(at); }

// The view's window, if it is a canvas we know.
HWND canvas_of(uintptr_t view) {
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    const HWND hwnd = field<HWND>(view + 0x48);
    Board* b = board_for(hwnd);
    return b && b->view_obj == view ? hwnd : nullptr;
}

void pan_view(uintptr_t view, int dx, int dy) {
    reinterpret_cast<PanFn>(sai::base + sai::host->pan_view)(view, dx, dy, 0);
}

struct {
    bool fresh = true;
    int press_x = 0, press_y = 0;
    int done_x = 0, done_y = 0;  // moved on screen since the press
} hand;

void hook_hand(uintptr_t view) {
    sai::View before, after;
    const HWND hwnd = field<int>(view + 0x70c) == MODE_HAND ? canvas_of(view) : nullptr;
    if (!hwnd || !sai::read_view(view, hwnd, &before)) { hand_original(view); return; }
    const int press_x = field<int>(sai::base + sai::host->press_x), press_y = field<int>(sai::base + sai::host->press_y);
    if (hand.fresh || press_x != hand.press_x || press_y != hand.press_y) {
        hand = {};
        hand.fresh = false;
        hand.press_x = press_x;
        hand.press_y = press_y;
    }
    hand_original(view);
    if (!sai::read_view(view, hwnd, &after)) return;
    const double cx = before.center[0] - after.center[0], cy = before.center[1] - after.center[1];
    hand.done_x += sai::client_int(before.m[0] * cx + before.m[2] * cy);
    hand.done_y += sai::client_int(before.m[1] * cx + before.m[3] * cy);
    const int rest_x = int(field<double>(view + 0xc8)) - press_x - hand.done_x;
    const int rest_y = int(field<double>(view + 0xd0)) - press_y - hand.done_y;
    if (!rest_x && !rest_y) return;
    // Not to where nothing can be found again.
    const double reach = std::max(20000, 4 * std::max(after.doc_w, after.doc_h));
    double mx, my;
    sai::to_doc(after, after.half[0] - rest_x, after.half[1] - rest_y, &mx, &my);
    if (mx < -reach || my < -reach || mx > after.doc_w + reach || my > after.doc_h + reach) return;
    pan_view(view, rest_x, rest_y);
    hand.done_x += rest_x;
    hand.done_y += rest_y;
}

}  // namespace

void view_press() { hand.fresh = true; }

// Only the hand tool. Rotation is left to SAI: see the top of this file.
void install_view_hooks() {
    if (!sai::host->hand_drag) return;
    hand_original = reinterpret_cast<HandFn>(sai::inline_hook(sai::host->hand_drag, HAND_PROLOGUE, sizeof HAND_PROLOGUE, reinterpret_cast<void*>(&hook_hand)));
}
