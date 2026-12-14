// Actual canvas_proc and management button, created from a worker like real discover().
// Pump only this process's own hidden windows. No SAI, desktop input or visible dialog.
#define REFBOARD_REAL_MANAGEMENT
#define REFBOARD_REAL_LOAD
#define main original_interaction_suite
#include "interaction_test.cpp"
#undef main
namespace sai {uintptr_t base;const Host* host;
bool doc_size(uintptr_t,int* w,int* h){*w=1600;*h=1000;return true;}
bool safe_read(uintptr_t,void*,size_t){return false;}
void* inline_hook(uintptr_t,const unsigned char*,size_t,void*){return nullptr;}
void* inline_hook_at(void*,const unsigned char*,size_t,void*){return nullptr;}}
void loaded_ref(RefImage&){}
std::unique_ptr<RefImage> decode_image(refcore::SharedBytes bytes,const std::wstring& name,std::string*){auto r=std::make_unique<RefImage>();r->w=10;r->h=10;r->name=name;r->encoded=std::move(bytes);return r;}
std::unique_ptr<RefImage> decode_image(std::vector<uint8_t> bytes,const std::wstring& name,std::string* err){return decode_image(std::make_shared<const std::vector<uint8_t>>(std::move(bytes)),name,err);}

DWORD WINAPI discover_input(void* arg){install_input(HWND(arg));return 0;}
int wmain(){
    HWND window=CreateWindowExW(0,L"STATIC",L"RefBoard input management own hidden",WS_POPUP,0,0,800,600,nullptr,nullptr,nullptr,nullptr);
    HANDLE worker=CreateThread(nullptr,0,discover_input,window,0,nullptr);DWORD start=GetTickCount();
    for(;;){MSG msg;while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE))DispatchMessageW(&msg);if(WaitForSingleObject(worker,1)==WAIT_OBJECT_0)break;if(GetTickCount()-start>5000)break;}
    CloseHandle(worker);MSG msg;while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE))DispatchMessageW(&msg);
    SendMessageW(window,WM_SIZE,0,MAKELPARAM(800,600));
    HWND button=GetDlgItem(window,MANAGEMENT_BUTTON);
    check("worker discovery subclasses canvas cleanly without creating top-right button",GetPropW(window,PROP)!=nullptr&&button==nullptr);
    HMENU menu=management_menu();
    check("management submenu exposes all 9 commands cleanly",menu&&GetMenuItemCount(menu)==9&&is_management_command(MANAGEMENT_EXPORT)&&is_management_command(MANAGEMENT_CLEAN_PREVIOUS)&&!is_management_command(1));
    if(menu)DestroyMenu(menu);
    run_management_command(window,0);
    DestroyWindow(window);return failures?1:0;
}
