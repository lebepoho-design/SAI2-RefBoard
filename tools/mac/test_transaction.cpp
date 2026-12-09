#include "refcore.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <cstdlib>
#include <list>
using namespace refcore;
struct Document {
 std::wstring id=L"same",path=L"synthetic.sai2",identity=L"file-1",sup,error;
 uint64_t revision=0,content=5,saved=5,final_version=0,epoch=2;
 PendingRecovery pending;
 bool blocked=false,force=false,needs=false,notified=false,live=true;
 PersistenceView view(){return {id,path,identity,sup,error,revision,content,saved,final_version,epoch,blocked,force,needs,notified,&pending};}
 DocVersion version(){return {live,false,content,saved,epoch};}
};
// Explicit platform STORAGE adapter only: bounded per-ID file and compare-and-swap primitive.
// No transaction, writer admission, live settlement or queue algorithm in this adapter.
struct Storage {
 std::filesystem::path root;
 struct Row {uint64_t revision=0;std::string payload,sup;};
 Row read(const std::wstring& id){std::ifstream in(root/std::filesystem::path(id));Row r;in>>r.revision;in.get();std::getline(in,r.payload);std::getline(in,r.sup);return r;}
 CommitInfo commit(const std::wstring& id,uint64_t expected,const std::string& payload,const std::function<bool()>& valid,const std::wstring& sup={}){
  if(read(id).revision!=expected)throw std::runtime_error("revision conflict: storage adapter CAS");
  if(!valid())throw std::runtime_error("changed");
  std::ofstream out(root/std::filesystem::path(id),std::ios::trunc);out<<expected+1<<'\n'<<payload<<'\n'<<std::string(sup.begin(),sup.end())<<'\n';out.close();if(!out)throw std::runtime_error("adapter write");
  std::cout<<"STORAGE_COMMIT "<<expected<<" -> "<<expected+1<<" payload="<<payload<<'\n';return {id,L"file-1",sup,expected+1};
 }
};
struct Harness {
 Document doc;Storage storage;int failures=0;std::string live_payload="old-live";
 void check(const char* label,bool ok){std::cout<<(ok?"PASS ":"FAIL ")<<label<<'\n';failures+=!ok;}
 WriteResult save(const OwnerToken& authority={}){
  auto view=doc.view();std::wstring id=doc.id;uint64_t expected=doc.revision;const auto version=doc.content;auto supersedes=doc.sup;
  WriterOps ops;ops.locked=[](const std::function<void()>& f){f();};ops.keep_obsolete=[]{return true;};ops.prepare=[]{ };
  ops.commit=[&](const std::function<bool()>& valid){return storage.commit(id,expected,live_payload,valid,supersedes);};
  ops.saved_platform=[]{ };ops.failed_platform=[&](const std::exception&){doc.error=L"adapter failure";};
  return normal_write(&view,{id,expected,version},false,ops,authority);
 }
 void interleaving(){
  check("seed by shared normal writer",save()==WriteResult::saved);
  RecoveryOwner owner(doc.view(),[](const std::function<void()>& f){f();},[&]{return doc.live;});
  CommitInfo committed;
  RecoverSteps s;s.has_selection=true;s.selection=doc.version();s.observe=[&]{return doc.version();};s.decode=[]{ };
  s.flush=[](std::wstring*,uint64_t*){return true;}; // already saved, same production fast path
  s.commit=[&](bool,const std::function<bool()>& valid){owner.begin_commit();committed=storage.commit(doc.id,doc.revision,"recovered",valid);owner.published(std::move(committed));};
  s.apply=[&](const std::function<bool()>& valid){
   const auto disk=storage.read(doc.id).revision;
   check("writer must not publish old board while UI is waiting",save()==WriteResult::deferred);
   check("no premature storage generation",storage.read(doc.id).revision==disk);
   const auto before=doc.revision;owner.apply(valid,[&]{live_payload="recovered";++doc.content;doc.saved=doc.content;++doc.epoch;});
   check("UI must not roll generation backward",doc.revision>=before);
  };
  recover_transaction(s);
  live_payload="latest-edit";++doc.content;
  check("next shared writer succeeds without blocked CAS",save()==WriteResult::saved&&!doc.blocked);
  check("latest edit in independently read storage",storage.read(doc.id).payload=="latest-edit");
 }
 void queue_slice(){
  RecoveryOwner owner(doc.view(),[](const std::function<void()>& f){f();},[&]{return doc.live;});
  std::list<int> jobs{1,2};int kept=0;
  settle_write_queue(jobs,true,[](int){return true;},[&](int){return save();},[&](int){++kept;return true;},[](int){return true;});
  check("deferred jobs retained in FIFO despite path settlement/blocked",jobs==std::list<int>({1,2})&&kept==0);
 }

