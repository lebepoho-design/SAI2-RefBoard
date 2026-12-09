#define wmain previous_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "library.h"
static void validate(const library::Bytes& blob) {
    library::consume(blob,[&](const std::wstring& p){std::vector<std::unique_ptr<RefImage>> v;int w,h;DocRefs::StoredFile st;
        if(test_read(p,&v,&w,&h,&st)!=OK)throw std::runtime_error("invalid full refs");});
}
int wmain(int argc,wchar_t** argv) {
    if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\library";
    auto project=fresh(L"portable.sai2");auto& b=open_board(project,false);add(b,-444);test_sync();test_sync();
    try {
        auto r=library::resolve(project);auto pack=dir+L"\\作品.rbpack";
        library::package(r,project,pack,[]{return true;});
        yes("single portable file created",exists(pack));
        auto imported=library::import_package(pack,dir+L"\\imported",validate);
        yes("import contains exact saved native bytes",load(imported)==load(project)&&!exists(imported+L".refs"));
        auto copy=library::resolve(imported);
        yes("import creates complete independent library association",!copy.id.empty()&&copy.id!=r.id&&copy.refs==r.refs);
        yes("existing target is never overwritten",[] (auto& p,auto& d){try{library::import_package(p,d,validate);}catch(...){return true;}return false;}(pack,dir));
        auto backup=dir+L"\\all.rbbackup";library::backup(backup,validate);
        yes("backup reports successful location",exists(backup)&&library::last_backup()==library::canonical(backup));
        auto count=library::list(true).size();auto n=library::restore(backup,validate);
        yes("restore retains current library and adds recovery snapshots",n==count&&library::list(true).size()==count+n&&library::resolve(project).id==r.id);
    }catch(const std::exception& e){printf("FAIL portable behavior: %s\n",e.what());++failed;}
    return failed?1:0;
}
