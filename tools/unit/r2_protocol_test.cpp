// Mac r2 Windows integration additions. WRITTEN ONLY: no Windows build/run in the Mac stage.
// Real refsfile/library/management code, own hidden windows; image codec/host fixture only.
#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "management.h"
extern std::function<void()> test_save_snapshot_ready;
static Board& move_ui(Board& b,HWND w){
    auto node=std::move(boards[b.hwnd]);boards.erase(node->hwnd);node->hwnd=w;
    auto& out=*node;boards[w]=std::move(node);return out;
}
int wmain(int argc,wchar_t** argv){
    if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\lib";
    HWND w=CreateWindowW(L"STATIC",L"own hidden r2 tests",WS_POPUP,0,0,200,200,nullptr,nullptr,nullptr,nullptr);
    if(!w)return 81;
    try{
        const auto path=fresh(L"complete.sai2");auto& seed=open_board(path,false);test_sync();add(seed,-101);add(seed,-102);flush_refs(seed);
        const auto complete=library::resolve(path);
        auto& empty=move_ui(open_board(path,false),w);std::wstring where;
        yes("R3 unopened complete binding is retained",flush_refs(empty,&where));boards.clear();test_sync();
        yes("R3 close did not publish an empty binding",library::resolve(path).refs==complete.refs);
        auto& partial=move_ui(open_board(path,false),w);add(partial,-103);where.clear();
        yes("R3 partial edits report independent recovery",!flush_refs(partial,&where)&&!where.empty()&&where!=L"-");boards.clear();test_sync();
        yes("R3 partial edits never supersede original",library::resolve(path).refs==complete.refs);

        auto& bad=move_ui(open_board(L"",true),w);add(bad,-104);
        bad.doc->path=host_path=std::wstring(300,L'x')+L".sai2";where.clear();
        yes("R1 real UI branch keeps edits when canonical path rejects",!flush_refs(bad,&where)&&!where.empty()&&where!=L"-"&&exists(where));
        boards.clear();

        auto& meta=open_board(path,false);test_sync();add(meta,-105);auto& ui_meta=move_ui(meta,w);
        library::fail_point=3;where.clear();const bool ok=flush_refs(ui_meta,&where);library::fail_point=0;
        yes("R5 metadata publish failure is never durable success",!ok&&!where.empty()&&where!=L"-"&&exists(where)&&!exists(where+L".rbc"));
        boards.clear();test_forget_retries();

        auto& untitled=open_board(L"",false);test_sync();add(untitled,-106);flush_refs(untitled);add(untitled,-107);flush_refs(untitled);
        const auto id=untitled.doc->library_id;const auto n=untitled.doc->library_revision;
        host_path=fresh(L"first-save.sai2");auto first_path=host_path;auto& first=move_ui(untitled,w);where.clear();
        yes("R6 first save close journal is durable",flush_refs(first,&where));
        bool found=false;for(const auto& r:library::recovery_records())if(r.file==where)found=r.id==id&&r.revision==n+1;
        yes("R6 journal stores the actual N plus one",found&&n>=2);
        boards.clear();test_forget_retries();auto& reopened=open_board(first_path,false);test_sync();test_sync();
        yes("R6 replay retains ID and commits N plus one",reopened.loaded&&reopened.refs.size()==2&&reopened.doc->library_id==id&&reopened.doc->library_revision==n+1&&!reopened.doc->library_blocked);

        const auto original=library::resolve(path);auto& recover=open_board(path,false);test_sync();
        test_save_snapshot_ready=[&]{add(recover,-108);};recover.doc->force_snapshot=true;bool cancelled=false;
        try{recover_board(recover,original.refs);}catch(const std::exception&){cancelled=true;}
        yes("R4 edit during flush remains live and cancels apply",cancelled&&recover.refs.back()->x==-108);
        test_save_snapshot_ready={};boards.clear();

        auto& large=open_board(L"",true);add(large,-109);
        large.refs[0]->encoded=std::make_shared<const Bytes>(Bytes(2<<20,9));
        auto duplicate=ref(9);duplicate->encoded=large.refs[0]->encoded;duplicate->id=next_ref_id();large.refs.push_back(std::move(duplicate));++large.content_version;
        auto& large_ui=move_ui(large,w);where.clear();yes("R7 final multiMB close writes durable journal",flush_refs(large_ui,&where));
        yes("R7 metadata file contains no second full payload",load(where).size()>(2u<<20)&&load(where+L".rbc").size()<16384);
        std::vector<std::unique_ptr<RefImage>> rows;
        yes("R2 shared encoding enters actual writer and parser",read(where,&rows)==OK&&rows.size()==2&&rows[0]->encoded->size()==(2u<<20)&&rows[0]->encoded==rows[1]->encoded);
    }catch(const std::exception& e){library::fail_point=0;printf("FAIL r2 fixture: %s\n",e.what());++failed;}
    test_save_snapshot_ready={};boards.clear();test_forget_retries();DestroyWindow(w);return failed?1:0;
}
