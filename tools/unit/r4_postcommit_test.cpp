#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "management.h"
extern std::function<void()> test_recovery_committed;
int wmain(int argc,wchar_t** argv){
 if(argc<2)return 80;setvbuf(stdout,nullptr,_IONBF,0);dir=argv[1];library::test_root=dir+L"\\lib";
 try{
  if(argc==3){
   auto& b=open_board(dir+L"\\live.sai2",false);test_sync();
   yes("independent process reopens latest edit bytes and layout",b.loaded&&b.refs.size()==2&&b.refs.back()->x==-222&&*b.refs.back()->encoded==Bytes({9,1,2,3})&&!b.doc->library_blocked);
   return failed?1:0;
  }
  auto p=fresh(L"live.sai2");auto& b=open_board(p,false);test_sync();add(b,-111);
  yes("real initial flush",flush_refs(b));auto before=library::resolve(p);bool injected=false;
  test_recovery_committed=[&]{auto disk=library::resolve(p);injected=disk.revision==before.revision+1;add(b,-222);};
  bool cancelled=false;try{recover_board(b,before.refs);}catch(const std::exception& e){cancelled=true;printf("CANCEL=%s\n",e.what());}
  yes("real commit published before edit injection",injected);
  yes("post-commit cancellation preserves live dirty edit",cancelled&&b.refs.size()==2&&b.refs.back()->x==-222&&b.content_version!=b.saved_version);
  auto disk=library::resolve(p);
  printf("GEN disk=%llu memory=%llu\n",(unsigned long long)disk.revision,(unsigned long long)b.doc->library_revision);
  yes("cancelled successful commit settled in live binding",b.doc->library_revision==disk.revision);
  auto ok=flush_refs(b);
  yes("real next flush succeeds without CAS block",ok&&!b.doc->library_blocked);
  auto latest=library::resolve(p);
  yes("latest library holds new edit and next generation",latest.revision==disk.revision+1&&latest.refs!=before.refs&&b.doc->library_revision==latest.revision);

  auto branchpath=fresh(L"branch.sai2");auto& branch=open_board(branchpath,false);test_sync();add(branch,-301);flush_refs(branch);
  const auto original=library::resolve(branchpath);library::commit(original,original.revision);add(branch,-302);
  yes("actual external writer causes flush conflict before branch recovery",!flush_refs(branch)&&branch.doc->library_blocked);
  test_recovery_committed=[&]{add(branch,-303);};cancelled=false;
  try{recover_board(branch,original.refs);}catch(...){cancelled=true;}
  auto branched=library::resolve(branchpath);
  yes("cancelled branch settles only its new ID and supersedes",cancelled&&branched.id!=original.id&&branched.supersedes==original.id&&branch.doc->library_id==branched.id&&branch.doc->library_revision==branched.revision&&!branch.doc->library_blocked);
  yes("branch live edits remain dirty and next real flush succeeds",branch.refs.size()==3&&branch.refs.back()->x==-303&&branch.content_version!=branch.saved_version&&flush_refs(branch)&&!branch.doc->library_blocked);
  auto& reread=open_board(branchpath,false);test_sync();yes("branch reopens live edit layout",reread.loaded&&reread.refs.size()==3&&reread.refs.back()->x==-303);

  auto conflictpath=fresh(L"external.sai2");auto& conflict=open_board(conflictpath,false);test_sync();add(conflict,-401);flush_refs(conflict);auto source=library::resolve(conflictpath);
  test_recovery_committed=[&]{auto own=library::resolve(conflictpath);library::commit(own,own.revision);add(conflict,-402);};
  try{recover_board(conflict,source.refs);}catch(...){}
  yes("real subsequent external writer is still refused",!flush_refs(conflict)&&conflict.doc->library_blocked);

  for(bool close : {false,true}){
   auto path=fresh(close?L"closed.sai2":L"switch.sai2");auto& live=open_board(path,false);test_sync();add(live,-501);flush_refs(live);auto saved=library::resolve(path);auto old=live.doc;auto prior_revision=old->library_revision;
   std::shared_ptr<DocRefs> replacement;
   test_recovery_committed=[&]{boards.clear();if(!close){replacement=std::make_shared<DocRefs>();boards[HWND(1)]=std::make_unique<Board>(HWND(1),2,replacement);}};
   bool stopped=false;try{recover_board(live,saved.refs);}catch(...){stopped=true;}
   yes(close?"closed document is never rebound":"same window different DocRefs never misbinds",stopped&&old->library_revision==prior_revision&&(!replacement||(replacement->library_id.empty()&&replacement->refs.empty())));
  }
 }catch(const std::exception& e){printf("FAIL fixture: %s\n",e.what());++failed;}
 boards.clear();test_forget_retries();return failed?1:0;
}