 void close_slice(){
  CloseState s;s.pending_recovery=true;s.path_ok=true;s.project=true;s.same_binding=true;s.loaded=true;s.unsaved=true;s.revision=8;
  auto plan=plan_ui_close(s);
  check("pending close uses independent durable copy, no guessed journal generation",plan.action==CloseAction::unbound_recovery&&plan.metadata_required&&!plan.queue_commit&&plan.new_id);
  s.pending_recovery=false;plan=plan_ui_close(s);
  check("ordinary close retains exact N to N+1 journal semantics",plan.action==CloseAction::journal&&plan.commit_expected==8&&plan.journal_revision==9);
 }

 void cancel_slice(){
  RecoveryOwner owner(doc.view(),[](const std::function<void()>& f){f();},[&]{return doc.live;});
  ++doc.content;request_recovery_cancel(doc.view());
  check("close cancellation keeps admission reserved until settlement",doc.pending.owner==owner.token()&&save()==WriteResult::deferred);
  check("cancelled owner cannot preflush or clear latest dirty",save(owner.token())==WriteResult::deferred&&doc.content!=doc.saved);
 }

 void lifecycle(){
  {RecoveryOwner owner(doc.view(),[](const std::function<void()>& f){f();},[&]{return doc.live;});
   bool duplicate=false;try{RecoveryOwner second(doc.view(),[](const std::function<void()>& f){f();},[]{return true;});}catch(...){duplicate=true;}
   check("two views of same DocRefs reject duplicate recovery",duplicate);
   auto old=owner.token();owner.cancel();
   RecoveryOwner next(doc.view(),[](const std::function<void()>& f){f();},[]{return true;});owner.cancel();
   check("stale owner cannot release new owner",doc.pending.owner==next.token()&&doc.pending.owner!=old);
  }
  try{RecoveryOwner owner(doc.view(),[](const std::function<void()>& f){f();},[]{return true;});throw std::bad_alloc();}catch(const std::bad_alloc&){}
  check("enqueue/start exception releases reservation via RAII",!doc.pending.owner);
  check("seed for cancellation",save()==WriteResult::saved);
  const auto old_saved=doc.saved;
  try{RecoveryOwner owner(doc.view(),[](const std::function<void()>& f){f();},[&]{return doc.live;});owner.begin_commit();
      auto c=storage.commit(doc.id,doc.revision,"selected",[]{return true;});owner.published(std::move(c));
      check("postcommit normal writer remains deferred",save()==WriteResult::deferred);
      ++doc.content;live_payload="postcommit-edit";throw std::runtime_error("injected before UI dispatch");
  }catch(const std::runtime_error&){}
  check("postcommit exception settles only own commit and keeps dirty",!doc.pending.owner&&doc.revision==storage.read(doc.id).revision&&doc.saved==old_saved&&doc.content!=doc.saved&&doc.force);
  check("cancelled transaction subsequently saves latest edit",save()==WriteResult::saved&&storage.read(doc.id).payload=="postcommit-edit");
 }
 void branch_and_external(){
  check("branch seed",save()==WriteResult::saved);auto original=doc.id;
  {RecoveryOwner owner(doc.view(),[](const std::function<void()>& f){f();},[&]{return doc.live;});owner.begin_commit();
   auto c=storage.commit(L"branch",0,"selected-branch",[]{return true;});c.supersedes=original;owner.published(std::move(c));
   ++doc.content;live_payload="branch-live-edit"; // editing cancels application; RAII settles new ID only
  }
  check("branch cancellation adopts known new ID and supersedes",doc.id==L"branch"&&doc.sup==original&&doc.revision==1&&doc.content!=doc.saved);
  check("branch latest bytes continue through normal writer",save()==WriteResult::saved&&storage.read(doc.id).payload=="branch-live-edit"&&doc.sup==original&&storage.read(doc.id).sup=="same");
  {RecoveryOwner owner(doc.view(),[](const std::function<void()>& f){f();},[&]{return doc.live;});owner.begin_commit();
   auto c=storage.commit(doc.id,doc.revision,"recovered",[]{return true;});const auto own=c.revision;owner.published(std::move(c));
   storage.commit(doc.id,own,"external-writer",[]{return true;});++doc.content;
  }
  check("external generation is never blindly adopted/retried",save()==WriteResult::failed&&doc.blocked&&storage.read(doc.id).payload=="external-writer"&&storage.read(doc.id).revision==doc.revision+1);
 }
 void detached(){
  check("detached seed",save()==WriteResult::saved);const auto prior=doc.revision;
  {RecoveryOwner owner(doc.view(),[](const std::function<void()>& f){f();},[&]{return doc.live;});owner.begin_commit();
   auto c=storage.commit(doc.id,doc.revision,"selected",[]{return true;});owner.published(std::move(c));doc.live=false;
  }
  Document replacement;
  check("closed/replaced DocRefs never rebinds replacement or detached old binding",doc.revision==prior&&replacement.revision==0&&replacement.id==L"same"&&!doc.pending.owner);
 }
 void recovery_copy(){
  const auto file=(storage.root/"independent.refs").string();bool fail_metadata=false;
  RecoveryRequest req;req.id=L"independent";req.version=9;req.journal_revision=1;req.metadata_required=true;
  RecoveryOps ops;ops.exists=[](const std::wstring& p){return std::filesystem::exists(std::filesystem::path(p));};
  ops.new_file=[&]{return std::filesystem::path(file).wstring();};
  ops.write_payload=[&](const std::wstring& p){std::ofstream out{std::filesystem::path(p)};out<<"last-close-edit";return bool(out);};
  ops.describe=[&](const std::wstring& p){if(fail_metadata)throw std::runtime_error("metadata failure");std::ofstream out(std::filesystem::path(p+L".meta"));out<<"independent 1";};
  ops.verify_payload=[](const RecoveryMark&){return false;};ops.verify=[](const RecoveryMark&){return false;};
  ops.load_mark=[](RecoveryMark*){return false;};ops.store_mark=[](const RecoveryMark&){};
  RecoveryMark mark;check("pending close latest payload plus metadata are durably kept by shared protocol",keep_recovery(req,mark,ops)==Kept::durable&&req.path.empty()&&req.identity.empty());
  std::ifstream in(file);std::string contents;std::getline(in,contents);check("independent close preserves actual final bytes",contents=="last-close-edit");
  std::filesystem::remove(file);std::filesystem::remove(file+".meta");mark={};fail_metadata=true;
  check("metadata failure cannot claim replay success",keep_recovery(req,mark,ops)==Kept::raw);
 }
 void in_flight(){
  // Reservation arrives after shared writer admission, while its platform prepare is running.
  auto v=doc.view();uint64_t expected=0;std::wstring id=doc.id;std::unique_ptr<RecoveryOwner> owner;
  WriterOps ops;ops.locked=[](const std::function<void()>& f){f();};ops.keep_obsolete=[]{return true;};
  ops.prepare=[&]{owner=std::make_unique<RecoveryOwner>(doc.view(),ops.locked,[]{return true;});};
  ops.commit=[&](const std::function<bool()>& valid){return storage.commit(id,expected,"already-admitted",valid);};ops.saved_platform=[]{ };ops.failed_platform=[](const std::exception&){};
  check("writer admitted before reservation completes and settles",normal_write(&v,{id,expected,doc.content},false,ops)==WriteResult::saved&&doc.revision==1);
  owner->begin_commit();auto c=storage.commit(id,doc.revision,"after-drain",[]{return true;});owner->published(std::move(c));owner->cancel();
  check("post-drain anchor includes completed writer generation",doc.revision==2&&!doc.pending.owner);
 }
 void queue_exception(){
  std::list<int> jobs{1,2,3};bool thrown=false;
  try{settle_write_queue(jobs,false,[](int){return true;},[](int){return WriteResult::failed;},[](int)->bool{throw std::bad_alloc();},[](int){return false;});}catch(...){thrown=true;}
  check("queue keeper exception preserves current and all later nodes",thrown&&jobs==std::list<int>({1,2,3}));
 }

};
int main(){try{
 const char* dir=std::getenv("REFBOARD_MAC_SCRATCH");if(!dir)return 80;int failed=0,index=0;
 for(auto method:{&Harness::interleaving,&Harness::queue_slice,&Harness::close_slice,&Harness::cancel_slice,&Harness::lifecycle,&Harness::branch_and_external,&Harness::detached,&Harness::recovery_copy,&Harness::in_flight,&Harness::queue_exception}){
  Harness h;h.storage.root=std::filesystem::path(dir)/std::to_string(index++);std::filesystem::create_directory(h.storage.root);(h.*method)();failed+=h.failures;
 }
 return failed?1:0;
}catch(const std::exception& e){std::cerr<<"UNEXPECTED "<<e.what()<<'\n';return 90;}}
