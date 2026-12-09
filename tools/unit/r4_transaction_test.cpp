// WRITTEN ONLY in Mac phase (NOT compiled or executed on Mac; pending Windows-phase execution):
// actual Windows management worker/UI pump + library CAS + cross-DocRefs load barrier integration.
#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "management.h"
extern std::function<void()> test_recovery_waiting_ui;
static HWND owned_window;
static std::wstring close_problem;
static bool close_returned=true;
static LRESULT CALLBACK own_proc(HWND w,UINT m,WPARAM wp,LPARAM lp){
 if(m==WM_APP+19){auto it=boards.find(w);if(it!=boards.end())close_returned=flush_refs(*it->second,&close_problem);return 0;}
 return DefWindowProcW(w,m,wp,lp);
}
static Board& attach(Board& b){auto n=std::move(boards[b.hwnd]);boards.erase(b.hwnd);n->hwnd=owned_window;auto* out=n.get();boards[owned_window]=std::move(n);return *out;}
// Helper for multi-DocRefs integration cases: opens an additional independent DocRefs on `path`
// without clearing existing entries in `boards`.
static Board& open_additional_board(HWND hwnd,uintptr_t view_id,const std::wstring& path,bool loaded){
 auto doc=std::make_shared<DocRefs>();
 doc->origin_observed=true;doc->origin_untitled=path.empty();
 doc->doc_w=host_w;doc->doc_h=host_h;
 host_path=path;
 auto& b=boards[hwnd];
 b=std::make_unique<Board>(hwnd,view_id,doc);
 b->loaded=loaded;
 b->saved_path=loaded?path:L"";
 b->edited_at=GetTickCount()-5000;
 return *b;
}
int wmain(int argc,wchar_t** argv){
 if(argc!=2)return 80;setvbuf(stdout,nullptr,_IONBF,0);dir=argv[1];library::test_root=dir+L"\\library";
 WNDCLASSW c{};c.lpfnWndProc=own_proc;c.lpszClassName=L"Refboard.Transaction.OwnHidden";c.hInstance=GetModuleHandleW(nullptr);RegisterClassW(&c);
 owned_window=CreateWindowW(c.lpszClassName,L"own transaction fixture",WS_POPUP,0,0,300,200,nullptr,nullptr,c.hInstance,nullptr);if(!owned_window)return 81;
 try{
  auto path=fresh(L"transaction.sai2");auto& seed=open_board(path,false);test_sync();add(seed,-111);flush_refs(seed);
  auto original=library::resolve(path);auto& b=attach(seed);auto doc=b.doc;
  test_recovery_waiting_ui=[&]{
   const auto committed=library::resolve(path);
   yes("waiting UI: normal shared writer defers",!test_late_snapshot(b,path,b.content_version));
   yes("waiting UI: library remains sole recovery commit",library::resolve(path).revision==committed.revision&&committed.revision==original.revision+1);
  };
  std::wstring error;bool ok=management_task(owned_window,[&]{recover_board(b,original.refs);},&error);
  yes("real management UI applies recovery without generation rollback",ok&&doc->library_revision==library::resolve(path).revision&&!doc->pending_recovery.owner);
  add(b,-222);yes("real subsequent flush succeeds",flush_refs(b)&&!doc->library_blocked);
  auto& reopened=open_board(path,false);test_sync();yes("independent DocRefs reads latest bytes/layout",reopened.refs.size()==2&&reopened.refs.back()->x==-222);
  auto& closing=attach(reopened);auto old_id=closing.doc->library_id;
  test_recovery_waiting_ui=[&]{SendMessageW(owned_window,WM_APP+19,0,0);};
  error.clear();ok=management_task(owned_window,[&]{recover_board(closing,original.refs);},&error);
  yes("pending UI close warns with exact independent durable file",!ok&&!close_returned&&!close_problem.empty()&&close_problem!=L"-"&&exists(close_problem)&&exists(close_problem+L".rbc"));
  bool independent=false;for(const auto& r:library::recovery_records())if(r.file==close_problem)independent=r.id!=old_id&&r.path.empty()&&r.identity.empty()&&r.supersedes.empty()&&r.revision==1;
  yes("pending close never guesses an original binding generation",independent&&!closing.doc->pending_recovery.owner);
  test_recovery_waiting_ui={};

  // ---------------------------------------------------------------------------
  // Added in Mac phase — NOT compiled or executed on Mac (pending Windows-phase
  // verification): cross-DocRefs load barrier, owner preflush Deferred cancel,
  // edited-blocked (!loaded && library_blocked), and load_held damaged protection.
  // ---------------------------------------------------------------------------

  // (i) Cross-DocRefs load barrier: A queued failed write + active RecoveryOwner
  //     defers B on the same path; once A cancels and settles N+1, B loads N+1
  //     and commits N+2 without CAS conflict.
  {
   boards.clear();test_forget_retries();test_fail_writes.clear();test_throw_saves=0;
   auto p_barrier=fresh(L"cross_doc_barrier.sai2");
   auto& a=open_board(p_barrier,false);test_sync();
   add(a,-301);
   yes("barrier win: A seeds revision N",flush_refs(a));
   const auto n_rev=library::resolve(p_barrier).revision;
   auto a_doc=a.doc;
   add(a,-302);
   test_throw_saves=1;
   std::wstring fail_prob;refcore::FlushOutcome fail_out=refcore::FlushOutcome::saved;
   const bool failed_a=flush_refs(a,&fail_prob,nullptr,{},&fail_out);
   test_throw_saves=0;
   const auto p_canon=library::canonical(p_barrier);
   size_t active_tickets=0;
   {std::lock_guard<std::recursive_mutex> g(boards_lock);active_tickets=refs_project_gate().active_tickets_for_path(p_canon);}
   yes("barrier win: failed A flush queues unretired ticket without CAS block",
       !failed_a&&!a_doc->library_blocked&&test_retries()==1&&active_tickets==1);

   auto a_owner=std::make_unique<refcore::RecoveryOwner>(
       persistence_view(*a_doc),
       [](const std::function<void()>& f){std::lock_guard<std::recursive_mutex> g(boards_lock);f();},
       [a_doc]{for(const auto& kv:boards)if(kv.second->doc==a_doc)return true;return false;},
       &refs_project_gate(),a_doc->doc_key,p_canon);

   auto& b_bar=open_additional_board(HWND(2),uintptr_t(2),p_barrier,false);
   auto b_doc=b_bar.doc;
   test_sync();
   yes("barrier win: B defers and stays unloaded while A ticket and RecoveryOwner remain",
       !b_doc->loaded&&!b_doc->loading&&b_doc->library_revision==0&&
       b_doc->load_backoff.tries==1&&test_retries()==1);

   a_owner->cancel();a_owner.reset();
   test_sync();
   if(!b_doc->loaded)test_sync();
   const auto after_a_rev=library::resolve(p_barrier).revision;
   yes("barrier win: A parked job settles N+1 and B subsequently loads N+1",
       test_retries()==0&&after_a_rev==n_rev+1&&
       b_doc->loaded&&b_doc->library_revision==n_rev+1&&
       b_doc->refs.size()==2&&b_doc->refs.back()->x==-302);

   add(b_bar,-303);
   refcore::FlushOutcome b_out=refcore::FlushOutcome::failed_unkept;
   yes("barrier win: loaded B edits and commits N+2 without CAS conflict",
       flush_refs(b_bar,nullptr,nullptr,{},&b_out)&&
       b_out==refcore::FlushOutcome::saved&&!b_doc->library_blocked&&
       b_doc->library_revision==n_rev+2&&library::resolve(p_barrier).revision==n_rev+2);
  }

  // (ii) Owner preflush FlushOutcome::deferred cancels recover_board (never branches)
  //      and non-UI flush_refs respects load_due backoff without mutating backoff state.
  {
   boards.clear();test_forget_retries();test_fail_writes.clear();test_throw_saves=0;
   auto p_def=fresh(L"preflush_deferred.sai2");
   auto& seed_def=open_board(p_def,false);test_sync();
   add(seed_def,-401);
   yes("preflush win: seed project",flush_refs(seed_def));
   const auto seed_rec=library::resolve(p_def);

   auto& bd=attach(open_board(p_def,false));auto bd_doc=bd.doc;
   bd_doc->load_held=false;
   bd_doc->load_backoff.tries=refcore::LOAD_FAST_TRIES;
   bd_doc->load_backoff.at=GetTickCount();
   const uint32_t saved_at=bd_doc->load_backoff.at;

   Board non_ui_temp(HWND(9),bd.view_obj,bd_doc);
   std::wstring prob;refcore::FlushOutcome out=refcore::FlushOutcome::saved;
   const bool ok_not_due=flush_refs(non_ui_temp,&prob,nullptr,{},&out);
   yes("preflush win: non-UI flush respects load_due and returns deferred without mutating backoff",
       !ok_not_due&&out==refcore::FlushOutcome::deferred&&!bd_doc->loaded&&
       bd_doc->load_backoff.tries==refcore::LOAD_FAST_TRIES&&bd_doc->load_backoff.at==saved_at);

   add(bd,-402);
   error.clear();
   ok=management_task(owned_window,[&]{recover_board(bd,seed_rec.refs);},&error);
   yes("preflush win: !load_due Deferred cancels recover_board without branching",
       !ok&&library::resolve(p_def).revision==seed_rec.revision&&
       library::resolve(p_def).id==seed_rec.id&&!bd_doc->pending_recovery.owner&&!bd_doc->loaded);

   refcore::load_retry_requested(bd_doc->load_backoff);
   bd_doc->loading=true;
   error.clear();
   ok=management_task(owned_window,[&]{recover_board(bd,seed_rec.refs);},&error);
   bd_doc->loading=false;
   yes("preflush win: loading==true Deferred cancels recover_board without branching",
       !ok&&library::resolve(p_def).revision==seed_rec.revision&&
       library::resolve(p_def).id==seed_rec.id&&!bd_doc->pending_recovery.owner&&!bd_doc->loaded);
  }

  // (iii) edited-blocked (!loaded && library_blocked) is never overwritten by a
  //       second finish_load, and load_held damaged boards are not misclassified
  //       as deferred so manual recover_board via branch still succeeds.
  {
   boards.clear();test_forget_retries();test_fail_writes.clear();test_throw_saves=0;
   auto p_ed=fresh(L"edited_blocked.sai2");
   auto& seed_ed=open_board(p_ed,false);test_sync();
   add(seed_ed,-501);
   yes("edited-blocked win: seed project",flush_refs(seed_ed));
   const auto ed_rec=library::resolve(p_ed);

   auto& be=open_board(p_ed,false);auto be_doc=be.doc;
   add(be,-502);
   be_doc->loaded=false;
   be_doc->library_blocked=true;
   be_doc->library_error=L"edited-during-load";
   std::wstring ed_prob;refcore::FlushOutcome ed_out=refcore::FlushOutcome::saved;
   const bool ed_ok=flush_refs(be,&ed_prob,nullptr,{},&ed_out);
   yes("edited-blocked win: non-UI flush preserves edit independently without reloading disk over it",
       !ed_ok&&ed_out==refcore::FlushOutcome::failed_kept&&
       !ed_prob.empty()&&ed_prob!=L"-"&&exists(ed_prob)&&
       !be_doc->loaded&&be_doc->library_blocked&&be_doc->library_error==L"edited-during-load"&&
       be.refs.size()==1&&be.refs[0]->x==-502);

   auto& be_attached=attach(be);
   test_recovery_waiting_ui=[&]{
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    add(be_attached,-503);
   };
   error.clear();
   ok=management_task(owned_window,[&]{recover_board(be_attached,ed_rec.refs);},&error);
   test_recovery_waiting_ui={};
   yes("edited-blocked win: post-commit edit cancels recover_board and keeps !loaded && library_blocked",
       !ok&&!be_doc->loaded&&be_doc->library_blocked&&be_doc->library_path.empty()&&
       !be_doc->pending_recovery.owner&&be_attached.refs.size()==2&&be_attached.refs.back()->x==-503);

   boards.clear();test_forget_retries();
   auto p_held=fresh(L"load_held_damaged.sai2");
   auto& seed_held=open_board(p_held,false);test_sync();
   add(seed_held,-601);
   yes("load-held win: seed project",flush_refs(seed_held));
   const auto held_rec=library::resolve(p_held);

   auto& bh=attach(open_board(p_held,false));auto bh_doc=bh.doc;
   bh_doc->load_held=true;
   bh_doc->held_file.clear();
   Board non_ui_held(HWND(10),bh.view_obj,bh_doc);
   std::wstring held_prob;refcore::FlushOutcome held_out=refcore::FlushOutcome::saved;
   const bool held_ok=flush_refs(non_ui_held,&held_prob,nullptr,{},&held_out);
   yes("load-held win: non-UI flush keeps recovery copy and does not misclassify as deferred",
       !held_ok&&held_out==refcore::FlushOutcome::failed_kept&&
       !held_prob.empty()&&held_prob!=L"-"&&exists(held_prob)&&
       !bh_doc->loaded&&bh_doc->load_held);

   error.clear();
   ok=management_task(owned_window,[&]{recover_board(bh,held_rec.refs);},&error);
   yes("load-held win: damaged held board still allows manual recover_board via branch",
       ok&&bh_doc->loaded&&bh.refs.size()==1&&bh.refs[0]->x==-601&&!bh_doc->pending_recovery.owner);
   yes("load-held win: recover_board clears load_held, held_file and load_backoff",
       !bh_doc->load_held&&bh_doc->held_file.empty()&&bh_doc->load_backoff.tries==0);
   yes("load-held win: recover_board binds project path and supersedes old record unambiguously",
       !_wcsicmp(bh_doc->library_path.c_str(),library::canonical(p_held).c_str())&&
       library::resolve(p_held).id==bh_doc->library_id);
   add(bh,-602);
   yes("load-held win: subsequent edit flush succeeds without CAS block",
       flush_refs(bh)&&!bh_doc->library_blocked);
   auto& bh_reopened=open_board(p_held,false);test_sync();
   yes("load-held win: reopen resolves unambiguously and loads both recovered and new refs",
       bh_reopened.doc->loaded&&!bh_reopened.doc->library_blocked&&
       bh_reopened.refs.size()==2&&bh_reopened.refs.back()->x==-602&&
       library::resolve(p_held).id==bh_reopened.doc->library_id);
  }
 }catch(const std::exception& e){printf("FAIL transaction fixture: %s\n",e.what());++failed;}
 test_recovery_waiting_ui={};boards.clear();test_forget_retries();DestroyWindow(owned_window);return failed?1:0;
}
