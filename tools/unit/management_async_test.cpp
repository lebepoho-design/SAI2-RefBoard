#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "management.h"
#include <thread>
#include <atomic>
static HANDLE release_io;static int pings=0;static bool changed_doc=false;
static LRESULT CALLBACK own_proc(HWND w,UINT m,WPARAM wp,LPARAM lp){if(m==WM_APP+7){++pings;changed_doc=true;SetEvent(release_io);return 0;}if(m==WM_APP+8){std::lock_guard<std::recursive_mutex> g(boards_lock);auto d=std::make_shared<DocRefs>();boards[w]=std::make_unique<Board>(w,2,d);SetEvent(release_io);return 0;}return DefWindowProcW(w,m,wp,lp);}
int wmain(int argc,wchar_t** argv){if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\lib";auto project=fresh(L"async.sai2");auto& b=open_board(project,true);add(b,-123);flush_refs(b);
 WNDCLASSW c{};c.lpfnWndProc=own_proc;c.lpszClassName=L"Refboard.OwnHidden.Async";c.hInstance=GetModuleHandleW(nullptr);RegisterClassW(&c);auto w=CreateWindowW(c.lpszClassName,L"hidden",WS_POPUP,0,0,300,200,nullptr,nullptr,c.hInstance,nullptr);
 boards[w]=std::make_unique<Board>(w,1,b.doc);
 release_io=CreateEventW(nullptr,TRUE,FALSE,nullptr);HANDLE entered=CreateEventW(nullptr,TRUE,FALSE,nullptr);bool validator_on_worker=false;
 auto ui=GetCurrentThreadId();std::thread send([&]{WaitForSingleObject(entered,5000);PostMessageW(w,WM_APP+7,0,0);});
 std::wstring error;const auto started=GetTickCount();bool ok=management_task(w,[&]{library::backup(dir+L"\\background.rbbackup",[&](const library::Bytes& bytes){validator_on_worker=GetCurrentThreadId()!=ui;SetEvent(entered);WaitForSingleObject(release_io,1200);validate_refs_snapshot(bytes);});},&error);
 send.join();MSG msg;while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE))DispatchMessageW(&msg);
 yes("actual backup validation runs off UI and own hidden window responds during IO",ok&&validator_on_worker&&pings==1&&changed_doc&&GetTickCount()-started<1000);
 ResetEvent(release_io);ResetEvent(entered);std::thread change([&]{WaitForSingleObject(entered,5000);PostMessageW(w,WM_APP+8,0,0);});
 ok=management_task(w,[&]{library::backup(dir+L"\\switch.rbbackup",[&](const library::Bytes& bytes){SetEvent(entered);WaitForSingleObject(release_io,1200);Sleep(100);validate_refs_snapshot(bytes);});},&error);change.join();
 yes("switching document in the same window cancels the old operation before publish",!ok&&GetFileAttributesW((dir+L"\\switch.rbbackup").c_str())==INVALID_FILE_ATTRIBUTES);
 // Closing/switching the owner during IO requests cancellation; no dangling Board/window pointer.
 ResetEvent(release_io);ResetEvent(entered);std::thread close([&]{WaitForSingleObject(entered,5000);PostMessageW(w,WM_CLOSE,0,0);Sleep(100);SetEvent(release_io);});
 ok=management_task(w,[&]{library::backup(dir+L"\\cancel.rbbackup",[&](const library::Bytes& bytes){SetEvent(entered);WaitForSingleObject(release_io,1200);validate_refs_snapshot(bytes);});},&error);close.join();
 yes("destroyed owner cancels before publish without a partial backup",!ok&&!error.empty()&&GetFileAttributesW((dir+L"\\cancel.rbbackup").c_str())==INVALID_FILE_ATTRIBUTES);
 if(IsWindow(w))DestroyWindow(w);CloseHandle(release_io);CloseHandle(entered);return failed?1:0;
}
