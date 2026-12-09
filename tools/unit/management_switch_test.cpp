// r1 closeout, item 7 check: while a "找回参考" task decodes on its worker, the same window really switches to
// another document (the Board and DocRefs in `boards` are replaced and the old Board is destroyed on the UI
// thread). The task must not apply to the new document, not touch the old board, not publish to the library,
// and must not use the destroyed Board. A control run without the switch must apply normally.
#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "management.h"
static std::shared_ptr<DocRefs> replacement;static bool switched=false;
static LRESULT CALLBACK own_proc(HWND w,UINT m,WPARAM wp,LPARAM lp){
    if(m==WM_APP+8){std::lock_guard<std::recursive_mutex> g(boards_lock);replacement=std::make_shared<DocRefs>();replacement->doc_w=1600;replacement->doc_h=1000;
        boards[w]=std::make_unique<Board>(w,2,replacement);boards[w]->loaded=true;switched=GetCurrentThreadId()==GetWindowThreadProcessId(w,nullptr);return 0;}
    return DefWindowProcW(w,m,wp,lp);
}
static Board& move_to(HWND w){auto node=std::move(boards[HWND(1)]);boards.erase(HWND(1));node->hwnd=w;auto& out=*node;boards[w]=std::move(node);return out;}
int wmain(int argc,wchar_t** argv){
    if(argc!=2)return 80;setvbuf(stdout,nullptr,_IONBF,0);dir=argv[1];library::test_root=dir+L"\\lib";
    try{
        WNDCLASSW c{};c.lpfnWndProc=own_proc;c.lpszClassName=L"Refboard.OwnHidden.Switch";c.hInstance=GetModuleHandleW(nullptr);RegisterClassW(&c);
        HWND owner=CreateWindowW(c.lpszClassName,L"own hidden switch",WS_POPUP,0,0,300,200,nullptr,nullptr,c.hInstance,nullptr);
        const auto source=fresh(L"source.sai2");auto& s=open_board(source,false);test_sync();add(s,-11);add(s,-12);test_sync();const auto chosen=library::resolve(source).refs;
        const auto project=fresh(L"switch.sai2");auto& a=open_board(project,false);test_sync();add(a,-500);test_sync();
        const auto before=library::resolve(project);std::weak_ptr<DocRefs> old_doc=a.doc;auto kept_alive=a.doc;move_to(owner);  // the document object outlives its replaced Board
        auto selected=std::make_unique<Board>(owner,1,old_doc.lock());
        test_during_decode=[&]{PostMessageW(owner,WM_APP+8,0,0);Sleep(400);};
        std::wstring error;bool ok=management_task(owner,[&]{recover_board(*selected,chosen);},&error);selected.reset();
        printf("switch task ok=%d error=%ls\n",ok,error.c_str());
        yes("real document switch in the same window during decode cancels the recovery",!ok&&!error.empty()&&switched);
        {std::lock_guard<std::recursive_mutex> g(boards_lock);
            yes("the new document is not given the old operation's result or binding",boards[owner]->doc==replacement&&replacement->refs.empty()&&replacement->library_id.empty()&&!replacement->library_revision);}
        auto old=old_doc.lock();printf("old doc alive=%d refs=%zu\n",bool(old),old?old->refs.size():0);
        yes("the old document's board is untouched",old&&old->refs.size()==1&&old->refs[0]->x==-500);
        const auto after=library::resolve(project);
        yes("nothing is published for the switched-away document",after.revision==before.revision&&after.refs==before.refs);

        // Control: the same task without a switch applies to the live board.
        const auto other=fresh(L"control.sai2");auto& k=open_board(other,false);test_sync();add(k,-700);test_sync();auto control_doc=k.doc;
        {std::lock_guard<std::recursive_mutex> g(boards_lock);boards.erase(owner);}move_to(owner);
        auto chosen_control=std::make_unique<Board>(owner,1,control_doc);test_during_decode={};error.clear();
        ok=management_task(owner,[&]{recover_board(*chosen_control,chosen);},&error);
        printf("control task ok=%d error=%ls\n",ok,error.c_str());
        yes("control: without a switch the recovery applies to the live board and commits",ok&&control_doc->refs.size()==2&&library::resolve(other).revision>1);
        DestroyWindow(owner);
    }catch(const std::exception& x){printf("FAIL switch fixture: %s\n",x.what());++failed;}
    boards.clear();printf(failed?"%d failed\n":"all passed\n",failed);return failed?1:0;
}
