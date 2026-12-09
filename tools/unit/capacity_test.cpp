// Capacity boundaries through the real library.cpp (CC 2026-11-11).
// (a) More than 10000 commits (auto-save history) must not stop saving, opening, listing, backup/restore.
//     The fixture writes 10050 real commit containers (the real encoder) for one project, then calls the
//     real resolve/commit/list/backup/restore.
// (b) A whole library larger than the single-package limit: explicit user-visible failure, no partial
//     backup, library unchanged. The limit is injected small (test_package_limit) so the real backup()
//     path reaches it with a 1.5 MiB fixture; production limit asserted separately.
#include "library.h"
#include <windows.h>
#include <cstdio>
#include <cwchar>
#include <map>
#include <string>
#include <functional>
static int failed=0;
static void check(const char* s,bool ok){printf("%s %s\n",ok?"PASS":"FAIL",s);failed+=!ok;}
static bool attempt(const char* s,const std::function<bool()>& f){
    try{bool ok=f();check(s,ok);return ok;}catch(const std::exception& e){printf("FAIL %s (threw: %s)\n",s,e.what());++failed;return false;}
}
static std::wstring wide(const char* s){int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s,-1,nullptr,0);if(n<=0)return {};std::wstring w(size_t(n-1),L'\0');MultiByteToWideChar(CP_UTF8,0,s,-1,w.data(),n);return w;}
static void write(const std::wstring& p,const library::Bytes& b){
    HANDLE h=CreateFileW(p.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,0,nullptr);if(h==INVALID_HANDLE_VALUE)throw std::runtime_error("fixture create failed");
    DWORD n=0;BOOL ok=WriteFile(h,b.data(),DWORD(b.size()),&n,nullptr);CloseHandle(h);if(!ok||n!=b.size())throw std::runtime_error("fixture write failed");
}
static bool exists(const std::wstring& p){return GetFileAttributesW(p.c_str())!=INVALID_FILE_ATTRIBUTES;}
static void tree(const std::wstring& d,std::map<std::wstring,uint64_t>& out){
    WIN32_FIND_DATAW fd{};HANDLE h=FindFirstFileW((d+L"\\*").c_str(),&fd);if(h==INVALID_HANDLE_VALUE)return;
    do{if(!wcscmp(fd.cFileName,L".")||!wcscmp(fd.cFileName,L".."))continue;auto p=d+L"\\"+fd.cFileName;
        if(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)tree(p,out);else out[p]=(uint64_t(fd.nFileSizeHigh)<<32)|fd.nFileSizeLow;}while(FindNextFileW(h,&fd));FindClose(h);
}
static size_t count(const std::wstring& d,const wchar_t* pattern){size_t n=0;WIN32_FIND_DATAW fd{};HANDLE h=FindFirstFileW((d+L"\\"+pattern).c_str(),&fd);if(h==INVALID_HANDLE_VALUE)return 0;do++n;while(FindNextFileW(h,&fd));FindClose(h);return n;}
int wmain(int argc,wchar_t** argv){
    if(argc!=2)return 80;setvbuf(stdout,nullptr,_IONBF,0);const std::wstring dir=argv[1];
    auto none=[](const library::Bytes&){};
    try{
        // ---- (b) whole library larger than the single-package limit
        library::test_root=dir+L"\\limit";library::list();const auto lroot=library::root();
        library::Record large;large.refs.resize(1536u<<10);for(size_t i=0;i<large.refs.size();++i)large.refs[i]=uint8_t((i*2654435761u)>>13);
        library::commit(large,0);
        std::map<std::wstring,uint64_t> before,after;tree(lroot,before);const auto last_before=library::last_backup();
        library::test_package_limit=1u<<20;
        const auto dest=dir+L"\\over-limit.rbbackup";std::wstring message;bool threw=false;
        try{library::backup(dest,none);}catch(const std::exception& e){threw=true;message=wide(e.what());printf("over-limit message (UTF-8): %s\n",e.what());}
        check("library over single-package limit: backup fails, never claims success",threw);
        check("over-limit failure states the capacity boundary in Chinese",message.find(L"超过单个备份包上限")!=std::wstring::npos&&message.find(L"1 MiB")!=std::wstring::npos);
        check("over-limit failure says nothing was changed and names the library folder to copy",message.find(L"现有资料未改动")!=std::wstring::npos&&message.find(lroot)!=std::wstring::npos);
        check("over-limit failure leaves no backup or partial file",!exists(dest)&&count(dir,L"over-limit.rbbackup*")==0);
        tree(lroot,after);
        check("over-limit failure leaves every library file unchanged",before==after);
        attempt("over-limit failure records no successful backup",[&]{return library::last_backup()==last_before;});
        library::test_package_limit=0;
        attempt("same library within the real limit backs up normally",[&]{library::backup(dest,none);return exists(dest)&&library::last_backup()==library::canonical(dest);});
        check("production single-package limit is 512 MiB",library::package_limit()==(512ull<<20));

        // ---- (a) history beyond 10000 commits
        library::test_root=dir+L"\\library";library::list();const auto root=library::root();
        const auto project=dir+L"\\cap.sai2";write(project,{'s','y','n'});
        library::Record r;r.id=library::new_id();r.path=library::canonical(project);r.identity=library::identity(project);r.refs={1,2,3,4};
        const uint64_t N=10050;
        for(uint64_t rev=1;rev<=N;++rev){r.revision=rev;r.time=rev;write(root+L"\\"+r.id+L"-"+std::to_wstring(rev)+L".rbc",library::test_encode(r));}
        library::Record other;other.id=library::new_id();other.revision=1;other.time=1;other.refs={5,6};write(root+L"\\"+other.id+L"-1.rbc",library::test_encode(other));
        printf("fixture: %llu history commits of one project + 1 other entry\n",(unsigned long long)N);
        attempt("over 10000 history commits: project still resolves to its latest revision",[&]{auto f=library::resolve(project);return f.id==r.id&&f.revision==N&&f.refs==library::Bytes({1,2,3,4});});
        attempt("over 10000 history commits: next auto-save commits on top",[&]{auto next=r;next.refs={7,7};auto c=library::commit(next,N);return c.revision==N+1&&library::resolve(project).refs==library::Bytes({7,7});});
        attempt("over 10000 history commits: current entries list stays per-document",[&]{return library::list().size()==2;});
        attempt("over 10000 history commits: full history lists every revision, nothing truncated",[&]{return library::list(true).size()==N+2;});
        const auto big=dir+L"\\big-history.rbbackup";
        attempt("over 10000 history commits: whole-library backup is created",[&]{library::backup(big,none);return exists(big)&&library::last_backup()==library::canonical(big);});
        library::test_root=dir+L"\\restored";
        attempt("over 10000 history commits: backup restores every revision as entries",[&]{return library::restore(big,none)==N+2&&library::list(true).size()==N+2;});
    }catch(const std::exception& e){printf("FAIL capacity fixture: %s\n",e.what());++failed;}
    printf(failed?"%d failed\n":"all passed\n",failed);return failed?1:0;
}
