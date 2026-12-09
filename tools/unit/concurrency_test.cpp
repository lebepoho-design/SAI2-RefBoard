#define wmain previous_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "management.h"
int wmain(int argc,wchar_t** argv){
    if(argc<2)return 80;dir=argv[1];library::test_root=dir+L"\\library";auto project=dir+L"\\instance.sai2";
    if(argc==3){
        auto& child=open_board(project,false);test_sync();save(L"ready",{1});
        int wait=0;while(!exists(dir+L"\\go")&&wait++<500)Sleep(20);if(wait>=500)return 81;
        child.refs[0]->x=-999;++child.content_version;std::wstring copy;
        bool rejected=!flush_refs(child,&copy)&&exists(copy);return rejected?0:2;
    }
    fresh(L"instance.sai2");auto& b=open_board(project,false);add(b,-777);test_sync();test_sync();
    auto before=lib_record(project).revision;
    auto sibling=std::make_unique<Board>(HWND(2),1,b.doc);boards[HWND(2)]=std::move(sibling);add(b,-600);test_sync();
    yes("same-file multiview shares one commit per edit",lib_record(project).revision==before+1&&boards[HWND(2)]->refs.size()==2);
    boards.erase(HWND(1));auto& live=*boards[HWND(2)];yes("closing one view cannot lose shared refs",flush_refs(live)&&lib_count(project)==2);
    wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);auto cmd=L"\""+std::wstring(exe)+L"\" \""+dir+L"\" --stale";STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};
    bool started=CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi);int wait=0;while(!exists(dir+L"\\ready")&&wait++<500)Sleep(20);
    yes("real second instance loaded prior generation",started&&wait<500);
    live.refs[0]->x=-888;++live.content_version;yes("first instance commits newer board",flush_refs(live));save(L"go",{1});DWORD code=999;
    if(started){WaitForSingleObject(pi.hProcess,15000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}
    yes("stale second instance refuses overwrite and keeps recovery",code==0&&!library::recovery_records().empty());
    auto current=lib_record(project);auto& again=open_board(project,false);test_sync();yes("newer first-instance board survives stale process close",again.refs.size()==2&&again.refs[0]->x==-888);
    auto& raced=open_board(project,false);test_during_decode=[&]{add(raced,-123);};test_sync();
    yes("editing during actual decode is retained and blocks stale load",raced.doc->library_blocked&&raced.refs.size()==1&&raced.refs[0]->x==-123&&lib_record(project).refs==current.refs);
    try {recover_board(raced,current.refs);yes("explicit recovery resolves load-edit conflict without data loss",raced.refs.size()==2&&!raced.doc->library_blocked&&lib_record(project).id==raced.doc->library_id);}
    catch(const std::exception& e){printf("FAIL recovery after race: %s\n",e.what());++failed;}
    return failed?1:0;
}
