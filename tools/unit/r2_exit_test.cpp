// Real Windows child exit: first-save N>=2 and manifest publication boundary on NTFS.
#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
static Board& ui_board(Board& b,HWND w){auto node=std::move(boards[b.hwnd]);boards.erase(node->hwnd);node->hwnd=w;auto& out=*node;boards[w]=std::move(node);return out;}
static DWORD child(const std::wstring& scratch,const std::wstring& mode){
    wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);
    auto cmd=L"\""+std::wstring(exe)+L"\" \""+scratch+L"\" "+mode;
    STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
    if(CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)){
        const DWORD waited=WaitForSingleObject(pi.hProcess,20000);
        if(waited==WAIT_OBJECT_0)GetExitCodeProcess(pi.hProcess,&code);
        CloseHandle(pi.hThread);CloseHandle(pi.hProcess);
    }
    return code;
}
int wmain(int argc,wchar_t** argv){
    if(argc<2)return 80;dir=argv[1];library::test_root=dir+L"\\lib";
    if(argc==3){
        _wfreopen((dir+L"\\child.stdout").c_str(),L"wb",stdout);setvbuf(stdout,nullptr,_IONBF,0);
        auto& b=open_board(L"",false);test_sync();add(b,-201);if(!flush_refs(b))return 81;
        add(b,-202);if(!flush_refs(b))return 82;
        const auto id=b.doc->library_id;const auto n=b.doc->library_revision;
        std::wofstream info((dir+L"\\base.txt").c_str());info<<id<<L"\n"<<n;info.close();
        add(b,-203);host_path=fresh(L"first-save.sai2");
        HWND w=CreateWindowW(L"STATIC",L"r2 own close child",WS_POPUP,0,0,200,200,nullptr,nullptr,nullptr,nullptr);
        if(!w)return 83;auto& closing=ui_board(b,w);
        if(!wcscmp(argv[2],L"--before-manifest-publish"))library::fail_point=4; // ExitProcess(73), after real metadata FlushFileBuffers, before rename
        std::wstring where;const bool kept=flush_refs(closing,&where);
        printf("close=%d base=%llu journal=%ls\n",kept,n,where.c_str());fflush(stdout);
        ExitProcess(kept?0:84); // deliberately no background persistence and no destructor cleanup
    }
    try{
        for(const auto& mode:{L"complete",L"interrupted"}){
            const auto scratch=dir+L"\\"+mode;CreateDirectoryW(scratch.c_str(),nullptr);
            const bool interrupted=!wcscmp(mode,L"interrupted");
            const DWORD code=child(scratch,interrupted?L"--before-manifest-publish":L"--after-manifest-publish");
            printf("child mode=%ls exit=%lu\n",mode,code);
            const auto raw=load(scratch+L"\\child.stdout");fwrite(raw.data(),1,raw.size(),stdout);
            yes("R6/R7 child exits at requested real publication boundary",code==(interrupted?73u:0u));
            std::wifstream info((scratch+L"\\base.txt").c_str());std::wstring id;uint64_t n=0;info>>id>>n;
            yes("R6 fixture actually committed at least two untitled generations",n>=2&&id.size()==32);
            library::test_root=scratch+L"\\lib";
            bool exact=false,described=false;for(const auto& r:library::recovery_records()){
                std::vector<std::unique_ptr<RefImage>> items;int w,h;decode_refs_snapshot(r.refs,&items,&w,&h);
                if(items.size()==3&&items.back()->x==-203){exact=true;described=r.id==id&&r.revision==n+1;}
            }
            yes("R7 last edit exists on disk in independent parent after child exit",exact);
            if(interrupted){
                yes("R5/R7 interrupted metadata is raw, never claimed replayable",!described);
                yes("R7 prior committed untitled history survives failed manifest publication",!library::list(false,false).empty());
            }else{
                yes("R6 durable journal names actual N plus one",described);
                auto& reopened=open_board(scratch+L"\\first-save.sai2",false);test_sync();test_sync();
                yes("R6 fresh process replays same ID from N to N plus one without block",reopened.loaded&&reopened.refs.size()==3&&reopened.doc->library_id==id&&reopened.doc->library_revision==n+1&&!reopened.doc->library_blocked);
            }
            boards.clear();test_forget_retries();
        }
    }catch(const std::exception& e){printf("FAIL r2 exit fixture: %s\n",e.what());++failed;}
    return failed?1:0;
}
