// r1 closeout: a close on the canvas UI thread (the durable close-journal path) must report success when
// the close is durably recorded, commit it to the library while the process lives, never announce an
// already-settled journal as an "unsaved recovery copy" on reopen, and keep the project binding when the
// document is currently an exported image. Real refsfile.cpp/library.cpp, own hidden windows only.
#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
extern int test_notice_count;
static Board& on_ui_window(Board& b,HWND w){auto node=std::move(boards[b.hwnd]);boards.erase(node->hwnd);node->hwnd=w;auto& out=*node;boards[w]=std::move(node);return out;}
int wmain(int argc,wchar_t** argv){
    if(argc!=2)return 80;setvbuf(stdout,nullptr,_IONBF,0);dir=argv[1];library::test_root=dir+L"\\lib";
    try{
        HWND w=CreateWindowW(L"STATIC",L"own hidden close settle",WS_POPUP,0,0,200,200,nullptr,nullptr,nullptr,nullptr);
        const auto p=fresh(L"settle.sai2");auto& first=open_board(p,false);test_sync();add(first,-100);test_sync();
        yes("fixture: project board committed once",lib_count(p)==1);
        auto& b=on_ui_window(first,w);add(b,-200);const auto before=lib_record(p).revision;
        std::wstring where;const bool ok=flush_refs(b,&where);printf("ui close ok=%d where=%ls\n",ok,where.c_str());
        yes("UI-thread close of an edited project reports the durable close as saved",ok);
        boards.clear();test_last_notice=-1;test_notice_count=0;test_sync();
        yes("the closed edit reaches the library while the process lives",lib_count(p)==2&&lib_record(p).revision==before+1);
        auto& again=open_board(p,false);test_sync();
        yes("reopen loads the closed edit exactly once",again.loaded&&again.refs.size()==2);
        printf("notices=%d last=%d text=%ls\n",test_notice_count,test_last_notice,test_last_notice_text.c_str());
        yes("a settled close journal is not announced as an unsaved recovery copy",test_notice_count==0);

        HWND w2=CreateWindowW(L"STATIC",L"own hidden export close",WS_POPUP,0,0,200,200,nullptr,nullptr,nullptr,nullptr);
        const auto q=fresh(L"exported.sai2");auto& e=open_board(q,false);test_sync();add(e,-300);add(e,-400);test_sync();
        const auto id=e.doc->library_id;const auto png=save(L"exported.png",{1,2,3});
        host_path=png;test_sync();
        auto& ui=on_ui_window(e,w2);ui.refs.pop_back();++ui.content_version;
        where.clear();const bool exported=flush_refs(ui,&where);printf("export close ok=%d where=%ls\n",exported,where.c_str());
        yes("closing an exported-image document keeps its project binding and reports success",exported&&ui.doc->library_id==id);
        boards.clear();test_sync();
        auto& back=open_board(q,false);test_sync();
        yes("the project reopens with the edit made after export, same ID, no PNG sidecar",back.loaded&&back.refs.size()==1&&back.doc->library_id==id&&!exists(png+L".refs"));
        DestroyWindow(w);DestroyWindow(w2);
    }catch(const std::exception& x){printf("FAIL close settle fixture: %s\n",x.what());++failed;}
    boards.clear();printf(failed?"%d failed\n":"all passed\n",failed);return failed?1:0;
}
