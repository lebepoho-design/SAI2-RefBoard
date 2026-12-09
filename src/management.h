#pragma once
#include <windows.h>
#include <set>
#include <string>
#include <vector>
#include <functional>
#include "library.h"
struct Board;
constexpr int MANAGEMENT_BUTTON=0x6b01;
constexpr int MANAGEMENT_EXPORT=0x6b11,MANAGEMENT_IMPORT=0x6b12,MANAGEMENT_BACKUP=0x6b13,
              MANAGEMENT_RESTORE=0x6b14,MANAGEMENT_RECOVER=0x6b15,MANAGEMENT_STATUS=0x6b16,
              MANAGEMENT_MOVE=0x6b17,MANAGEMENT_PRUNE=0x6b18,MANAGEMENT_CLEAN_PREVIOUS=0x6b19;
void install_management(HWND);
void position_management(HWND);
HMENU management_menu();
bool is_management_command(int cmd);
void run_management_command(HWND canvas,int cmd);
void show_management(HWND);
void package_board(Board&,const std::wstring& destination,bool saved_confirmed);
void backup_references(Board&,const std::wstring& destination);
void recover_board(Board&,const std::vector<unsigned char>& encoded);
library::PruneStats prune_references(Board&,bool dry_run=false,const std::set<std::wstring>& only_ids={},bool clean_all_recoveries=false);
library::PruneStats delete_project_references(Board&,const std::vector<std::wstring>& record_files,const std::wstring& project_path={});
#ifdef REFBOARD_TEST
bool test_management_controls();
#endif

// Executes I/O on a controlled worker while the owning UI continues pumping messages.
bool management_task(HWND,const std::function<void()>&,std::wstring* error=nullptr);
