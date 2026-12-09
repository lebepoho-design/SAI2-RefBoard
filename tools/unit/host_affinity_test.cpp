// r1 closeout, item 7 check 1: during management tasks (package / backup / recover) SAI's host objects
// (sai::view_doc / sai::doc_path) are read only on the canvas UI thread (as a snapshot), never on the
// task's worker thread, where SAI could be changing the path or replacing the document at that moment.
// Real management_task + management.cpp + refsfile.cpp/library.cpp; own hidden window only.
#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "management.h"
int wmain(int argc,wchar_t** argv){
    if(argc!=2)return 80;setvbuf(stdout,nullptr,_IONBF,0);dir=argv[1];library::test_root=dir+L"\\lib";
    try{
        HWND w=CreateWindowW(L"STATIC",L"own hidden host affinity",WS_POPUP,0,0,300,200,nullptr,nullptr,nullptr,nullptr);
        const auto project=fresh(L"affinity.sai2");auto& a=open_board(project,false);test_sync();add(a,-50);test_sync();
        auto node=std::move(boards[HWND(1)]);boards.erase(HWND(1));node->hwnd=w;auto doc=node->doc;boards[w]=std::move(node);
        const auto chosen=library::resolve(project).refs;
        host_ui_thread=GetCurrentThreadId();
        std::wstring error;auto selected=std::make_unique<Board>(w,1,doc);const auto pack=dir+L"\\affinity.rbpack";
        host_reads_off_ui=0;bool ok=management_task(w,[&]{package_board(*selected,pack,true);},&error);
        printf("package ok=%d off_ui=%d error=%ls\n",ok,host_reads_off_ui.load(),error.c_str());
        yes("package task succeeds",ok&&exists(pack));
        yes("package task reads host objects only on the UI thread",host_reads_off_ui==0);
        error.clear();host_reads_off_ui=0;ok=management_task(w,[&]{backup_references(*selected,dir+L"\\affinity.rbbackup");},&error);
        printf("backup ok=%d off_ui=%d error=%ls\n",ok,host_reads_off_ui.load(),error.c_str());
        yes("backup task succeeds",ok&&exists(dir+L"\\affinity.rbbackup"));
        yes("backup task reads host objects only on the UI thread",host_reads_off_ui==0);
        error.clear();host_reads_off_ui=0;ok=management_task(w,[&]{recover_board(*selected,chosen);},&error);
        printf("recover ok=%d off_ui=%d error=%ls\n",ok,host_reads_off_ui.load(),error.c_str());
        yes("recover task succeeds",ok);
        yes("recover task reads host objects only on the UI thread",host_reads_off_ui==0);
        host_ui_thread=0;DestroyWindow(w);
    }catch(const std::exception& x){printf("FAIL host affinity fixture: %s\n",x.what());++failed;}
    boards.clear();printf(failed?"%d failed\n":"all passed\n",failed);return failed?1:0;
}
