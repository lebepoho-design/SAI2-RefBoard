#include "library.h"
#include <cstdio>
#include <exception>
#include <windows.h>
#include <functional>
#include <algorithm>
#include <stdexcept>
static bool throws(const std::function<void()>& f) { try {f();}catch(const std::exception&){return true;}return false; }
static int errors=0;
static void check(const char* s,bool ok){printf("%s %s\n",ok?"PASS":"FAIL",s);errors+=!ok;}
static DWORD child_exit(const std::wstring& exe,const std::wstring& scratch,const wchar_t* mode) {
    auto cmd=L"\""+exe+L"\" \""+scratch+L"\" "+mode;
    STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
    if(CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)) {
        if(WaitForSingleObject(pi.hProcess,15000)==WAIT_OBJECT_0)GetExitCodeProcess(pi.hProcess,&code);
        CloseHandle(pi.hThread);CloseHandle(pi.hProcess);
    }
    return code;
}
static void test_location_move(const std::wstring& scratch,const std::wstring& exe) {
    using namespace library;
    const auto workspace=canonical(scratch);
    test_location_home=workspace+L"\\locations";
    wchar_t other_volume[MAX_PATH]{};
    const DWORD length=GetEnvironmentVariableW(L"REFBOARD_TEST_MOVE_PARENT",other_volume,MAX_PATH);
    if(length>=MAX_PATH)throw std::runtime_error("migration test target path is too long");
    const auto target_parent=length?canonical(other_volume):workspace;
    const auto original=root(),target=target_parent+L"\\new-library",occupied=workspace+L"\\occupied";
    check("migration starts from the existing default location",original==test_location_home+L"\\library");
    auto write=[](const std::wstring& file) {
        HANDLE h=CreateFileW(file.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,0,nullptr);
        if(h==INVALID_HANDLE_VALUE)throw std::runtime_error("cannot create migration fixture");
        DWORD n=0;
        const bool ok=WriteFile(h,"sample",6,&n,nullptr)&&n==6;
        CloseHandle(h);
        if(!ok)throw std::runtime_error("cannot write migration fixture");
    };
    Record r;r.refs={21,22};r=commit(r,0);
    const auto same=commit(r,r.revision,{},CommitMode::reuse_identical);
    check("identical autosave keeps the existing revision and commit file",
          same.revision==r.revision&&same.file==r.file&&list(true).size()==1);
    check("identical autosave still runs its publication check",
          throws([&]{commit(r,r.revision,[]{return false;},CommitMode::reuse_identical);}));
    const auto raw=recovery_dir()+L"\\saved.refs";
    write(raw);describe_recovery(r,raw);
    const auto index=recovery_index();
    check("recovery browser indexes without loading pixels and checks only the selected copy",
          index.size()==1&&index[0].file==raw&&index[0].refs.empty()&&recovery_bytes(raw)==Bytes({'s','a','m','p','l','e'}));
    const auto package=workspace+L"\\location.rbbackup";
    auto validate=[](const Bytes&){};
    backup(package,validate);
    const auto broken_id=new_id();
    write(original+L"\\"+broken_id+L"-1.rbc");
    check("restore creates an absolute-path quarantine receipt",restore(package,validate)>0&&blocked(broken_id));
    CreateDirectoryW(target.c_str(),nullptr);
    CreateDirectoryW(occupied.c_str(),nullptr);
    write(occupied+L"\\keep.txt");
    check("migration refuses overlapping or occupied destinations",
          throws([&]{schedule_move(original);})&&throws([&]{schedule_move(original+L"\\inner");})&&
          throws([&]{schedule_move(occupied);}));
    schedule_move(target);
    check("scheduling leaves live writes on the original library",root()==original&&location().pending==target);
    check("another instance cannot move the library while a session holds it",
          child_exit(exe,scratch,L"--location-shared")==0);
    r.refs={41,42,43};r=commit(r,r.revision);
    const auto count=list(true).size();
    test_restart_location();
    const auto moved=location();
    const auto history=list(true);
    check("restart switches to the selected directory after verification",
          moved.active==target&&moved.pending.empty()&&moved.previous==original&&moved.error.empty());
    check("migration preserves latest writes, history and quarantine",
          history.size()==count&&blocked(broken_id)&&!quarantine_files().empty()&&
          std::any_of(history.begin(),history.end(),[&](const auto& row){
              return row.id==r.id&&row.revision==2&&board_bytes(row)==r.refs;
          }));
    const auto recovery=recovery_records();
    check("migration preserves recovery payload and backup location",
          recovery.size()==1&&recovery[0].refs==Bytes({'s','a','m','p','l','e'})&&last_backup()==package);
    check("migration leaves the original data intact",GetFileAttributesW(raw.c_str())!=INVALID_FILE_ATTRIBUTES&&
          GetFileAttributesW(r.file.c_str())!=INVALID_FILE_ATTRIBUTES);
    check("custom location writes plain-Chinese keep-folder note",
          GetFileAttributesW((test_location_home+L"\\请勿删除此文件夹（记录参考图位置）.txt").c_str())!=INVALID_FILE_ATTRIBUTES);
    const uint64_t prev_bytes=previous_location_bytes();
    const uint64_t cleaned_prev=clean_previous_location();
    check("clean_previous_location deletes old copy, frees space, and keeps active library and config",
          prev_bytes>0&&cleaned_prev==prev_bytes&&location().previous.empty()&&location().active==target&&
          GetFileAttributesW(original.c_str())==INVALID_FILE_ATTRIBUTES&&
          GetFileAttributesW((test_location_home+L"\\library-location.bin").c_str())!=INVALID_FILE_ATTRIBUTES&&
          list().size()>=1);
    r.refs={91,92,93,94};r=commit(r,r.revision);
    const auto preview=prune_history({},true);
    const auto pruned=prune_history({},false);
    const auto after_prune=list(true);
    check("prune_history removes old revisions and unreferenced objects while keeping latest board, shared restore blobs, and quarantine",
          preview.removed_commits>=2&&pruned.removed_commits==preview.removed_commits&&pruned.removed_objects>=1&&
          blocked(broken_id)&&
          std::all_of(after_prune.begin(),after_prune.end(),[](const auto& row){return !board_bytes(row).empty();})&&
          std::none_of(after_prune.begin(),after_prune.end(),[&](const auto& row){return row.id==r.id&&row.revision<3;})&&
          std::any_of(after_prune.begin(),after_prune.end(),[&](const auto& row){return row.id==r.id&&row.revision==3&&board_bytes(row)==r.refs;}));
    Record extra;extra.refs=Bytes(70000,0x5a);extra=commit(extra,0);
    check("delete_records refuses deleting an actively open library_id",
          throws([&]{delete_records({extra.file},{extra.id});}));
    const auto del=delete_records({extra.file},{});
    const auto after_del=list(true,false);
    check("delete_records deletes closed entry and sweeps its exclusive object chunks",
          del.removed_commits==1&&del.removed_objects>=2&&
          std::none_of(after_del.begin(),after_del.end(),[&](const auto& row){return row.id==extra.id;}));

    const auto raced=workspace+L"\\target-changed";
    schedule_move(raced);
    CreateDirectoryW(raced.c_str(),nullptr);write(raced+L"\\keep.txt");
    test_restart_location();
    check("a destination changed after scheduling cannot replace the live location",
          root()==target&&!location().error.empty()&&GetFileAttributesW((raced+L"\\keep.txt").c_str())!=INVALID_FILE_ATTRIBUTES);
    test_restart_location();
    test_location_home.clear();
}
int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 80;
    library::test_root = argv[1];
    try {
        if(argc==3) {
            if(std::wstring(argv[2])==L"--location-shared") {
                library::test_location_home=library::canonical(argv[1])+L"\\locations";
                std::wstring deferred_target;
                return library::root()==library::test_location_home+L"\\library"&&
                       !library::location().pending.empty()&&
                       library::location().deferred&&
                       library::consume_deferred_move_notice(&deferred_target)&&
                       !deferred_target.empty()&&
                       !library::consume_deferred_move_notice(&deferred_target)?0:83;
            }
            auto all=library::list();
            if(std::wstring(argv[2])==L"--crash") {library::fail_point=4;all[0].refs={9};library::commit(all[0],all[0].revision);return 81;}
            check("fresh process reads last committed bytes",all.size()==1&&all[0].refs==library::Bytes({1,2,3,4}));return errors?1:0;
        }
        library::Record r;
        r.refs = {1, 2, 3, 4};
        r = library::commit(r, 0);
        auto records = library::list();
        if (r.id.empty() || r.revision != 1 || records.size() != 1 || records[0].refs != r.refs) {
            puts("FAIL immutable library commit/reopen bytes"); return 1;
        }
        puts("PASS immutable library commit/reopen bytes");
        for(int point:{1,2,3}) {
            library::fail_point=point;auto changed=r;changed.refs={9};
            check("write/flush/rename fault is reported",throws([&]{library::commit(changed,r.revision);}));
            library::fail_point=0;
            check("failed transaction keeps previous bytes and generation",library::list()[0].revision==1&&library::list()[0].refs==r.refs);
        }
        wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);
        for(const wchar_t* mode:{L"--read",L"--crash",L"--read"}) {
            check("actual separate process exit/reopen or interrupted commit",
                  child_exit(exe,library::test_root,mode)==(std::wstring(mode)==L"--crash"?73:0));
        }
        auto p=std::wstring(argv[1])+L"\\work.sai2";
        HANDLE f=CreateFileW(p.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,0,nullptr);DWORD n=0;
        if(f==INVALID_HANDLE_VALUE)return 82;WriteFile(f,"synthetic",9,&n,nullptr);CloseHandle(f);
        r.path=library::canonical(p);r.identity=library::identity(p);r=library::commit(r,1);
        check("same path plus file evidence reopens same library ID",library::resolve(p).id==r.id);
        auto copy=p+L".copy.sai2";CopyFileW(p.c_str(),copy.c_str(),TRUE);
        check("same bytes copied to new path never auto-bind",library::resolve(copy).id.empty());
        auto moved=p+L".moved.sai2";MoveFileW(p.c_str(),moved.c_str());
        check("same FileID at new path requires explicit recovery",library::resolve(moved).id.empty());
        CopyFileW(copy.c_str(),p.c_str(),TRUE);
        check("replacement at same path cannot bind by path alone",library::resolve(p).id.empty());
        check("late stale instance CAS rejected",throws([&]{library::commit(r,1);}));
        check("history retained after new revision",library::list(true).size()==2);
        test_location_move(library::test_root,exe);
        return errors?1:0;
    } catch (const std::exception& e) { printf("FAIL library behavior: %s\n", e.what()); return 1; }
}
