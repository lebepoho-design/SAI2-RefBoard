#pragma once
#include <windows.h>

// Subclass a canvas window so clicks and drags on reference images never reach SAI.
void install_input(HWND canvas);
// Keyboard / pointer state, overridable by the probe for tests (posted messages change neither).
constexpr UINT WM_RB_MENU = WM_APP + 0x353;  // posted to a canvas: wParam = ref whose "..." was clicked
constexpr UINT WM_RB_NOTICE = WM_APP + 0x355;  // posted to a canvas: lParam = new std::wstring, a damaged file's name
constexpr UINT WM_RB_INIT = WM_APP + 0x357; // discovery worker asks the canvas UI thread to create controls
constexpr UINT WM_RB_PICK_CURSOR = WM_APP + 0x358; // successful host pick: timestamp and screen position
void refresh_ref_cursor();  // update the hovered canvas after an Alt key transition
bool start_crop(struct Board& b, int id);  // crop mode for one ref; Enter applies, Esc cancels
bool crop_active();
void cancel_crop(struct Board& b);  // any crop being edited on this view is dropped
bool crop_key(int vk);  // true when the key belonged to crop mode; boards_lock held
void show_ref_menu(HWND canvas, int id);
void run_ref_command(struct Board& b, int cmd);  // the menu's commands, on the selected refs
bool key_held(int vk);
POINT pointer_pos();  // screen coordinates
void set_sim_keys(int mask);              // 1 = Ctrl, 2 = Shift, 0 = real keyboard
void set_sim_pointer(const POINT* p);     // nullptr = real pointer
