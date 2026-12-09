#define wmain previous_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "management.h"
int wmain(int argc,wchar_t** argv){if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\library";
    host_paths[1]=fresh(L"one.sai2");host_paths[2]=fresh(L"two.sai2");
    for(uintptr_t i:{1,2}){auto d=std::make_shared<DocRefs>();d->doc_w=1600;d->doc_h=1000;boards[HWND(i)]=std::make_unique<Board>(HWND(i),i,d);}
    test_sync();add(*boards[HWND(1)],-111);add(*boards[HWND(2)],-222);
    try{auto backup=dir+L"\\live.rbbackup";backup_references(*boards[HWND(1)],backup);
        library::test_root=dir+L"\\restored";auto count=library::restore(backup,validate_refs_snapshot);auto all=library::list();
        yes("whole-library backup flushes both live documents before export",count==2&&all.size()==2);
    }catch(const std::exception& e){printf("FAIL live backup: %s\n",e.what());++failed;}return failed?1:0;}
