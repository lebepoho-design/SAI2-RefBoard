#define wmain previous_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "library.h"
#include <windows.h>
#include <cstdio>
#include <vector>
#include "management.h"
int wmain(int argc,wchar_t** argv){
    if(argc<2)return 80;dir=argv[1];library::test_root=dir+L"\\library";
    if(argc==3){
        auto source=fresh(L"closing-source.sai2");auto& a=open_board(source,false);add(a,-50);test_sync();test_sync();auto bytes=library::resolve(source).refs;
        auto destination=fresh(L"closing-destination.sai2"),unrelated=fresh(L"unrelated.sai2");auto& target=open_board(destination,false);test_sync();auto address=uintptr_t(&target);
        test_during_decode=[&]{auto& replacement=open_board(unrelated,false);test_sync();printf("board_storage_reused=%d\n",uintptr_t(&replacement)==address);};
        bool rejected=false;try{recover_board(target,bytes);}catch(...){rejected=true;}return rejected&&library::resolve(unrelated).id.empty()?0:4;
    }
    HWND w=CreateWindowExW(0,L"STATIC",L"RefBoard management own hidden window",WS_POPUP,0,0,800,600,nullptr,nullptr,nullptr,nullptr);
    install_management(w);position_management(w);
    bool ok=GetDlgItem(w,MANAGEMENT_BUTTON)==nullptr;printf("%s canvas has no top-right management button\n",ok?"PASS":"FAIL");
    auto m=management_menu();const wchar_t* names[]={
        L"打包当前画稿和参考图（换电脑/发人用）",
        L"导入画稿和参考图打包文件",
        L"备份全部参考图（防丢失）",
        L"从备份文件恢复参考图",
        L"按作品查看历史并找回参考图…",
        L"查看参考图保存位置和占用空间",
        L"更改保存位置并搬迁参考图…",
        L"清理旧历史版本并释放空间…",
        L"清理搬家留下的旧资料库副本…",
    };
    for(int i=0;i<9;++i){wchar_t s[128]{};GetMenuStringW(m,i,s,128,MF_BYPOSITION);UINT id=GetMenuItemID(m,i);bool match=wcscmp(s,names[i])==0&&id==UINT(MANAGEMENT_EXPORT+i)&&is_management_command(int(id));printf("%s real Chinese management item %d\n",match?"PASS":"FAIL",i);ok&=match;}
    bool cmd_bounds=!is_management_command(0)&&!is_management_command(1)&&!is_management_command(20)&&!is_management_command(MANAGEMENT_EXPORT-1)&&!is_management_command(MANAGEMENT_CLEAN_PREVIOUS+1);
    printf("%s management command range is disjoint from ref menu commands\n",cmd_bounds?"PASS":"FAIL");ok&=cmd_bounds;
    run_management_command(w,0);
    DestroyMenu(m);DestroyWindow(w);
    yes("real hidden native path/list/cancel controls work",test_management_controls());
    wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);auto scratch=dir+L"\\closing-child";CreateDirectoryW(scratch.c_str(),nullptr);
    auto cmd=L"\""+std::wstring(exe)+L"\" \""+scratch+L"\" --closing";STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
    bool child=CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi);
    if(child){WaitForSingleObject(pi.hProcess,15000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}
    yes("actual decoder closing current board cancels recovery safely",child&&code==0);printf("closing_child_exit=%lu\n",code);
    auto p=fresh(L"action.sai2");auto& b=open_board(p,false);add(b,-555);test_sync();test_sync();auto r=library::resolve(p);
    try {
        bool denied=false;try{package_board(b,dir+L"\\denied.rbpack",false);}catch(...){denied=true;}
        yes("packaging requires explicit prior-save confirmation",denied&&!exists(dir+L"\\denied.rbpack"));
        package_board(b,dir+L"\\action.rbpack",true);yes("actual management action packages saved board",exists(dir+L"\\action.rbpack"));
        auto target=fresh(L"recover.sai2");auto& other=open_board(target,false);test_sync();
        package_board(other,dir+L"\\empty.rbpack",true);yes("empty board can really package through management action",exists(dir+L"\\empty.rbpack"));recover_board(other,r.refs);
        yes("recover action copies selected layout and original image bytes",other.refs.size()==1&&other.refs[0]->x==-555&&library::resolve(target).id!=r.id);
        yes("recovery source is retained",library::resolve(p).refs==r.refs);
        other.doc->previewing=true;bool stopped=false;try{recover_board(other,r.refs);}catch(...){stopped=true;}
        yes("recovery cannot replace a live crop preview",stopped&&other.doc->previewing);other.doc->previewing=false;
        add(other,-777);test_sync();test_sync();
        const auto dry=prune_references(other,true);
        const auto cleaned=prune_references(other,false);
        yes("prune_references flushes open boards and removes historical commits",
            dry.removed_commits>=1&&cleaned.removed_commits==dry.removed_commits&&library::resolve(target).revision>=2);
        bool open_refused=false;
        try{delete_project_references(other,{library::resolve(target).file},target);}catch(...){open_refused=true;}
        yes("delete_project_references refuses deleting an open project",open_refused&&!library::resolve(target).id.empty());
        const auto del_closed=delete_project_references(other,{library::resolve(p).file},p);
        yes("delete_project_references deletes a closed project cleanly",del_closed.removed_commits==1&&library::resolve(p).id.empty());
    }catch(const std::exception& e){printf("FAIL management behavior: %s\n",e.what());++failed;}
    return ok&&!failed?0:1;
}
