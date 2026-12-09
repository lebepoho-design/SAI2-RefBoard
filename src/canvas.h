#pragma once
#include <stddef.h>
#include <vector>
struct Board;
struct Placement;

// Move refs along when SAI changes the document size (canvas size, image size, crop, rotate),
// including undo / redo of those. Call once at load.
bool install_canvas_hook();
// Check a board's document size and move its refs if it changed. UI thread, boards_lock held.
void sync_canvas(Board& b);
// Ref placements as they would be at canvas history position `pos` (SIZE_MAX: now), with the
// document size there. Used to save refs matching the document as last saved.
std::vector<Placement> placements_at(Board& b, size_t pos, int* w, int* h);
// Refs stored against a w0 x h0 document that now is w1 x h1, for an unknown reason: keep refs
// off the canvas next to the same edges, artwork assumed centered.
void fit_to_canvas(Board& b, int w0, int h0, int w1, int h1);
