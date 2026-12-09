// Review r1 item 1 (high): one document's path or identity failure must not stop the persistence pass
// for the other documents, must not leave a load marked `loading` forever, and must still leave the
// failing board in a durable recovery copy (also when it is closed). Real refsfile.cpp/library.cpp,
// real v4 writer/parser; a real junction makes the identity query fail. No network path is touched.
#define wmain previous_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "library.h"
extern int test_notice_count;
// Exactly what persist_loop does around each pass.
static void pass(){try{test_sync();}catch(const std::exception& e){printf("pass threw: %s\n",e.what());}}
static int decoded(const library::Bytes& b,double* last_x){int n=-1;
    library::consume(b,[&](const std::wstring& f){std::vector<std::unique_ptr<RefImage>> v;int w,h;DocRefs::StoredFile st;
        if(test_read(f,&v,&w,&h,&st)==OK){n=int(v.size());if(n&&last_x)*last_x=v.back()->x;}});return n;}
static int recovered(double x){int found=0;for(auto& r:library::recovery_records()){double last=0;if(decoded(r.refs,&last)==2&&last==x)++found;}return found;}
static bool junction(const std::wstring& link,const std::wstring& target){
    auto command=L"cmd.exe /d /c mklink /J \""+link+L"\" \""+target+L"\"";STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
    if(!CreateProcessW(nullptr,command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi))return false;
    WaitForSingleObject(pi.hProcess,10000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);return code==0;
}
int wmain(int argc,wchar_t** argv){
    if(argc<2)return 80;setvbuf(stdout,nullptr,_IONBF,0);dir=argv[1];library::test_root=dir+L"\\library";
    if(argc==3){  // a new process: the failing boards are durable, decodable recovery entries
        yes("new process decodes the long-path board's recovery copy",recovered(-4242)>=1);
        yes("new process decodes the identity-failure board's recovery copy",recovered(-5353)>=1);
        return failed?1:0;
    }
    try{
        const auto outside=dir+L"\\outside",link=dir+L"\\linked";CreateDirectoryW(outside.c_str(),nullptr);
        yes("real junction fixture created",junction(link,outside));
        save(L"outside\\denied.sai2",{1});
        const auto unread=fresh(L"unread.sai2",1);                              // HWND1: legacy sidecar, not loaded yet
        const auto longp=dir+L"\\"+std::wstring(240,L'l')+L".sai2";             // HWND2: loaded, saved-as where the library cannot bind
        const auto normal=fresh(L"normal.sai2");                                // HWND3: loaded, ordinary edits
        const auto denied=link+L"\\denied.sai2";                                // HWND4: loaded, identity query rejects the reparse parent
        host_paths[1]=unread;host_paths[2]=longp;host_paths[3]=normal;host_paths[4]=denied;
        for(uintptr_t i=1;i<=4;++i){auto d=std::make_shared<DocRefs>();d->doc_w=1600;d->doc_h=1000;d->origin_observed=true;
            auto& b=boards[HWND(i)];b=std::make_unique<Board>(HWND(i),i,d);b->loaded=i!=1;b->edited_at=GetTickCount()-5000;}
        auto& u=*boards[HWND(1)];auto& l=*boards[HWND(2)];auto& n=*boards[HWND(3)];auto& e=*boards[HWND(4)];
        add(l,-4242);add(l,-4242);add(n,-100);add(e,-5353);add(e,-5353);
        bool threw=false;try{library::identity(denied);}catch(const std::exception& x){threw=true;printf("identity fixture: %s\n",x.what());}
        yes("identity query of the junction document really fails",threw);
        test_notice_count=0;
        for(int i=0;i<6;++i)pass();
        yes("normal document saves although other documents fail",lib_count(normal)==1&&n.saved_version==n.content_version);
        yes("queued load is completed, never left loading",u.loaded&&!u.doc->loading&&u.refs.size()==1);
        yes("long-path board is kept in a durable recovery copy",recovered(-4242)==1);
        yes("identity-failure board is kept in a durable recovery copy",recovered(-5353)==1);
        yes("failing documents show their state",!l.doc->library_error.empty()&&!e.doc->library_error.empty());
        yes("each failing document is notified once, not once per pass",test_notice_count==2);
        std::wstring where;
        yes("closing the long-path board leaves a recovery copy, not nothing",!flush_refs(l,&where)&&where!=L"-"&&count_in(where)==2);
        std::wstring where2;
        yes("closing the identity-failure board leaves a recovery copy",!flush_refs(e,&where2)&&where2!=L"-"&&count_in(where2)==2);
        wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);auto cmd=L"\""+std::wstring(exe)+L"\" \""+dir+L"\" --child";
        STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
        bool started=CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi);
        if(started){WaitForSingleObject(pi.hProcess,20000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}
        printf("child_exit=%lu\n",code);
        yes("failed boards' recovery copies survive a real process exit/reopen",started&&code==0);
        // The cause goes away: the same document saves normally again.
        RemoveDirectoryW(link.c_str());CreateDirectoryW(link.c_str(),nullptr);save(L"linked\\denied.sai2",{1});
        add(e,-5353);pass();pass();
        yes("after the identity problem is gone the board commits normally",lib_count(denied)==3&&e.saved_version==e.content_version);
        add(n,-200);pass();yes("normal document keeps saving",lib_count(normal)==2);
    }catch(const std::exception& x){printf("FAIL doc isolation fixture: %s\n",x.what());++failed;}
    boards.clear();printf(failed?"%d failed\n":"all passed\n",failed);return failed?1:0;
}
