// Each original refs_test lifecycle scenario now asserts the real library target. Old codec
// and read-only inputs stay in refs_test.cpp. Faults lock the library, not a legacy sidecar.
    {
      auto a=fresh(L"a.sai2"),to=fresh(L"b.sai2");auto& b=open_board(a,true);b.doc->path=a;add(b,-500);host_path=to;
      yes("close after save-as: flush ok",flush_refs(b));
      yes("close after save-as: new library has the ref",lib_count(to)==1&&!exists(to+L".refs"));
      yes("close after save-as: old path untouched",lib_record(a).id.empty()&&!exists(a+L".refs"));
    }
    {auto a=fresh(L"first.sai2");auto& b=open_board(L"",true);add(b,-500);host_path=a;
      yes("close right after first save commits library",flush_refs(b)&&lib_count(a)==1);}
    {auto a=fresh(L"known.sai2");auto& b=open_board(a,true);b.doc->path=a;add(b,-500);host_path=dir+L"\\no\\such\\file";
      yes("unbelievable closing path uses known project",flush_refs(b)&&lib_count(a)==1);}
    {auto a=fresh(L"loading.sai2",2);auto old=load(a+L".refs");auto& b=open_board(a,false);add(b,-500);
      yes("close before load completes actual merge",flush_refs(b));yes("merged library has legacy and new refs",lib_count(a)==3);
      yes("close-load migration leaves sidecar exact",load(a+L".refs")==old);}
    {auto a=fresh(L"unread.sai2",1);auto& b=open_board(a,false);add(b,-500);
      HANDLE f=CreateFileW((a+L".refs").c_str(),GENERIC_READ,0,nullptr,OPEN_EXISTING,0,nullptr);std::wstring where;
      yes("unread legacy: reported, never called saved",!flush_refs(b,&where)&&where!=L"-"&&!where.empty());CloseHandle(f);
      yes("unread legacy: original kept",count_in(a+L".refs")==1);yes("unread legacy: current edit kept in user recovery",count_in(where)==1&&where.find(library::root())==0);
    }
    {auto a=fresh(L"fail.sai2",1);auto& b=open_board(a,true);b.doc->path=a;back.clear();read(a+L".refs",&back);
      for(auto& r:back){r->id=next_ref_id();b.refs.push_back(std::move(r));}add(b,-500);HANDLE lock=lock_library();
      yes("final write fails: reported",!flush_refs(b));yes("final write fails: kept for retry",test_retries()==1);
      yes("final write fails: not marked written",b.doc->final_version==0);boards.clear();test_sync();
      yes("still failing: still queued",test_retries()==1);CloseHandle(lock);test_sync();
      yes("retry wrote complete library snapshot",test_retries()==0&&lib_count(a)==2);
    }
    {auto a=fresh(L"exit.sai2",1);auto& b=open_board(a,true);b.doc->path=a;add(b,-500);HANDLE lock=lock_library();std::wstring where;
      yes("exit: failure reported with recovery copy",!flush_refs(b,&where)&&count_in(where)==1);CloseHandle(lock);
      test_forget_retries();boards.clear();test_last_notice=-1;auto& again=open_board(a,false);test_sync();
      yes("next open loads preserved old input",again.loaded&&again.refs.size()==1);
      yes("next open names matching recovery copy",test_last_notice==NOTICE_RECOVERY&&test_last_notice_text==where);
      auto recoveries=library::recovery_records();yes("recovery includes recoverable original mapping",std::any_of(recoveries.begin(),recoveries.end(),[&](auto& r){return r.file==where&&r.path==library::canonical(a);}));
    }
    {auto a=fresh(L"nowhere.sai2",1);auto& b=open_board(a,true);b.doc->path=a;add(b,-500);HANDLE lock=lock_library();
      std::wstring where;yes("unwritable commit: reported",!flush_refs(b,&where));
      yes("recovery goes in user data, never project directory",where.find(library::root()+L"\\recovery\\")==0&&count_in(where)==1);
      CloseHandle(lock);test_forget_retries();}
    {auto a=fresh(L"lost.sai2");auto& b=open_board(a,true);b.doc->path=a;add(b,-500);HANDLE lock=lock_library();test_fail_writes=library::root();std::wstring where;
      yes("nowhere at all: explicitly reported",!flush_refs(b,&where)&&where==L"-");yes("nowhere at all: queued in memory",test_retries()==1);
      test_fail_writes.clear();CloseHandle(lock);boards.clear();test_sync();yes("written once storage becomes possible",test_retries()==0&&lib_count(a)==1);}
    {auto a=fresh(L"reopen.sai2");auto& first=open_board(a,false);add(first,-500);test_sync();test_sync();
      first.refs[0]->x=-600;++first.content_version;HANDLE lock=lock_library();std::wstring where;
      yes("reopen: first close fails safely",!flush_refs(first,&where));CloseHandle(lock);test_forget_retries();
      auto& second=open_board(a,false);test_sync();add(second,-700);add(second,-800);yes("reopen: new document saves",flush_refs(second)&&lib_count(a)==3);
      test_sync();yes("old recovery cannot overwrite newer board",lib_count(a)==3&&count_in(where)==1);yes("old edits retain recovery history",exists(where));}
    {auto a=fresh(L"reload.sai2");auto& first=open_board(a,false);add(first,-500);test_sync();test_sync();add(first,-600);
      HANDLE lock=lock_library();std::wstring where;flush_refs(first,&where);CloseHandle(lock);boards.clear();test_sync();
      auto& second=open_board(a,false);test_sync();yes("reload: queued edits committed before new load",second.loaded&&second.refs.size()==2);
      yes("recovery history remains after successful retry",exists(where));}
    {auto a=fresh(L"q1.sai2"),c=fresh(L"q2.sai2");HANDLE lock=lock_library();
      auto& one=open_board(a,true);one.doc->path=a;add(one,-500);flush_refs(one);
      auto& two=open_board(c,true);two.doc->path=c;add(two,-500);flush_refs(two);boards.clear();
      yes("two final saves queued",test_retries()==2);CloseHandle(lock);test_throw_saves=2;test_sync();yes("exceptions keep both jobs",test_retries()==2);
      test_throw_saves=1;test_sync();yes("exception on first lets second proceed",test_retries()==1);test_sync();
      yes("both queued snapshots eventually committed",test_retries()==0&&lib_count(a)==1&&lib_count(c)==1);}
    { // F4 now tests a real access-denied write target; legacy bytes remain untouched.
      auto a=fresh(L"attr.sai2",1);auto old=load(a+L".refs");auto& b=open_board(a,true);b.doc->path=a;add(b,-500);
      library::list();auto lock_path=library::root()+L"\\library.lock";HANDLE f=lock_library();CloseHandle(f);SetFileAttributesW(lock_path.c_str(),FILE_ATTRIBUTE_READONLY);
      std::wstring where;yes("access denied does not count as saved",!flush_refs(b,&where)&&b.saved_version!=b.content_version);
      yes("access denied preserves original legacy bytes",load(a+L".refs")==old);
      SetFileAttributesW(lock_path.c_str(),FILE_ATTRIBUTE_NORMAL);test_sync();yes("permission restored permits queued commit",lib_count(a)==1);}
    {auto a=fresh(L"alias.sai2");save(L"alias.sai2.refs",{'x'});auto upper=a+L".refs";for(auto& c:upper)c=towupper(c);
      yes("other case is same file",test_same_file(a+L".refs",upper));auto link=dir+L"\\alias-link.sai2.refs";
      yes("hard link fixture made",CreateHardLinkW(link.c_str(),(a+L".refs").c_str(),nullptr));yes("hard link is same file",test_same_file(a+L".refs",link));
      yes("another file is different",!test_same_file(a+L".refs",dir+L"\\good.refs"));yes("missing file is different",!test_same_file(a+L".refs",dir+L"\\nothing.refs"));
      auto& b=open_board(a,true);b.doc->path=a;add(b,-500);host_path=link.substr(0,link.size()-5);save(L"alias-link.sai2",{1});test_sync();
      yes("library saving cannot mutate hardlinked legacy data",load(link)==Bytes({'x'})&&load(a+L".refs")==Bytes({'x'}));}
    {auto a=fresh(L"io.sai2",1);auto before=load(a+L".refs");auto& b=open_board(a,false);test_fail_reads=2;test_sync();
      yes("read IO error leaves legacy bytes and unread state",!b.loaded&&load(a+L".refs")==before);test_fail_reads=0;test_sync();yes("read IO retry loads on next pass",b.loaded&&b.refs.size()==1);
      auto c=fresh(L"mem.sai2");std::vector<std::unique_ptr<RefImage>> one;one.push_back(ref(1));one[0]->encoded=std::make_shared<const Bytes>(Bytes{0xed,1});DocRefs::StoredFile st;test_write(c+L".refs",one,1600,1000,&st);
      auto image=load(c+L".refs");auto& m=open_board(c,false);memory_failures=2;test_sync();yes("resource failure keeps file",!m.loaded&&load(c+L".refs")==image);test_sync();yes("second resource failure still keeps file",!m.loaded&&load(c+L".refs")==image);
      memory_failures=1000;test_last_notice=-1;for(int i=0;i<20;++i)test_sync();yes("long resource failure never marks damaged",!m.loaded&&load(c+L".refs")==image&&count_damaged(c)==0);yes("resource failure is visible",test_last_notice==NOTICE_WAITING);
      add(m,-500);std::wstring where;yes("close during resource failure preserves current edit",!flush_refs(m,&where)&&count_in(where)==1&&load(c+L".refs")==image);
      memory_failures=0;Sleep(10100);  // r1: production back-off (MEMORY_PATIENCE 10 s, no longer 0 in tests) before the automatic retry
      test_sync();yes("resource recovery merges old and added refs",m.loaded&&m.refs.size()==2&&count_damaged(c)==0);}
    {auto a=fresh(L"stale.sai2");auto& b=open_board(a,true);b.doc->path=a;add(b,-500);
      yes("final save",flush_refs(b));yes("final version recorded",b.doc->final_version==b.content_version);
      yes("late older snapshot leaves library alone",test_late_snapshot(b,a,b.content_version-1)&&lib_count(a)==1);}
    {auto a=fresh(L"prot.sai2"),to=fresh(L"prot2.sai2");auto junk=Bytes{'n','o','t','r','e','f','s'};save(L"prot.sai2.refs",junk);
      auto& b=open_board(a,true);b.doc->path=a;b.doc->protected_file=a+L".refs";add(b,-500);test_no_aside=true;test_sync();
      yes("protected legacy is never overwritten",load(a+L".refs")==junk);yes("explicit loaded board saves independently in library",lib_count(a)==1&&b.saved_version==b.content_version);
      host_path=to;test_sync();yes("save-as elsewhere commits independently",lib_count(to)==1);yes("original protected path remains exact",load(a+L".refs")==junk);test_no_aside=false;}
    {auto a=fresh(L"prot3.sai2");auto junk=Bytes{'n','o','t'};save(L"prot3.sai2.refs",junk);auto& b=open_board(a,true);b.doc->path=a;b.doc->protected_file=a+L".refs";add(b,-500);test_sync();
      yes("new library save never renames old protected input",lib_count(a)==1&&load(a+L".refs")==junk&&count_damaged(a)==0);}
    {auto a=fresh(L"crop.sai2");auto& b=open_board(a,true);b.doc->path=a;add(b,-500);b.doc->previewing=true;test_sync();
      yes("crop preview does not reach library",lib_record(a).id.empty());b.doc->previewing=false;test_sync();yes("crop committed afterward",lib_count(a)==1);}
    {host_w=2000;auto a=fresh(L"fit.sai2");std::vector<std::unique_ptr<RefImage>> one;one.push_back(ref(1));auto& r=*one[0];r.set_rot(0);memset(r.crop,0,sizeof r.crop);r.x=1700;r.y=100;r.scale=1;
      DocRefs::StoredFile st;test_write(a+L".refs",one,1600,1000,&st);auto& b=open_board(a,false);add(b,2100);test_sync();
      yes("loaded ref lies under added ref",b.loaded&&b.refs.size()==2);yes("loaded ref follows changed canvas edge",b.refs.size()==2&&b.refs[0]->x==2100);yes("pre-load added ref stays positioned",b.refs.size()==2&&b.refs[1]->x==2100);host_w=1600;}
    {auto a=fresh(L"bad.sai2");Bytes junk={'S','A','I','R','E','F','S',0,4,0,0,0};save(L"bad.sai2.refs",junk);auto& b=open_board(a,false);test_sync();
      yes("damaged legacy remains byte-exact in original place",load(a+L".refs")==junk&&count_damaged(a)==0);
      yes("damaged legacy blocks empty-success migration",!b.loaded&&lib_record(a).id.empty()&&!b.doc->library_error.empty());}
    test_forget_retries();
    yes("project extensions case insensitive",is_project_path(L"C:\\a.sai2")&&is_project_path(L"C:\\a.SAI")&&is_project_path(L"C:\\a.Psd")&&is_project_path(L"C:\\a.psb"));
    yes("image extensions are never native project bindings",!is_project_path(L"C:\\a.png")&&!is_project_path(L"C:\\a.JPG")&&!is_project_path(L"C:\\a.bmp")&&!is_project_path(L"C:\\a.tga")&&!is_project_path(L"C:\\a.tif")&&!is_project_path(L"C:\\a.webp"));
    yes("last extension determines native format",!is_project_path(L"C:\\a.sai2.png")&&is_project_path(L"C:\\a.png.sai2"));
    yes("folder dot, no extension, trailing dot and untitled excluded",!is_project_path(L"C:\\a.sai2\\image")&&!is_project_path(L"C:\\a")&&!is_project_path(L"C:\\a.sai2.")&&!is_project_path(L""));
    {auto a=fresh(L"art.sai2",1),png=fresh(L"art.png");auto old=load(a+L".refs");auto& b=open_board(a,false);test_sync();add(b,-500);test_sync();yes("before export native board saved",lib_count(a)==2);
      host_path=png;test_sync();yes("export writes no PNG sidecar",!exists(png+L".refs"));yes("export keeps legacy exact",load(a+L".refs")==old);
      add(b,-600);test_sync();yes("export edit persists in stable library",lib_count(a)==3&&!exists(png+L".refs"));yes("export close succeeds durably",flush_refs(b));
      auto again=fresh(L"art-again.sai2");host_path=again;yes("return to project creates independent branch",flush_refs(b)&&lib_count(again)==3&&lib_count(a)==3);}
    {auto png=fresh(L"untitled.png"),later=fresh(L"after.sai2");auto& b=open_board(L"",false);add(b,-500);add(b,-600);host_path=png;test_sync();test_sync();
      yes("untitled export has no sidecar",!exists(png+L".refs"));yes("untitled export is durably saved in library",b.loaded&&b.saved_version==b.content_version);
      auto id=b.doc->library_id;host_path=later;test_sync();yes("first native save binds same temporary ID",lib_count(later)==2&&lib_record(later).id==id);yes("native save never adds PNG sidecar",!exists(png+L".refs"));}
    {auto png=fresh(L"lone.png");auto& b=open_board(L"",false);add(b,-500);host_path=png;test_sync();
      yes("untitled exported close is durable success",flush_refs(b));yes("untitled exported refs live in library",b.saved_version==b.content_version&&!b.doc->library_id.empty());yes("untitled exported close writes no PNG sidecar",!exists(png+L".refs"));yes("untitled exported close needs no retry",test_retries()==0);}
    {for(const wchar_t* name:{L"fmt-a.sai2",L"fmt-b.SAI2",L"fmt-c.sai",L"fmt-d.Psd",L"fmt-e.psb"}){
       auto a=fresh(name);auto& b=open_board(a,false);add(b,-500);test_sync();test_sync();yes("project formats save library without sidecar",lib_count(a)==1&&!exists(a+L".refs"));}
     for(const wchar_t* name:{L"fmt-f.png",L"fmt-g.PNG",L"fmt-h.jpg",L"fmt-i.jpeg",L"fmt-j.bmp",L"fmt-k.tga",L"fmt-l.tif",L"fmt-m.tiff",L"fmt-n.webp",L"fmt-o.xyz",L"fmt-p"}){
       auto a=fresh(name);auto& b=open_board(a,false);add(b,-500);test_sync();test_sync();yes("non-project background writes no sidecar",!exists(a+L".refs"));yes("non-project close persists in user library",flush_refs(b)&&b.saved_version==b.content_version&&!exists(a+L".refs"));}
     yes("format loops leave no queued jobs",test_retries()==0);}
