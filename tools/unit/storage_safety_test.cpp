#define wmain previous_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "library.h"
static bool rejects(const std::function<void()>& f){try{f();}catch(const std::exception& e){printf("rejected: %s\n",e.what());return true;}return false;}
int wmain(int argc,wchar_t** argv){
    if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\library";
    auto project=fresh(L"safety.sai2");auto& b=open_board(project,false);add(b,-555);test_sync();test_sync();auto r=library::resolve(project);
    const auto target=dir+L"\\new-import";
    try {
        for(const wchar_t* name:{L"../evil.sai2",L"..\\evil.sai2",L"/evil.sai2",L"C:\\evil.sai2",L"\\\\host\\evil.sai2",L"evil.sai2:ads",L"CON.sai2",L"com1.sai2",L"LPT¹.sai2",L"tail.sai2.",L"tail.sai2 ",L"run.ps1"}){
            auto bytes=library::test_bundle(1,{{name,{1}},{L"board.refs",r.refs}});auto p=save(L"malicious.rbpack",bytes);
            yes("unsafe package member rejected before output",rejects([&]{library::import_package(p,target,validate_refs_snapshot);})&&!exists(target));
        }
        auto bytes=library::test_bundle(1,{{L"safe.sai2",{1}},{L"SAFE.SAI2",{2}}});auto p=save(L"duplicate.rbpack",bytes);
        yes("case-insensitive duplicate rejected",rejects([&]{library::import_package(p,target,validate_refs_snapshot);}));
        bytes=library::test_bundle(1,{{L"safe.sai2",{1}},{L"board.refs",r.refs}});bytes[20]^=1;p=save(L"hash.rbpack",bytes);
        yes("damaged package SHA rejected",rejects([&]{library::import_package(p,target,validate_refs_snapshot);}));
        for(size_t at:{size_t(8),size_t(16)}){bytes=library::test_bundle(1,{{L"safe.sai2",{1}},{L"board.refs",r.refs}});poke<uint32_t>(bytes,at,0xffffffffu);bytes=library::test_reseal(bytes);p=save(L"version-count.rbpack",bytes);
            yes("unknown version or excessive count rejected",rejects([&]{library::import_package(p,target,validate_refs_snapshot);}));}
        bytes=library::test_bundle(1,{{L"safe.sai2",{1}},{L"board.refs",{}}});p=save(L"missing.rbpack",bytes);
        yes("missing image/refs data rejected",rejects([&]{library::import_package(p,target,validate_refs_snapshot);})&&!exists(target));
        p=save(L"large.rbpack",{});HANDLE huge=CreateFileW(p.c_str(),GENERIC_WRITE,0,nullptr,OPEN_EXISTING,0,nullptr);LARGE_INTEGER size{};size.QuadPart=(512ll<<20)+1;SetFilePointerEx(huge,size,nullptr,FILE_BEGIN);SetEndOfFile(huge);CloseHandle(huge);
        yes("oversize container rejected before allocation",rejects([&]{library::import_package(p,target,validate_refs_snapshot);}));
        DeleteFileW(p.c_str());
        auto pack=dir+L"\\changes.rbpack";yes("reference change during packaging fails",rejects([&]{library::package(r,project,pack,[]{return false;});})&&!exists(pack));
        auto safe_pack=dir+L"\\safe.rbpack";library::package(r,project,safe_pack,[]{return true;});
        auto outside=dir+L"\\outside",junction=dir+L"\\junction";CreateDirectoryW(outside.c_str(),nullptr);
        auto command=L"cmd.exe /d /c mklink /J \""+junction+L"\" \""+outside+L"\"";
        STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
        bool started=CreateProcessW(nullptr,command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi);
        if(started){WaitForSingleObject(pi.hProcess,10000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}
        yes("real junction fixture created without desktop",started&&code==0);
        yes("import refuses reparse ancestor and cannot escape",rejects([&]{library::import_package(safe_pack,junction+L"\\escape",validate_refs_snapshot);})&&!exists(outside+L"\\escape"));
        RemoveDirectoryW(junction.c_str());
        yes("long destination fails before output",rejects([&]{library::import_package(safe_pack,dir+L"\\"+std::wstring(260,L'x'),validate_refs_snapshot);}));
        auto missing=library::root()+L"\\objects\\"+r.objects[0]+L".blob",kept_object=dir+L"\\missing-object.original";
        yes("missing-image fixture moves one actual stored object",MoveFileW(missing.c_str(),kept_object.c_str()));
        yes("missing encoded image object cannot become empty success",rejects([&]{library::resolve(project);}));
        yes("missing image prevents a successful whole-library backup",rejects([&]{library::backup(dir+L"\\missing-image.rbbackup",validate_refs_snapshot);})&&!exists(dir+L"\\missing-image.rbbackup"));
        yes("returning exact object restores original snapshot",MoveFileW(kept_object.c_str(),missing.c_str())&&library::resolve(project).refs==r.refs);
        auto backup=dir+L"\\valid.rbbackup";library::backup(backup,validate_refs_snapshot);
        auto before_restore=library::list(true).size();library::fail_point=3;
        yes("restore publish failure reports failure",rejects([&]{library::restore(backup,validate_refs_snapshot);}));library::fail_point=0;
        yes("failed restore leaves committed library unchanged",library::list(true).size()==before_restore&&library::resolve(project).refs==r.refs);
        auto old=load(r.file);auto bad=old;bad[0]^=1;save((r.file.substr(dir.size()+1)).c_str(),bad);
        yes("damaged index is an error, never empty success",rejects([]{library::list();}));
        library::restore(backup,validate_refs_snapshot);
        yes("explicit backup restore makes valid recovered entries accessible",!library::list().empty());
        auto kept=library::quarantine_files();yes("damaged original remains byte-exact for rollback",kept.size()==1&&load(kept[0])==bad);
        yes("damaged ID cannot fall back to stale auto association",library::resolve(project).id.empty()&&library::blocked(r.id));
        auto repaired_backup=dir+L"\\repaired.rbbackup";library::backup(repaired_backup,validate_refs_snapshot);
        library::test_root=dir+L"\\restored-library";library::restore(repaired_backup,validate_refs_snapshot);
        auto raw=library::quarantine_files();yes("backup retains quarantined original bytes across fresh library restore",raw.size()==1&&load(raw[0])==bad);
    }catch(const std::exception& e){printf("FAIL safety behavior: %s\n",e.what());++failed;}
    return failed?1:0;
}
