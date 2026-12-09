#define REFBOARD_IMAGE_FIXTURE_ONLY
#include "image_refs_test.cpp"
#include "library.h"
int wmain(int argc,wchar_t** argv){
    if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\library";
    auto p=sidecar_with(L"real-image.sai2",nullptr);auto& b=open_board(p,false);test_sync();test_sync();auto r=library::resolve(p);
    yes("real GDI+ image migrates to library",b.loaded&&b.refs.size()==1&&*b.refs[0]->encoded==bmp_bytes());
    try{
        auto pack=dir+L"\\real.rbpack";library::package(r,p,pack,[]{return true;});auto target=library::import_package(pack,dir+L"\\real-import",validate_refs_snapshot);
        auto& restored=open_board(target,false);test_sync();yes("portable import uses real GDI+ and exact encoded originals",restored.loaded&&restored.refs.size()==1&&*restored.refs[0]->encoded==bmp_bytes());
        fail_levels=true;bool rejected=false;try{library::import_package(pack,dir+L"\\resource-fail",validate_refs_snapshot);}catch(...){rejected=true;}
        yes("real decode resource fault is never empty import success",rejected&&!exists(dir+L"\\resource-fail"));
        rejected=false;try{library::backup(dir+L"\\resource-fail.rbbackup",validate_refs_snapshot);}catch(...){rejected=true;}
        yes("real decoder resource fault prevents successful backup",rejected&&!exists(dir+L"\\resource-fail.rbbackup"));fail_levels=false;
        yes("resource failures leave source and library intact",library::resolve(p).refs==r.refs&&load(p+L".refs").size()>32);
    }catch(const std::exception& e){printf("FAIL real image portable: %s\n",e.what());++failed;}
    return failed?1:0;
}
