// Real persistence loop, closing path, v4 writer/parser; only host/decode boundaries are synthetic.
#define wmain previous_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "library.h"
extern bool test_capture_then_close(Board&);
int wmain(int argc,wchar_t** argv) {
    if(argc<2)return 80;dir=argv[1];library::test_root=dir+L"\\library";
    if(argc==3) {
        bool found=false;for(auto& r:library::list())if(r.path.empty()) {
            library::consume(r.refs,[&](const std::wstring& p){std::vector<std::unique_ptr<RefImage>> v;int w,h;DocRefs::StoredFile st;
                found=test_read(p,&v,&w,&h,&st)==OK&&v.size()==1&&v[0]->x==-111;});
        }yes("new process really decodes untitled persisted snapshot",found);return failed?1:0;
    }
    const auto project=fresh(L"library.sai2");
    Board& b=open_board(project,false);add(b,-500);
    test_sync();test_sync();
    yes("default lifecycle does not write project sidecar",!exists(project+L".refs"));
    try {
        auto r=library::resolve(project);
        yes("default lifecycle commits complete encoded board",!r.id.empty()&&r.refs.size()>32&&b.saved_version==b.content_version);
        boards.clear();auto& again=open_board(project,false);test_sync();
        yes("real parser restores encoded refs and layout from library",again.loaded&&again.refs.size()==1&&again.refs[0]->x==-500&&again.refs[0]->rot==30&&again.refs[0]->opacity==128);
        again.refs[0]->x=-600;++again.content_version;
        yes("captured close snapshot survives earlier queued generation",test_capture_then_close(again));
        boards.clear();auto& closed=open_board(project,false);test_sync();
        yes("close interleave really persisted latest position",closed.refs.size()==1&&closed.refs[0]->x==-700);
        const auto legacy=fresh(L"legacy.sai2",2);const auto original=load(legacy+L".refs");
        auto& migrated=open_board(legacy,false);test_sync();test_sync();
        yes("legacy migration copies complete board to library",migrated.loaded&&migrated.refs.size()==2&&!library::resolve(legacy).id.empty());
        yes("legacy migration never changes original bytes",load(legacy+L".refs")==original);
        migrated.refs.clear();++migrated.content_version;yes("empty board is a committed tombstone",flush_refs(migrated));
        auto& empty=open_board(legacy,false);test_sync();
        yes("stale legacy refs cannot resurrect edited empty library",empty.loaded&&empty.refs.empty()&&load(legacy+L".refs")==original);
        auto& untitled=open_board(L"",false);add(untitled,-111);yes("close untitled commits rather than discards",flush_refs(untitled));
        auto temp_id=untitled.doc->library_id;
        wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);std::wstring cmd=L"\""+std::wstring(exe)+L"\" \""+dir+L"\" --read-untitled";
        STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
        bool started=CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi);
        if(started){WaitForSingleObject(pi.hProcess,10000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}
        yes("untitled reference survives actual process exit/reopen",started&&code==0);
        auto first=fresh(L"first-save.sai2");host_path=first;
        yes("first save immediately closed binds original temporary ID",flush_refs(untitled)&&library::resolve(first).id==temp_id&&!exists(first+L".refs"));
        auto fork=fresh(L"fork.sai2");host_path=fork;
        yes("save-as immediately closed creates independent branch",flush_refs(untitled)&&library::resolve(fork).id!=temp_id&&library::resolve(first).id==temp_id);
        const auto fork_id=untitled.doc->library_id;untitled.refs[0]->x=-222;++untitled.content_version;flush_refs(untitled);
        auto& original_board=open_board(first,false);test_sync();
        yes("save-as fork edits never mutate source board",original_board.refs.size()==1&&original_board.refs[0]->x==-111);
        auto exported=save(L"export.png",{1,2,3});host_path=exported;original_board.refs[0]->x=-333;++original_board.content_version;
        yes("PNG close persists library data with no PNG sidecar",flush_refs(original_board)&&!exists(exported+L".refs")&&original_board.doc->library_id==temp_id);
        host_path=fork;
        yes("explicit save-as to a known target establishes one current binding",flush_refs(original_board)&&library::resolve(fork).id==original_board.doc->library_id);
        auto live_id=original_board.doc->library_id;auto evidence=library::identity(fork);auto replacement=fresh(L"replacement.sai2");
        yes("synthetic host temporary replacement changes file evidence",MoveFileExW(replacement.c_str(),fork.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)&&library::identity(fork)!=evidence);
        test_sync();yes("active native replacement updates binding even without ref edits",library::resolve(fork).id==live_id);
        auto target=fresh(L"existing-first-save.sai2");auto& old=open_board(target,false);add(old,-10);test_sync();test_sync();auto old_id=library::resolve(target).id;
        auto& new_untitled=open_board(L"",false);add(new_untitled,-20);host_path=target;
        yes("first save immediately over known target forks instead of inheriting old refs",flush_refs(new_untitled)&&lib_count(target)==1&&new_untitled.refs.size()==1&&new_untitled.doc->library_id!=old_id);
    }catch(const std::exception& e){printf("FAIL lifecycle: %s\n",e.what());++failed;}
    return failed?1:0;
}
