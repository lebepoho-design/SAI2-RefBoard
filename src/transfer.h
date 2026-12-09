#pragma once
#include <windows.h>

constexpr UINT WM_RB_OPEN = WM_APP + 0x352;  // posted to a canvas: show the "add reference" dialog

void install_drop_hook(void* (*patch_iat)(const char*, const char*, void*));
void install_key_hook(DWORD ui_thread);  // WH_GETMESSAGE on SAI's UI thread
void allow_low_integrity_drops(HWND canvas);
void open_refs_dialog(HWND canvas);

#include <string>
std::string transfer_stats();  // debug counters for the probe
