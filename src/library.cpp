#include "library.h"
#include "refcore.h"
#include "refsfile.h"
#include <windows.h>
#include <shlobj.h>
#include <bcrypt.h>
#include <tlhelp32.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
namespace library {
thread_local std::function<bool()> cancelled;
void check_cancel(){if(cancelled&&cancelled())throw std::runtime_error("operation cancelled; committed data retained");}
#ifdef REFBOARD_TEST
std::wstring test_root;
std::wstring test_location_home;
int fail_point = 0;
uint64_t test_package_limit = 0;
std::function<void()> test_package_before_open;
std::function<void(const std::wstring&)> test_directory_held;
#endif
namespace {
constexpr uint64_t LIMIT = 512ull << 20;
// Sanity bounds only. History is never truncated: every auto-save is a commit, so a count limit on
// commit files would stop saving after long use. These bounds fail loudly, never silently.
constexpr size_t FILE_LIMIT = 1000000;    // commit or recovery files read by one enumeration
constexpr size_t MEMBER_LIMIT = 1000000;  // members in one package (each also costs >= 12 bytes)
struct Damaged : std::runtime_error { using std::runtime_error::runtime_error; };
[[noreturn]] void damaged(const char* s) { throw Damaged(s); }
[[noreturn]] void bad(const char* s) { throw std::runtime_error(s); }
std::string utf8(const std::wstring& w) {
    if(w.empty())return {};int n=WideCharToMultiByte(CP_UTF8,0,w.data(),int(w.size()),nullptr,0,nullptr,nullptr);
    std::string s(size_t(n>0?n:0),'\0');if(n>0)WideCharToMultiByte(CP_UTF8,0,w.data(),int(w.size()),s.data(),n,nullptr,nullptr);return s;
}
// A user-visible failure (UTF-8 in what(), shown through library::message).
[[noreturn]] void refuse(const std::wstring& s) { throw std::runtime_error(utf8(s)); }
[[noreturn]] void too_many_files(const wchar_t* what) {
    refuse(std::wstring(L"资料库")+what+L"超过 "+std::to_wstring(FILE_LIMIT)+L" 个，已停止读取以免耗尽内存；现有资料未改动。\n请关闭 SAI 后把整个资料库文件夹复制保存：\n"+root());
}
struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE x = INVALID_HANDLE_VALUE) : h(x) {}
    ~Handle() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    Handle(const Handle&) = delete;
};
template<class T> void put(Bytes& b, T v) {
    auto p = reinterpret_cast<const uint8_t*>(&v); b.insert(b.end(), p, p + sizeof v);
}
void text(Bytes& b, const std::wstring& s) {
    if (s.size() > 4096) damaged("text limit");
    put(b, uint32_t(s.size()));
    for (wchar_t c : s) put(b, uint16_t(c));
}
struct Cursor {
    const Bytes& b; size_t at = 0;
    template<class T> T get() {
        if (at > b.size() || sizeof(T) > b.size() - at) damaged("truncated data");
        T v; memcpy(&v, b.data() + at, sizeof v); at += sizeof v; return v;
    }
    std::wstring str() {
        uint32_t n = get<uint32_t>(); if (n > 4096) damaged("text limit");
        std::wstring s; for (uint32_t i=0; i<n; ++i) { auto c=get<uint16_t>(); if (!c) damaged("NUL text"); s += wchar_t(c); } return s;
    }
    Bytes bytes() {
        uint64_t n = get<uint64_t>(); if (n > LIMIT || n > b.size() - at) damaged("size limit or truncation");
        Bytes out(b.begin()+at,b.begin()+at+size_t(n)); at += size_t(n); return out;
    }
};
std::array<uint8_t,32> digest(const Bytes& b) {
    BCRYPT_ALG_HANDLE a = nullptr; BCRYPT_HASH_HANDLE h = nullptr;
    std::array<uint8_t,32> out{};
    if (BCryptOpenAlgorithmProvider(&a,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0) bad("SHA provider failed");
    bool ok = BCryptCreateHash(a,&h,nullptr,0,nullptr,0,0)>=0;
    for(size_t i=0; ok && i<b.size();) {
        ULONG n=ULONG(std::min<size_t>(b.size()-i,1u<<20));
        ok=BCryptHashData(h,const_cast<PUCHAR>(b.data()+i),n,0)>=0; i+=n;
    }
    ok = ok && BCryptFinishHash(h,out.data(),ULONG(out.size()),0)>=0;
    if(h) BCryptDestroyHash(h); BCryptCloseAlgorithmProvider(a,0);
    if(!ok) bad("SHA computation failed"); return out;
}
void seal(Bytes& b) { auto d=digest(b); b.insert(b.end(),d.begin(),d.end()); }
void verify(Bytes& b) {
    if(b.size()<32) damaged("missing SHA");
    std::array<uint8_t,32> saved; memcpy(saved.data(),b.data()+b.size()-32,32); b.resize(b.size()-32);
    if(saved!=digest(b)) damaged("SHA mismatch: library data damaged");
}
bool id_ok(const std::wstring& id) { return id.size()==32 && id.find_first_not_of(L"0123456789abcdef")==std::wstring::npos; }
std::wstring filename(const Record& r) { return r.id+L"-"+std::to_wstring(r.revision)+L".rbc"; }
void store_objects(Record&);
Bytes materialize(const Record&,const std::function<Bytes(const std::wstring&)>&);
Bytes object_read(const std::wstring&);
Bytes encode_index(const Record& r,bool chunked) {
    Bytes b={'R','B','L','C','O','M','1',0}; put(b,uint32_t(2));
    text(b,r.id);put(b,r.revision);put(b,r.time);text(b,r.path);text(b,r.identity);text(b,r.supersedes);
    if(r.refs.size()>LIMIT-16384) bad("board exceeds 512 MiB limit");
    put(b,uint32_t(chunked?1:0));
    if(chunked){put(b,r.payload_size);put(b,uint32_t(r.objects.size()));for(const auto& id:r.objects)text(b,id);}
    else{put(b,uint64_t(r.refs.size()));b.insert(b.end(),r.refs.begin(),r.refs.end());}
    seal(b);return b;
}
Bytes encode(Record r,bool chunked=false) {
    if(chunked)store_objects(r);
    return encode_index(r,chunked);
}
Record decode(Bytes b) {
    verify(b); Cursor c{b};
    for(char ch:std::string("RBLCOM1\0",8)) if(c.get<uint8_t>()!=uint8_t(ch)) bad("unknown library format");
    auto version=c.get<uint32_t>();if(version!=1&&version!=2) bad("unknown library version");
    Record r; r.id=c.str();r.revision=c.get<uint64_t>();r.time=c.get<uint64_t>();r.path=c.str();r.identity=c.str();r.supersedes=c.str();
    auto mode=version==1?0:c.get<uint32_t>();
    if(!mode)r.refs=c.bytes();
    else if(mode==1){r.payload_size=c.get<uint64_t>();auto n=c.get<uint32_t>();
        if(r.payload_size>LIMIT||n>8192||n!=(r.payload_size+65535)/65536)damaged("object count or payload limit");
        for(uint32_t i=0;i<n;++i){auto id=c.str();if(id.size()!=64||id.find_first_not_of(L"0123456789abcdef")!=std::wstring::npos)damaged("invalid object ID");r.objects.push_back(id);}}
    else bad("unknown storage mode");
    if(!r.supersedes.empty()&&(!id_ok(r.supersedes)||r.supersedes==r.id))damaged("invalid superseded ID");
    if(c.at!=b.size() || !id_ok(r.id) || !r.revision || r.revision>1000000000) damaged("invalid library index"); return r;
}
// Every ancestor stays open without DELETE sharing while IO uses its children. A junction
// cannot be substituted between validation and creation/rename. UNC/device/long paths fail closed.
struct Dirs {
    std::vector<HANDLE> held;
    ~Dirs(){for(auto h:held) CloseHandle(h);}
    void hold(const std::wstring& path,bool create) {
        std::wstring p=canonical(path);
        for(size_t end=3;;) {
            end=p.find(L'\\',end); const std::wstring part=p.substr(0,end);
            if(create && !CreateDirectoryW(part.c_str(),nullptr) && GetLastError()!=ERROR_ALREADY_EXISTS) bad("cannot create library directory");
            HANDLE h=CreateFileW(part.c_str(),FILE_LIST_DIRECTORY|FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
            if(h==INVALID_HANDLE_VALUE) bad("cannot lock directory");
            held.push_back(h); BY_HANDLE_FILE_INFORMATION info{};
            if(!GetFileInformationByHandle(h,&info) || !(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)) bad("reparse directory rejected");
            if(end==std::wstring::npos) break; ++end;
        }
#ifdef REFBOARD_TEST
        if(test_directory_held)test_directory_held(p);
#endif
    }
};
Bytes read_handle(HANDLE h,uint64_t limit=LIMIT) {
    LARGE_INTEGER size{}; if(!GetFileSizeEx(h,&size)||size.QuadPart<0||uint64_t(size.QuadPart)>limit) bad("file size limit");
    check_cancel();Bytes b(size_t(size.QuadPart)); size_t pos=0;
    while(pos<b.size()) { check_cancel();DWORD n=0; if(!ReadFile(h,b.data()+pos,DWORD(std::min<size_t>(b.size()-pos,1u<<20)),&n,nullptr)||!n) bad("read failed");pos+=n; } return b;
}
Bytes read(const std::wstring& p,uint64_t limit=LIMIT) {
    Handle h(CreateFileW(p.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if(h.h==INVALID_HANDLE_VALUE||!GetFileInformationByHandle(h.h,&info)||(info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY))) bad("read denied or reparse file");
    return read_handle(h.h,limit);
}
std::vector<std::wstring> matching(const std::wstring&,const std::wstring&);

std::vector<Record> scan(bool history,bool expand=false) {
    std::vector<Record> all;std::map<std::wstring,Record> latest;std::vector<std::wstring> dirs{root()};
    WIN32_FIND_DATAW bd{};HANDLE batches=FindFirstFileW((root()+L"\\batch-*").c_str(),&bd);
    if(batches!=INVALID_HANDLE_VALUE) {
        do {if(!(bd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)||(bd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)){FindClose(batches);bad("unsafe restore batch");}
            dirs.push_back(root()+L"\\"+bd.cFileName);
        }while(FindNextFileW(batches,&bd));FindClose(batches);
    }else if(GetLastError()!=ERROR_FILE_NOT_FOUND)bad("batch enumeration failed");
    std::set<std::wstring> ignored;
    for(const auto& dir:dirs)for(const auto& marker:matching(dir,L"ignored-*.marker")) {
        auto bytes=read(marker);verify(bytes);Cursor c{bytes};auto path=c.str();
        if(c.at!=bytes.size()||canonical(path)!=path||path.compare(0,root().size()+1,root()+L"\\"))bad("invalid quarantine receipt");
        ignored.insert(path);
    }
    std::map<std::wstring,bool> seen;size_t files=0;
    for(const auto& dir:dirs) {
        Dirs guard;guard.hold(dir,false);WIN32_FIND_DATAW fd{};HANDLE h=FindFirstFileW((dir+L"\\*.rbc").c_str(),&fd);
        if(h==INVALID_HANDLE_VALUE){if(GetLastError()!=ERROR_FILE_NOT_FOUND)bad("library enumeration failed");continue;}
        try {
            do {
                check_cancel();if(++files>FILE_LIMIT)too_many_files(L"提交文件");if(ignored.count(dir+L"\\"+fd.cFileName))continue;auto r=decode(read(dir+L"\\"+fd.cFileName));
                if(filename(r)!=fd.cFileName||seen[filename(r)])bad("index filename mismatch or duplicate revision");seen[filename(r)]=true;
                r.file=dir+L"\\"+fd.cFileName;
                if(history){all.push_back(std::move(r));continue;}
                // Current entries only: memory grows with documents, not with their history.
                auto it=latest.find(r.id);if(it==latest.end())latest.emplace(r.id,std::move(r));else if(it->second.revision<r.revision)it->second=std::move(r);
            }while(FindNextFileW(h,&fd));if(GetLastError()!=ERROR_NO_MORE_FILES)bad("library enumeration interrupted");
        }catch(...){FindClose(h);throw;}FindClose(h);
    }
    if(!history)for(auto& p:latest)all.push_back(std::move(p.second));
    if(expand)for(auto& r:all)if(!r.objects.empty())r.refs=materialize(r,object_read);
    return all;
}
void atomic_new(const std::wstring& to,const Bytes& b,bool replace=false) {
    check_cancel();
    Dirs dirs;dirs.hold(to.substr(0,to.find_last_of(L'\\')),false);
    const auto tmp=to+L"."+new_id()+L".tmp";
    struct Pending {std::wstring path;bool owned=false;~Pending(){if(owned)DeleteFileW(path.c_str());}} cleanup{tmp};
    {
        Handle h(CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr));
        if(h.h==INVALID_HANDLE_VALUE) bad("create failed");
        cleanup.owned=true;
        size_t pos=0;bool ok=true;
        while(ok&&pos<b.size()) {check_cancel();DWORD n=0;
#ifdef REFBOARD_TEST
            if(fail_point==1){SetLastError(ERROR_DISK_FULL);ok=false;break;}
#endif
            ok=WriteFile(h.h,b.data()+pos,DWORD(std::min<size_t>(b.size()-pos,1u<<20)),&n,nullptr)&&n;pos+=n;
        }
#ifdef REFBOARD_TEST
        if(fail_point==2) ok=false;
#endif
        if(!ok||!FlushFileBuffers(h.h)) bad("write/flush failed; previous commit retained");
    }
    if(read(tmp)!=b) bad("write verification failed");
#ifdef REFBOARD_TEST
    if(fail_point==3) bad("rename/index commit failed; previous commit retained");
    if(fail_point==4) ExitProcess(73); // abrupt process death after data flush, before commit
#endif
    const DWORD flags=MOVEFILE_WRITE_THROUGH|(replace?MOVEFILE_REPLACE_EXISTING:0);
    check_cancel();if(!MoveFileExW(tmp.c_str(),to.c_str(),flags)) bad("commit rename failed or destination exists");
    cleanup.owned=false;
}
std::wstring hash_name(const Bytes& b){auto hash=digest(b);std::wstring out;for(auto c:hash){out+=L"0123456789abcdef"[c>>4];out+=L"0123456789abcdef"[c&15];}return out;}
Bytes object_read(const std::wstring& id){Dirs d;d.hold(root()+L"\\objects",false);return read(root()+L"\\objects\\"+id+L".blob",65536);}
Bytes materialize(const Record& r,const std::function<Bytes(const std::wstring&)>& loader) {
    if(r.objects.empty())return r.refs;Bytes out;out.reserve(size_t(r.payload_size));
    for(const auto& id:r.objects){auto part=loader(id);const auto wanted=std::min<uint64_t>(65536,r.payload_size-out.size());
        if(part.size()!=wanted||hash_name(part)!=id)damaged("missing/damaged immutable object");out.insert(out.end(),part.begin(),part.end());}
    if(out.size()!=r.payload_size)damaged("incomplete object list");return out;
}
void store_objects(Record& r) {
    if(r.refs.size()>LIMIT-16384)bad("board size limit");Dirs d;d.hold(root()+L"\\objects",true);r.objects.clear();r.payload_size=r.refs.size();
    for(size_t at=0;at<r.refs.size();at+=65536){Bytes part(r.refs.begin()+at,r.refs.begin()+std::min(r.refs.size(),at+65536));auto id=hash_name(part);auto p=root()+L"\\objects\\"+id+L".blob";
        auto attr=GetFileAttributesW(p.c_str());if(attr!=INVALID_FILE_ATTRIBUTES){if(read(p,65536)!=part)bad("object checksum conflict");}
        else{auto e=GetLastError();if(e!=ERROR_FILE_NOT_FOUND)bad("cannot inspect object");atomic_new(p,part);}r.objects.push_back(id);}
}
}
std::wstring message(const std::exception& e) {
    const char* s=e.what();const int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s,-1,nullptr,0);
    if(n<=0)return std::wstring(s,s+strlen(s));  // not UTF-8: plain ASCII diagnostics as before
    std::wstring w(size_t(n-1),L'\0');MultiByteToWideChar(CP_UTF8,0,s,-1,w.data(),n);return w;
}
uint64_t package_limit() {
#ifdef REFBOARD_TEST
    if(test_package_limit) return test_package_limit;
#endif
    return LIMIT;
}
std::wstring canonical(const std::wstring& input) {
    if(input.empty()||input.size()>230||input.find(L'\0')!=std::wstring::npos) bad("empty or long path");
    std::wstring p=input;std::replace(p.begin(),p.end(),L'/',L'\\');
    if(p.size()<3||p[1]!=L':'||p[2]!=L'\\'||p.find(L':',2)!=std::wstring::npos||!iswalpha(p[0])) bad("only local drive paths supported");
    wchar_t out[260];DWORD n=GetFullPathNameW(p.c_str(),260,out,nullptr);if(!n||n>230) bad("invalid or long path");
    p.assign(out,n);while(p.size()>3&&p.back()==L'\\')p.pop_back();return p;
}
namespace {
std::wstring location_home() {
#ifdef REFBOARD_TEST
    if(!test_location_home.empty())return canonical(test_location_home);
#endif
    PWSTR base=nullptr;
    if(FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData,0,nullptr,&base))) bad("LocalAppData unavailable");
    std::wstring p(base);CoTaskMemFree(base);return canonical(p+L"\\SAI2-RefBoard");
}

std::wstring parent_of(const std::wstring& path) {
    const auto last=path.find_last_of(L'\\');
    return path.substr(0,last==2?3:last);
}
bool same_location(const std::wstring& a,const std::wstring& b) {return !_wcsicmp(a.c_str(),b.c_str());}
bool inside_location(const std::wstring& p,const std::wstring& dir) {
    return p.size()>dir.size() && p[dir.size()]==L'\\' && !_wcsnicmp(p.c_str(),dir.c_str(),dir.size());
}

DWORD location_attributes(const std::wstring& p) {
    auto a=GetFileAttributesW(p.c_str());
    if(a==INVALID_FILE_ATTRIBUTES && GetLastError()!=ERROR_FILE_NOT_FOUND && GetLastError()!=ERROR_PATH_NOT_FOUND)
        bad("cannot inspect library location");
    return a;
}
Location read_location(const std::wstring& home) {
    const auto file=home+L"\\library-location.bin";
    if(location_attributes(file)==INVALID_FILE_ATTRIBUTES)return {home+L"\\library",{},{},{}};
    auto bytes=read(file,32768);verify(bytes);Cursor c{bytes};
    if(c.get<uint32_t>()!=1)bad("unsupported library location settings");
    Location at{canonical(c.str()),c.str(),c.str(),c.str()};
    if(c.at!=bytes.size())bad("invalid library location settings");
    if(!at.pending.empty())at.pending=canonical(at.pending);
    return at;
}
void write_location(const std::wstring& home,const Location& at) {
    Bytes bytes;put(bytes,uint32_t(1));text(bytes,at.active);text(bytes,at.pending);
    text(bytes,at.previous);text(bytes,at.error);seal(bytes);
    atomic_new(home+L"\\library-location.bin",bytes,true);
    const auto note_path=home+L"\\请勿删除此文件夹（记录参考图位置）.txt";
    if(!same_location(at.active,home+L"\\library")||!at.pending.empty()) {
        const std::wstring target=at.pending.empty()?at.active:at.pending;
        const std::wstring msg=L"【请勿删除此文件夹】\r\n"
            L"此文件夹仅占几 KB，用于记录 SAI2 参考图板的自定义保存位置：\r\n"+target+
            L"\r\n如果删除此文件夹，插件下次启动将找不到你的自定义资料库目录。\r\n"
            L"如需释放搬家前旧资料库占用的 C 盘空间，请在 SAI2 参考图菜单中点击“清理搬家留下的旧资料库副本”。\r\n";
        const auto u8=utf8(msg);
        Bytes note(u8.begin(),u8.end());
        try{atomic_new(note_path,note,true);}catch(const std::exception&){}
    }else{
        DeleteFileW(note_path.c_str());
    }
}

struct LocationLock {
    HANDLE file;
    OVERLAPPED range{};
    bool locked;
    LocationLock(HANDLE h,DWORD offset,DWORD flags):file(h) {
        range.Offset=offset;
        locked=LockFileEx(file,flags,0,1,0,&range)!=FALSE;
    }
    ~LocationLock(){if(locked)UnlockFileEx(file,0,1,0,&range);}
    LocationLock(const LocationLock&)=delete;
    void keep_until_handle_closes(){locked=false;}
};
HANDLE open_location_lock(const std::wstring& home) {
    Handle file(CreateFileW((home+L"\\library-location.lock").c_str(),GENERIC_READ|GENERIC_WRITE,
        FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_ALWAYS,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if(file.h==INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file.h,&info) ||
        (info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)))bad("cannot lock library location settings");
    const HANDLE handle=file.h;file.h=INVALID_HANDLE_VALUE;return handle;
}

void each_location_entry(const std::wstring& dir,const std::function<void(const WIN32_FIND_DATAW&)>& visit) {
    WIN32_FIND_DATAW fd{};
    HANDLE find=FindFirstFileW((dir+L"\\*").c_str(),&fd);
    if(find==INVALID_HANDLE_VALUE){if(GetLastError()==ERROR_FILE_NOT_FOUND)return;bad("cannot enumerate library for migration");}
    try {
        do {
            if(wcscmp(fd.cFileName,L".") && wcscmp(fd.cFileName,L".."))visit(fd);
        }while(FindNextFileW(find,&fd));
        if(GetLastError()!=ERROR_NO_MORE_FILES)bad("migration enumeration interrupted");
    }catch(...){FindClose(find);throw;}
    FindClose(find);
}
std::wstring resolved_directory(const Dirs& guard) {
    wchar_t out[270]{};
    const DWORD size=GetFinalPathNameByHandleW(guard.held.back(),out,DWORD(sizeof out/sizeof out[0]),FILE_NAME_NORMALIZED);
    if(size<7||size>=sizeof out/sizeof out[0]||wcsncmp(out,L"\\\\?\\",4))bad("cannot verify the local directory path");
    return canonical(out+4);
}
void validate_move(const std::wstring& home,const std::wstring& source,const std::wstring& to) {
    // Leave room for restore batches, quarantine receipts and their atomic temporary names.
    if(to.size()<4 || to.size()>125)refuse(L"请选择路径较短的本地文件夹，不能直接选择盘符根目录。");
    const auto drive=GetDriveTypeW(to.substr(0,3).c_str());
    if(drive!=DRIVE_FIXED && drive!=DRIVE_REMOVABLE)refuse(L"请选择可用的本地磁盘。");
    Dirs parent;parent.hold(parent_of(to),false);
    const auto parent_path=resolved_directory(parent);
    auto destination=parent_path+(parent_path.back()==L'\\'?L"":L"\\")+to.substr(to.find_last_of(L'\\')+1);
    if(location_attributes(to)!=INVALID_FILE_ATTRIBUTES) {
        Dirs target;target.hold(to,false);
        destination=resolved_directory(target);
        each_location_entry(to,[](const auto&){refuse(L"目标文件夹必须为空。已有文件不会合并或覆盖。");});
    }
    auto current=source;
    if(location_attributes(source)!=INVALID_FILE_ATTRIBUTES) {
        Dirs source_guard;source_guard.hold(source,false);current=resolved_directory(source_guard);
    }
    Dirs config;config.hold(home,false);const auto config_path=resolved_directory(config);
    if(same_location(current,destination)||inside_location(destination,current)||inside_location(current,destination)||
       same_location(config_path,destination)||inside_location(config_path,destination))
        refuse(L"目标不能与当前资料库或其上下级目录重叠。");
}

struct MigrationStage {
    std::vector<std::wstring> files,dirs;
    std::vector<uint8_t> buffer=std::vector<uint8_t>(128u<<10);
    std::vector<uint8_t> verified=std::vector<uint8_t>(128u<<10);
    bool published=false;
    ~MigrationStage(){
        if(published)return;
        for(auto it=files.rbegin();it!=files.rend();++it)DeleteFileW(it->c_str());
        for(auto it=dirs.rbegin();it!=dirs.rend();++it)RemoveDirectoryW(it->c_str());
    }
    void create(const std::wstring& dir) {
        if(!CreateDirectoryW(dir.c_str(),nullptr))bad("cannot create migration staging directory");
        dirs.push_back(dir);
    }
};

void copy_location_file(const std::wstring& from,const std::wstring& to,MigrationStage& stage) {
    Handle in(CreateFileW(from.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if(in.h==INVALID_HANDLE_VALUE || !GetFileInformationByHandle(in.h,&info) ||
       (info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)))bad("unsafe or locked library file");
    Handle out(CreateFileW(to.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr));
    if(out.h==INVALID_HANDLE_VALUE)bad("cannot create migrated file");
    stage.files.push_back(to);
    auto& buffer=stage.buffer;
    auto& verified=stage.verified;
    auto read_chunk=[](HANDLE file,std::vector<uint8_t>& bytes) {
        DWORD read=0;if(!ReadFile(file,bytes.data(),DWORD(bytes.size()),&read,nullptr))bad("migration read failed");return read;
    };
    while(const DWORD n=read_chunk(in.h,buffer)) {
        DWORD written=0;
        if(!WriteFile(out.h,buffer.data(),n,&written,nullptr)||written!=n)bad("migration copy failed");
    }
    if(!SetFileTime(out.h,&info.ftCreationTime,nullptr,&info.ftLastWriteTime)||!FlushFileBuffers(out.h))
        bad("migration flush failed");
    LARGE_INTEGER zero{};
    if(!SetFilePointerEx(in.h,zero,nullptr,FILE_BEGIN)||!SetFilePointerEx(out.h,zero,nullptr,FILE_BEGIN))
        bad("cannot verify migrated file");
    for(;;) {
        const DWORD n=read_chunk(in.h,buffer);
        if(read_chunk(out.h,verified)!=n||memcmp(buffer.data(),verified.data(),n))bad("migration verification failed");
        if(!n)break;
    }
}

void copy_location_tree(const std::wstring& source,const std::wstring& to,const std::wstring& from,
                        const std::wstring& stage_path,MigrationStage& stage,size_t& count) {
    Dirs guard;guard.hold(from,false);guard.hold(stage_path,false);
    each_location_entry(from,[&](const WIN32_FIND_DATAW& fd) {
        if(++count>FILE_LIMIT)bad("migration file count limit");
        const std::wstring name=fd.cFileName;
        if(same_location(from,source)&&same_location(name,L"library.lock"))return;
        if(fd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)bad("reparse library entry");
        const auto item=from+L"\\"+name,dest=stage_path+L"\\"+name;
        if(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) {
            stage.create(dest);copy_location_tree(source,to,item,dest,stage,count);
        }else if((same_location(from,source)||(parent_of(from)==source && from.substr(source.size()+1).rfind(L"batch-",0)==0))&&
                 name.rfind(L"ignored-",0)==0&&
                 name.size()>7&&name.compare(name.size()-7,7,L".marker")==0) {
            // Old quarantine receipts contain an absolute path into the source library.
            auto bytes=read(item,32768);verify(bytes);Cursor c{bytes};auto path=c.str();
            if(c.at!=bytes.size()||canonical(path)!=path||!inside_location(path,source))bad("invalid quarantine receipt");
            Bytes rewritten;text(rewritten,to+path.substr(source.size()));seal(rewritten);
            atomic_new(dest,rewritten);stage.files.push_back(dest);
        }else copy_location_file(item,dest,stage);
    });
}

void publish_location(const std::wstring& source,const std::wstring& to) {
    Dirs parent;parent.hold(parent_of(to),false);
    MigrationStage stage;
    const auto path=parent_of(to)+(parent_of(to).back()==L'\\'?L"":L"\\")+L".rb-move-"+new_id();
    stage.create(path);
    if(location_attributes(source)!=INVALID_FILE_ATTRIBUTES) {
        size_t count=0;copy_location_tree(source,to,source,path,stage,count);
    }
    if(location_attributes(to)!=INVALID_FILE_ATTRIBUTES) {
        // Remove only the empty directory the user selected. A concurrent addition makes this fail.
        Handle empty(CreateFileW(to.c_str(),FILE_READ_ATTRIBUTES|DELETE,FILE_SHARE_READ|FILE_SHARE_WRITE,
            nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        FILE_DISPOSITION_INFO disposition{TRUE};
        if(empty.h==INVALID_HANDLE_VALUE||!GetFileInformationByHandle(empty.h,&info)||
           !(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)||(info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)||
           !SetFileInformationByHandle(empty.h,FileDispositionInfo,&disposition,sizeof disposition))
            bad("destination is no longer an empty directory");
    }
    if(!MoveFileExW(path.c_str(),to.c_str(),MOVEFILE_WRITE_THROUGH))bad("cannot publish the migrated directory");
    stage.published=true;
}

bool other_sai_running() {
#ifdef REFBOARD_TEST
    return false;
#else
    Handle processes(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0));
    PROCESSENTRY32W row{sizeof row};
    if(processes.h==INVALID_HANDLE_VALUE||!Process32FirstW(processes.h,&row))return true;
    do {
        if(row.th32ProcessID!=GetCurrentProcessId()&&!_wcsicmp(row.szExeFile,L"sai2.exe"))return true;
    }while(Process32NextW(processes.h,&row));
    return GetLastError()!=ERROR_NO_MORE_FILES;
#endif
}

struct MigrationBanner {
#if !defined(REFBOARD_TEST) && !defined(REFBOARD_PROBE)
    HANDLE stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    std::thread worker;
    explicit MigrationBanner(const std::wstring& target) {
        if(!stop)return;
        worker=std::thread([this,target]{
            if(WaitForSingleObject(stop,500)!=WAIT_TIMEOUT)return;
            const std::wstring text=L"正在搬迁参考图资料库并校验文件完整性，请稍候…\n目标位置："+target;
            HWND banner=CreateWindowExW(WS_EX_TOPMOST|WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,L"STATIC",text.c_str(),
                WS_POPUP|WS_CAPTION|WS_VISIBLE|SS_LEFT,120,120,520,86,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
            if(banner) {
                SetWindowTextW(banner,L"SAI2 参考图板 · 正在搬迁资料库");
                SendMessageW(banner,WM_SETFONT,WPARAM(GetStockObject(DEFAULT_GUI_FONT)),TRUE);
            }
            while(WaitForSingleObject(stop,50)==WAIT_TIMEOUT) {
                MSG msg{};
                while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageW(&msg);}
            }
            if(banner&&IsWindow(banner))DestroyWindow(banner);
        });
    }
    ~MigrationBanner() {
        if(stop){SetEvent(stop);if(worker.joinable())worker.join();CloseHandle(stop);}
    }
#else
    explicit MigrationBanner(const std::wstring&) {}
#endif
};

struct LocationSession {
    std::wstring home=location_home(),active,error,deferred_target;
    bool deferred=false,deferred_notified=false;
    Dirs home_guard,active_guard;
    Handle lock;
    LocationSession() {
        home_guard.hold(home,true);
        lock.h=open_location_lock(home);
        LocationLock settings(lock.h,1,LOCKFILE_EXCLUSIVE_LOCK);
        if(!settings.locked)bad("cannot read library location settings");
        auto at=read_location(home);
        if(!at.pending.empty()) {
            LocationLock exclusive(lock.h,0,LOCKFILE_FAIL_IMMEDIATELY|LOCKFILE_EXCLUSIVE_LOCK);
            if(exclusive.locked&&!other_sai_running()) {
                try {
                    validate_move(home,at.active,at.pending);
                    Dirs source_guard;
                    Handle source_lock;
                    if(location_attributes(at.active)!=INVALID_FILE_ATTRIBUTES) {
                        source_guard.hold(at.active,false);
                        source_lock.h=CreateFileW((at.active+L"\\library.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,
                            nullptr,OPEN_ALWAYS,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
                        BY_HANDLE_FILE_INFORMATION info{};
                        if(source_lock.h==INVALID_HANDLE_VALUE||!GetFileInformationByHandle(source_lock.h,&info)||
                           (info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)))bad("source library is busy");
                    }else if(!same_location(at.active,home+L"\\library"))bad("current custom library is unavailable");
                    {
                        MigrationBanner banner(at.pending);
                        publish_location(at.active,at.pending);
                    }
                    Location moved{at.pending,{},at.active,{}};
                    write_location(home,moved);
                    at=std::move(moved);
                }catch(const std::exception& e) {
                    error=at.pending+L"\n"+message(e);
                    at.error=error;at.pending.clear();
                    try{write_location(home,at);}catch(const std::exception&){}
                }
            }else{
                deferred=true;
                deferred_target=at.pending;
            }
        }
        LocationLock lease(lock.h,0,0);
        if(!lease.locked)bad("cannot protect the active library location");
        lease.keep_until_handle_closes();
        active=at.active;
        if(!same_location(active,home+L"\\library"))active_guard.hold(active,false);
    }
    ~LocationSession() {
        OVERLAPPED lease{};
        UnlockFileEx(lock.h,0,1,0,&lease);
    }
};
std::mutex location_mutex;
std::unique_ptr<LocationSession> current_location;
LocationSession& location_session() {
    std::lock_guard<std::mutex> lock(location_mutex);
    if(!current_location)current_location=std::make_unique<LocationSession>();
    return *current_location;
}
}

std::wstring root() {
#ifdef REFBOARD_TEST
    if(test_location_home.empty()) {
        if(!test_root.empty())return canonical(test_root);
        wchar_t isolated[260];DWORD n=GetEnvironmentVariableW(L"REFBOARD_TEST_LIBRARY",isolated,260);
        if(!n||n>=260)bad("tests require isolated REFBOARD_TEST_LIBRARY");
        return canonical(isolated);
    }
#endif
    return location_session().active;
}
Location location() {
#ifdef REFBOARD_TEST
    if(test_location_home.empty())return {root(),{},{},{}};
#endif
    auto& session=location_session();
    Handle settings(open_location_lock(session.home));
    LocationLock lock(settings.h,1,LOCKFILE_EXCLUSIVE_LOCK);
    if(!lock.locked)bad("cannot read library location settings");
    auto result=read_location(session.home);
    if(!session.error.empty()&&result.error.empty()&&result.pending.empty())result.error=session.error;
    result.deferred=session.deferred&&!result.pending.empty();
    return result;
}
bool consume_deferred_move_notice(std::wstring* pending_target) {
#ifdef REFBOARD_TEST
    if(test_location_home.empty())return false;
#endif
    auto& session=location_session();
    std::lock_guard<std::mutex> lock(location_mutex);
    if(!session.deferred||session.deferred_notified)return false;
    session.deferred_notified=true;
    if(pending_target)*pending_target=session.deferred_target;
    return true;
}
void schedule_move(const std::wstring& destination) {
#ifdef REFBOARD_TEST
    if(test_location_home.empty())bad("tests require isolated location settings");
#endif
    auto& session=location_session();
    Handle settings(open_location_lock(session.home));
    LocationLock lock(settings.h,1,LOCKFILE_EXCLUSIVE_LOCK);
    if(!lock.locked)bad("cannot update library location settings");
    auto at=read_location(session.home);
    auto to=canonical(destination);
    validate_move(session.home,at.active,to);
    at.pending=std::move(to);at.error.clear();
    write_location(session.home,at);
}
#ifdef REFBOARD_TEST
void test_restart_location() {
    std::lock_guard<std::mutex> lock(location_mutex);
    current_location.reset();
}
#endif
std::wstring new_id() {
    uint8_t data[16];if(BCryptGenRandom(nullptr,data,16,BCRYPT_USE_SYSTEM_PREFERRED_RNG)<0) bad("ID generation failed");
    std::wstring s;for(auto c:data){s+=L"0123456789abcdef"[c>>4];s+=L"0123456789abcdef"[c&15];}return s;
}
static std::wstring handle_identity(HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION i{};
    if(!GetFileInformationByHandle(handle,&i)||(i.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))) bad("unverified or reparse project");
    const uint64_t index=(uint64_t(i.nFileIndexHigh)<<32)|i.nFileIndexLow;
    const uint64_t born=(uint64_t(i.ftCreationTime.dwHighDateTime)<<32)|i.ftCreationTime.dwLowDateTime;
    if(!index||!born)bad("filesystem has no reliable identity evidence");
    return std::to_wstring(i.dwVolumeSerialNumber)+L":"+std::to_wstring(index)+L":"+std::to_wstring(born);
}
std::wstring identity(const std::wstring& input) {
    const auto p=canonical(input);Dirs dirs;dirs.hold(p.substr(0,p.find_last_of(L'\\')),false);
    Handle h(CreateFileW(p.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    if(h.h==INVALID_HANDLE_VALUE) {
        auto e=GetLastError();if(e==ERROR_FILE_NOT_FOUND||e==ERROR_PATH_NOT_FOUND)return {};bad("cannot verify project identity");
    }
    return handle_identity(h.h);
}
Record resolve(const std::wstring& input) {
    const auto p=canonical(input), evidence=identity(p);Record found;
    if(evidence.empty())return found;
    auto all=list(false,false);std::map<std::wstring,bool> replaced;for(const auto& r:all)if(!r.supersedes.empty())replaced[r.supersedes]=true;
    for(const auto& r:all) if(!replaced[r.id]&&!blocked(r.id)&&!_wcsicmp(r.path.c_str(),p.c_str()) && r.identity==evidence) {
        if(!found.id.empty())bad("ambiguous library associations: choose recovery");found=r;
    }
    if(!found.objects.empty())found.refs=materialize(found,object_read);  // only the match is expanded
    return found;
}
std::vector<Record> list(bool history,bool contents) { Dirs dirs;dirs.hold(root(),true);return scan(history,!history&&contents); }
Bytes board_bytes(const Record& r){return r.refs.empty()?materialize(r,object_read):r.refs;}
namespace {
uint64_t directory_bytes(const std::wstring& path){Dirs guard;guard.hold(path,false);WIN32_FIND_DATAW fd{};uint64_t total=0;HANDLE h=FindFirstFileW((path+L"\\*").c_str(),&fd);
    if(h==INVALID_HANDLE_VALUE){if(GetLastError()!=ERROR_FILE_NOT_FOUND)bad("cannot measure library storage");return 0;}
    try{do{if(!wcscmp(fd.cFileName,L".")||!wcscmp(fd.cFileName,L".."))continue;if(fd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)bad("reparse library entry");auto p=path+L"\\"+fd.cFileName;
        auto n=(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)?directory_bytes(p):(uint64_t(fd.nFileSizeHigh)<<32)|fd.nFileSizeLow;if(n>UINT64_MAX-total)bad("storage size overflow");total+=n;}while(FindNextFileW(h,&fd));}
    catch(...){FindClose(h);throw;}FindClose(h);return total;
}
}
uint64_t storage_bytes(){Dirs d;d.hold(root(),true);return directory_bytes(root());}
namespace {
void verify_previous_tree(const std::wstring& dir,uint64_t& bytes,size_t& count) {
    each_location_entry(dir,[&](const WIN32_FIND_DATAW& fd) {
        if(++count>FILE_LIMIT*4)bad("previous library entry limit");
        if(fd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)bad("reparse entry in previous library");
        const auto child=dir+L"\\"+fd.cFileName;
        if(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)verify_previous_tree(child,bytes,count);
        else {
            const uint64_t n=(uint64_t(fd.nFileSizeHigh)<<32)|fd.nFileSizeLow;
            bytes=n>UINT64_MAX-bytes?UINT64_MAX:bytes+n;
        }
    });
}
void remove_previous_tree(const std::wstring& dir) {
    std::vector<std::wstring> subdirs,files;
    each_location_entry(dir,[&](const WIN32_FIND_DATAW& fd) {
        if(fd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)bad("reparse entry in previous library");
        const auto child=dir+L"\\"+fd.cFileName;
        if(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)subdirs.push_back(child);
        else files.push_back(child);
    });
    for(const auto& sub:subdirs)remove_previous_tree(sub);
    for(const auto& f:files) {
        SetFileAttributesW(f.c_str(),FILE_ATTRIBUTE_NORMAL);
        if(!DeleteFileW(f.c_str())&&GetLastError()!=ERROR_FILE_NOT_FOUND)
            refuse(L"旧资料库副本中有文件正在被占用或无权限删除：\n"+f);
    }
    if(!RemoveDirectoryW(dir.c_str())&&GetLastError()!=ERROR_FILE_NOT_FOUND)
        refuse(L"旧资料库文件夹暂时无法移除（请关闭打开该文件夹的资源管理器窗口后重试）：\n"+dir);
}
}
uint64_t previous_location_bytes() {
    const auto loc=location();
    if(loc.previous.empty()||same_location(loc.previous,loc.active))return 0;
    const auto attr=location_attributes(loc.previous);
    if(attr==INVALID_FILE_ATTRIBUTES)return 0;
    if(!(attr&FILE_ATTRIBUTE_DIRECTORY)||(attr&FILE_ATTRIBUTE_REPARSE_POINT))bad("unsafe previous library directory");
    return directory_bytes(loc.previous);
}
uint64_t clean_previous_location() {
#ifdef REFBOARD_TEST
    if(test_location_home.empty())refuse(L"当前没有待清理的搬家旧副本。");
#endif
    if(other_sai_running())refuse(L"检测到还有其他 SAI2 窗口正在运行，请先关闭其他 SAI2 窗口后再清理旧副本。");
    // Ensure the active library is readable and intact before touching the previous backup copy.
    (void)list(false,false);
    auto& session=location_session();
    Handle settings(open_location_lock(session.home));
    LocationLock lock(settings.h,1,LOCKFILE_EXCLUSIVE_LOCK);
    if(!lock.locked)bad("cannot lock library location settings");
    auto at=read_location(session.home);
    if(at.previous.empty())return 0;
    if(!at.pending.empty())refuse(L"当前有尚未执行的目录搬迁计划，请先重启完成搬迁后再清理旧副本。");
    const auto prev=canonical(at.previous);
    if(same_location(prev,at.active)||inside_location(at.active,prev)||inside_location(prev,at.active)||
       same_location(prev,session.home)||inside_location(session.home,prev))
        refuse(L"旧资料库路径与当前正在使用的目录重叠，已拒绝清理。");
    uint64_t freed=0;
    const auto attr=location_attributes(prev);
    if(attr!=INVALID_FILE_ATTRIBUTES) {
        if(!(attr&FILE_ATTRIBUTE_DIRECTORY)||(attr&FILE_ATTRIBUTE_REPARSE_POINT))bad("unsafe previous library directory");
        {
            Dirs parent;parent.hold(parent_of(prev),false);
            if(location_attributes(prev+L"\\library.lock")!=INVALID_FILE_ATTRIBUTES) {
                Handle busy(CreateFileW((prev+L"\\library.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,
                    nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
                if(busy.h==INVALID_HANDLE_VALUE)refuse(L"旧资料库副本正在被占用，暂时无法清理。");
            }
            size_t count=0;
            verify_previous_tree(prev,freed,count);
            remove_previous_tree(prev);
        }
    }
    at.previous.clear();
    write_location(session.home,at);
    return freed;
}
Record commit(Record r,uint64_t expected,const std::function<bool()>& unchanged,CommitMode mode) {
    Dirs dirs;dirs.hold(root(),true);
    Handle lock(CreateFileW((root()+L"\\library.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    if(lock.h==INVALID_HANDLE_VALUE) bad("library busy or access denied");
    BY_HANDLE_FILE_INFORMATION info{};if(!GetFileInformationByHandle(lock.h,&info)||(info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)) bad("unsafe lock file");
    if(r.id.empty()) r.id=new_id();if(!id_ok(r.id)) bad("invalid document ID");
    if(blocked(r.id))bad("damaged document ID blocked; copy through recovery");
    auto all=scan(false);std::map<std::wstring,bool> replaced;for(const auto& old:all)if(!old.supersedes.empty())replaced[old.supersedes]=true;
    if(replaced[r.id])bad("revision conflict: binding explicitly superseded");
    const Record* latest=nullptr;for(const auto& old:all)if(old.id==r.id)latest=&old;
    const uint64_t current=latest?latest->revision:0;
    if(!current&&!r.path.empty()&&!r.identity.empty())for(const auto& old:all)if(!replaced[old.id]&&!blocked(old.id)&&old.id!=r.id&&old.identity==r.identity&&!_wcsicmp(old.path.c_str(),r.path.c_str())&&r.supersedes!=old.id)bad("revision conflict: existing binding requires explicit save-as");
    if(current!=expected || expected>=1000000000) bad("revision conflict: use recovery copy");
    store_objects(r);  // checks the stored bytes even when an identical snapshot can be reused
    if(mode==CommitMode::reuse_identical && latest && latest->path==r.path &&
       latest->identity==r.identity && latest->supersedes==r.supersedes &&
       (latest->objects.empty()?latest->refs==r.refs:
        latest->payload_size==r.payload_size&&latest->objects==r.objects)) {
        if(unchanged&&!unchanged())bad("document changed; recovery cancelled");
        r.revision=latest->revision;r.time=latest->time;r.file=latest->file;
        return r;
    }
    r.revision=expected+1;FILETIME now{};GetSystemTimeAsFileTime(&now);memcpy(&r.time,&now,8);
    r.file=root()+L"\\"+filename(r);auto bytes=encode_index(r,true);if(unchanged&&!unchanged())bad("document changed; recovery cancelled");atomic_new(r.file,bytes);return r;
}
Bytes capture(const std::function<bool(const std::wstring&)>& writer) {
    Dirs dirs;dirs.hold(root(),true);auto p=root()+L"\\stage-"+new_id()+L".refs";
    try {if(!writer(p))bad("snapshot writer/decoder failed");auto b=read(p);DeleteFileW(p.c_str());return b;}
    catch(...){DeleteFileW(p.c_str());throw;}
}
void consume(const Bytes& bytes,const std::function<void(const std::wstring&)>& reader) {
    Dirs dirs;dirs.hold(root(),true);auto p=root()+L"\\stage-"+new_id()+L".refs";
    atomic_new(p,bytes);
    try {reader(p);DeleteFileW(p.c_str());}catch(...){DeleteFileW(p.c_str());throw;}
}
std::wstring recovery_dir() { auto p=root()+L"\\recovery";Dirs d;d.hold(p,true);return p; }
namespace {
using Member=std::pair<std::wstring,Bytes>;
bool safe_name(const std::wstring& name) {
    if(name.empty()||name.size()>120||name==L"."||name==L".."||name.back()==L'.'||name.back()==L' ')return false;
    for(size_t i=0;i<name.size();++i) {
        wchar_t c=name[i];if(c<32||wcschr(L"\\/:*?\"<>|",c))return false;
        if(c>=0xd800&&c<=0xdbff){if(++i>=name.size()||name[i]<0xdc00||name[i]>0xdfff)return false;}
        else if(c>=0xdc00&&c<=0xdfff)return false;
    }
    auto stem=name.substr(0,name.find(L'.'));while(!stem.empty()&&(stem.back()==L' '||stem.back()==L'.'))stem.pop_back();
    for(auto& c:stem)c=towupper(c);
    if(stem==L"CON"||stem==L"PRN"||stem==L"AUX"||stem==L"NUL"||stem==L"CLOCK$")return false;
    if(stem.size()==4&&(stem.substr(0,3)==L"COM"||stem.substr(0,3)==L"LPT")&&
       ((stem[3]>=L'1'&&stem[3]<=L'9')||stem[3]==0xb9||stem[3]==0xb2||stem[3]==0xb3))return false;
    return true;
}
Bytes bundle(uint32_t type,const std::vector<Member>& members) {
    if(members.size()>MEMBER_LIMIT)bad("member count limit");
    const uint64_t limit=package_limit();
    Bytes b={'R','B','P','A','C','K','1',0};put(b,uint32_t(1));put(b,type);put(b,uint32_t(members.size()));
    for(const auto& m:members) {
        if(m.second.size()>limit||b.size()>limit-m.second.size()-std::min<uint64_t>(4096,limit-m.second.size()))bad("package exceeds 512 MiB limit");
        text(b,m.first);put(b,uint64_t(m.second.size()));b.insert(b.end(),m.second.begin(),m.second.end());
    }seal(b);if(b.size()>limit)bad("package exceeds 512 MiB limit");return b;
}
std::vector<Member> unpack(const std::wstring& path,uint32_t type) {
    auto b=read(canonical(path));verify(b);Cursor c{b};
    for(char ch:std::string("RBPACK1\0",8))if(c.get<uint8_t>()!=uint8_t(ch))bad("unknown package format");
    if(c.get<uint32_t>()!=1)bad("unknown package version");if(c.get<uint32_t>()!=type)bad("wrong package type");
    auto count=c.get<uint32_t>();if(!count||count>MEMBER_LIMIT)bad("member count limit");
    std::vector<Member> members;std::set<std::wstring> folded;  // same folding as _wcsicmp (per-char towlower)
    for(uint32_t i=0;i<count;++i) {
        auto name=c.str();if(!safe_name(name))bad("unsafe member name");
        std::wstring key=name;for(auto& ch:key)ch=towlower(ch);
        if(!folded.insert(key).second)bad("duplicate member");
        members.push_back({name,c.bytes()});
    }
    if(c.at!=b.size())bad("trailing package data");return members;
}
std::wstring base(const std::wstring& p){return p.substr(p.find_last_of(L"\\/")+1);}
}
void package(const Record& r,const std::wstring& input,const std::wstring& output,const std::function<bool()>& unchanged) {
    auto p=canonical(input),to=canonical(output);const auto name=base(p);
    if(!safe_name(name)||!is_project_path(name)||_wcsicmp(p.c_str(),r.path.c_str()))bad("save project and confirm before packaging");
    Dirs dirs;dirs.hold(p.substr(0,p.find_last_of(L'\\')),false);
#ifdef REFBOARD_TEST
    if(test_package_before_open)test_package_before_open();
#endif
    Handle h(CreateFileW(p.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    if(h.h==INVALID_HANDLE_VALUE)bad("project is changing or cannot be read");
    if(handle_identity(h.h)!=r.identity)bad("saved project identity changed; package cancelled");
    auto bytes=read_handle(h.h);
    if(bytes.empty())bad("saved project is empty");
    auto packed=bundle(1,{{name,std::move(bytes)},{L"board.refs",r.refs}});
    if(!unchanged())bad("reference board changed while packaging");
    atomic_new(to,packed);
    if(!unchanged()){DeleteFileW(to.c_str());bad("board changed while packaging; package cancelled");}
}
std::wstring import_package(const std::wstring& input,const std::wstring& directory,const Validator& validate) {
    auto members=unpack(input,1);
    if(members.size()!=2||members[1].first!=L"board.refs"||!is_project_path(members[0].first)||members[0].second.empty())bad("portable package members invalid");
    validate(members[1].second); // decode ALL references before any destination is created
    auto d=canonical(directory);Dirs parent;parent.hold(d.substr(0,d.find_last_of(L'\\')),false);
    if(!CreateDirectoryW(d.c_str(),nullptr))bad("choose a new import directory; destination exists or inaccessible");
    const auto target=d+L"\\"+members[0].first;
    try {
        Dirs guard;guard.hold(d,false);atomic_new(target,members[0].second);
        Record r;r.path=canonical(target);r.identity=identity(target);r.refs=members[1].second;commit(r,0);
        return target;
    }catch(...){DeleteFileW(target.c_str());RemoveDirectoryW(d.c_str());throw;}
}
void backup(const std::wstring& destination,const Validator& validate) {
    Dirs dirs;dirs.hold(root(),true);
    Handle lock(CreateFileW((root()+L"\\library.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    if(lock.h==INVALID_HANDLE_VALUE)bad("library busy; backup not created");
    // Capacity first, from file sizes only: a library over the single-package limit fails before any
    // data is read or any file is created. Nothing is truncated or left out.
    const auto history=scan(true);auto recoveries=recovery_records();const auto quarantined=quarantine_files();
    std::vector<Member> recovered;
    for(auto r:recoveries){r.id=new_id();r.revision=1;r.identity.clear();r.supersedes.clear();recovered.push_back({filename(r),encode(r)});}
    {
        uint64_t total=8+4+4+4+32;size_t count=0;std::set<std::wstring> sized;
        auto size_of=[](const std::wstring& p){WIN32_FILE_ATTRIBUTE_DATA a{};if(!GetFileAttributesExW(p.c_str(),GetFileExInfoStandard,&a))bad("cannot measure backup member");return (uint64_t(a.nFileSizeHigh)<<32)|a.nFileSizeLow;};
        auto add=[&](size_t name,uint64_t size){++count;const uint64_t n=4+2*uint64_t(name)+8+size;total=n>UINT64_MAX-total?UINT64_MAX:total+n;};
        for(const auto& r:history){add(filename(r).size(),size_of(r.file));for(const auto& id:r.objects)if(sized.insert(id).second)add(75,size_of(root()+L"\\objects\\"+id+L".blob"));}
        for(const auto& m:recovered)add(m.first.size(),m.second.size());
        for(const auto& p:quarantined)add(47,size_of(p));
        if(!count)add(13,0);
        const uint64_t limit=package_limit(),mib=1ull<<20;
        if(total>limit||count>MEMBER_LIMIT)
            refuse(L"资料库共约 "+std::to_wstring((total+mib-1)/mib)+L" MiB（"+std::to_wstring(count)+L" 个成员），超过单个备份包上限 "+std::to_wstring(limit/mib)+
                   L" MiB。未创建备份，现有资料未改动。\n本版本不分卷备份。请关闭 SAI 后，把整个资料库文件夹复制到其他磁盘保存：\n"+root());
    }
    std::vector<Member> members;
    std::map<std::wstring,bool> included;
    for(const auto& r:history){validate(board_bytes(r));members.push_back({filename(r),read(r.file)});
        for(const auto& id:r.objects)if(!included[id]){auto bytes=object_read(id);if(hash_name(bytes)!=id)bad("backup object SHA mismatch");members.push_back({L"object-"+id+L".bin",std::move(bytes)});included[id]=true;}}
    for(size_t i=0;i<recoveries.size();++i){validate(recoveries[i].refs);members.push_back(std::move(recovered[i]));}
    // Known damaged originals are opaque rollback artifacts, still protected by the outer SHA.
    // They are never treated as images, indexes or executable content during restore.
    for(const auto& p:quarantined)members.push_back({L"quarantine-"+new_id()+L".bin",read(p)});
    // An empty library is still a valid disaster backup.
    if(members.empty())members.push_back({L"empty.library",{}});
    auto to=canonical(destination);atomic_new(to,bundle(2,members));
    Bytes status;FILETIME ft{};GetSystemTimeAsFileTime(&ft);uint64_t time;memcpy(&time,&ft,8);put(status,time);text(status,to);seal(status);
    atomic_new(root()+L"\\backup-"+new_id()+L".status",status);
}
namespace {
std::vector<std::wstring> matching(const std::wstring& dir,const std::wstring& pattern) {
    std::vector<std::wstring> out;WIN32_FIND_DATAW fd{};HANDLE h=FindFirstFileW((dir+L"\\"+pattern).c_str(),&fd);
    if(h==INVALID_HANDLE_VALUE){if(GetLastError()!=ERROR_FILE_NOT_FOUND&&GetLastError()!=ERROR_PATH_NOT_FOUND)bad("enumeration denied");return out;}
    do{if(fd.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)){FindClose(h);bad("unsafe archive entry");}out.push_back(dir+L"\\"+fd.cFileName);}while(FindNextFileW(h,&fd));
    auto error=GetLastError();FindClose(h);if(error!=ERROR_NO_MORE_FILES)bad("enumeration interrupted");return out;
}
std::vector<std::wstring> batch_dirs() {
    std::vector<std::wstring> out{root()};WIN32_FIND_DATAW fd{};HANDLE h=FindFirstFileW((root()+L"\\batch-*").c_str(),&fd);
    if(h==INVALID_HANDLE_VALUE){if(GetLastError()!=ERROR_FILE_NOT_FOUND)bad("batch enumeration failed");return out;}
    do{if(!(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)||(fd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)){FindClose(h);bad("unsafe batch");}out.push_back(root()+L"\\"+fd.cFileName);}while(FindNextFileW(h,&fd));FindClose(h);return out;
}
// Stage logical quarantine WITH the restored batch. Originals are immutable rollback data.
// Only verified format/checksum damage is quarantined; access/resource/future-version errors abort.
void quarantine_damaged(const std::wstring& stage) {
    std::set<std::wstring> ignored;
    for(const auto& dir:batch_dirs())for(const auto& p:matching(dir,L"ignored-*.marker")) {
        auto b=read(p);verify(b);Cursor c{b};ignored.insert(c.str());
    }
    for(const auto& dir:batch_dirs())for(const auto& p:matching(dir,L"*.rbc")) {
        if(ignored.count(p))continue;
        const auto bytes=read(p); // refusal to read is never evidence of corruption
        bool broken=false;
        try{auto r=decode(bytes);if(filename(r)!=base(p))damaged("index filename mismatch");materialize(r,object_read);}
        catch(const Damaged&){broken=true;}
        if(!broken)continue;
        atomic_new(stage+L"\\quarantine-"+new_id()+L".bin",bytes);
        Bytes receipt;text(receipt,p);seal(receipt);atomic_new(stage+L"\\"+L"ignored-"+new_id()+L".marker",receipt);
        const auto id=base(p).substr(0,32);
        if(id_ok(id)){Bytes marker;text(marker,id);seal(marker);const auto to=stage+L"\\blocked-"+id+L".marker";if(GetFileAttributesW(to.c_str())==INVALID_FILE_ATTRIBUTES)atomic_new(to,marker);}
    }
}
}
size_t restore(const std::wstring& input,const Validator& validate) {
    const auto members=unpack(input,2);size_t restored=0;std::vector<const Member*> quarantined;
    std::map<std::wstring,const Bytes*> objects;
    for(const auto& m:members)if(m.first.size()==75&&m.first.substr(0,7)==L"object-"&&m.first.substr(71)==L".bin") {
        auto id=m.first.substr(7,64);if(m.second.empty()||m.second.size()>65536||hash_name(m.second)!=id)bad("backup object SHA/size mismatch");objects[id]=&m.second;
    }
    Dirs dirs;dirs.hold(root(),true);
    Handle lock(CreateFileW((root()+L"\\library.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    if(lock.h==INVALID_HANDLE_VALUE)bad("library busy; restore not committed");
    const auto id=new_id(),stage=root()+L"\\restore-"+id+L".tmp",to=root()+L"\\batch-"+id;
    if(!CreateDirectoryW(stage.c_str(),nullptr))bad("cannot stage restore");
    for(const auto& m:members) {
        check_cancel();if(m.first.size()==75&&m.first.substr(0,7)==L"object-"&&m.first.substr(71)==L".bin")continue;
        if(m.first==L"empty.library"&&m.second.empty()&&members.size()==1)continue;
        if(m.first.size()==47&&m.first.substr(0,11)==L"quarantine-"&&id_ok(m.first.substr(11,32))&&m.first.substr(43)==L".bin") {quarantined.push_back(&m);continue;}
        Record r;
        if(m.first.size()>4&&m.first.substr(m.first.size()-4)==L".rbc") {
            r=decode(m.second);if(filename(r)!=m.first)bad("backup mapping mismatch");
        }else if(m.first.size()==46&&m.first.substr(0,9)==L"recovery-"&&m.first.substr(41)==L".refs"&&id_ok(m.first.substr(9,32)))r.refs=m.second;
        else bad("backup member type rejected");
        r.refs=materialize(r,[&](const std::wstring& id){auto it=objects.find(id);if(it==objects.end())bad("backup missing object");return *it->second;});
        validate(r.refs);check_cancel();r.id=new_id();r.identity.clear();r.supersedes.clear();r.objects.clear();r.revision=1;atomic_new(stage+L"\\"+filename(r),encode(r,true));++restored;
    }
    for(const auto* m:quarantined)atomic_new(stage+L"\\"+m->first,m->second);
    quarantine_damaged(stage);
#ifdef REFBOARD_TEST
    if(fail_point==5)bad("injected restore publish failure");
#endif
    check_cancel();if(!MoveFileExW(stage.c_str(),to.c_str(),MOVEFILE_WRITE_THROUGH))bad("restore publish failed; current library unchanged");
    return restored;
}
std::wstring last_backup() {
    Dirs dirs;dirs.hold(root(),true);WIN32_FIND_DATAW fd{};HANDLE h=FindFirstFileW((root()+L"\\backup-*.status").c_str(),&fd);
    if(h==INVALID_HANDLE_VALUE){if(GetLastError()!=ERROR_FILE_NOT_FOUND)bad("backup status unavailable");return {};}
    std::wstring latest;uint64_t time=0;
    try {do{auto b=read(root()+L"\\"+fd.cFileName);verify(b);Cursor c{b};auto t=c.get<uint64_t>();auto p=c.str();if(c.at!=b.size())bad("damaged backup status");if(t>=time){time=t;latest=p;}}while(FindNextFileW(h,&fd));}
    catch(...){FindClose(h);throw;}FindClose(h);return latest;
}
Bytes read_legacy(const std::wstring& input) {
    auto p=canonical(input);if(p.size()<5||_wcsicmp(p.c_str()+p.size()-5,L".refs"))bad("choose a legacy refs file");
    Dirs d;d.hold(p.substr(0,p.find_last_of(L'\\')),false);return read(p);
}
// Legacy full-payload .rbc metadata remains read-only compatible. New manifests refer to
// exactly one .refs payload; size/SHA and the existing sealed record are verified before use.
static Record recovery_record(const std::wstring& file,Bytes payload) {
    auto metadata=read(file+L".rbc");
    const bool compact=refcore::compact_recovery_metadata(metadata);
    auto r=decode(compact?refcore::recovery_metadata_record(metadata,payload,digest):std::move(metadata));
    if(compact){if(!r.refs.empty())bad("nonempty manifest record");r.refs=std::move(payload);}
    else if(r.refs!=payload)bad("recovery metadata mismatch");
    r.file=file;return r;
}
std::vector<Record> recovery_index() {
    const auto dir=recovery_dir();Dirs guard;guard.hold(dir,false);
    std::vector<Record> entries;
    for(const auto& file:matching(dir,L"*.refs")) {
        check_cancel();
        if(entries.size()>=FILE_LIMIT)too_many_files(L"恢复副本");
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if(!GetFileAttributesExW(file.c_str(),GetFileExInfoStandard,&info)||
           (info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)))bad("cannot inspect recovery copy");
        Record r;r.file=file;memcpy(&r.time,&info.ftLastWriteTime,8);entries.push_back(std::move(r));
    }
    return entries;
}
Bytes recovery_bytes(const std::wstring& file) {
    auto payload=read_legacy(file);
    const auto metadata=file+L".rbc";
    if(GetFileAttributesW(metadata.c_str())!=INVALID_FILE_ATTRIBUTES)
        return recovery_record(file,std::move(payload)).refs;
    const auto error=GetLastError();
    if(error!=ERROR_FILE_NOT_FOUND&&error!=ERROR_PATH_NOT_FOUND)bad("cannot inspect recovery manifest");
    return payload;
}
std::vector<Record> recovery_records() {
    auto dir=recovery_dir();Dirs guard;guard.hold(dir,false);std::vector<Record> out;WIN32_FIND_DATAW fd{};
    HANDLE h=FindFirstFileW((dir+L"\\*.refs").c_str(),&fd);if(h==INVALID_HANDLE_VALUE){if(GetLastError()!=ERROR_FILE_NOT_FOUND)bad("recovery enumeration failed");return out;}
    try{do{if(out.size()>=FILE_LIMIT)too_many_files(L"恢复副本");Record r;r.path=L"未保存恢复";r.file=dir+L"\\"+fd.cFileName;r.refs=read(r.file);memcpy(&r.time,&fd.ftLastWriteTime,8);
        auto metadata=r.file+L".rbc";if(GetFileAttributesW(metadata.c_str())!=INVALID_FILE_ATTRIBUTES){r=recovery_record(r.file,std::move(r.refs));}
        out.push_back(std::move(r));}while(FindNextFileW(h,&fd));}
    catch(...){FindClose(h);throw;}FindClose(h);return out;
}
bool verify_recovery(const Record& record,const std::wstring& refs_file) {
    try {
        const auto r=recovery_record(refs_file,read_legacy(refs_file));
        return r.id==record.id&&r.revision==(record.revision?record.revision:1)&&r.path==record.path&&r.identity==record.identity&&r.supersedes==record.supersedes;
    }catch(const std::exception&){return false;}
}
void describe_recovery(const Record& record,const std::wstring& refs_file) {
    Record r;r.id=record.id;r.revision=record.revision;r.path=record.path;r.identity=record.identity;r.supersedes=record.supersedes;
    auto payload=read_legacy(refs_file);if(r.id.empty())r.id=new_id();if(!r.revision)r.revision=1;
    FILETIME t{};GetSystemTimeAsFileTime(&t);memcpy(&r.time,&t,8);atomic_new(refs_file+L".rbc",refcore::recovery_metadata(payload,[&](const Bytes& bytes){r.refs=bytes;return encode(r);},digest));
}
bool blocked(const std::wstring& id) {
    if(id.empty())return false;if(!id_ok(id))bad("invalid ID");
    for(const auto& dir:batch_dirs()) {
        const auto p=dir+L"\\blocked-"+id+L".marker";
        auto a=GetFileAttributesW(p.c_str());if(a!=INVALID_FILE_ATTRIBUTES)return true;
        if(GetLastError()!=ERROR_FILE_NOT_FOUND&&GetLastError()!=ERROR_PATH_NOT_FOUND)bad("cannot inspect blocked mapping");
    }return false;
}
std::vector<std::wstring> quarantine_files() {
    auto out=matching(root()+L"\\quarantine",L"*.damaged");
    for(const auto& dir:batch_dirs()){auto p=matching(dir,L"quarantine-*.bin");out.insert(out.end(),p.begin(),p.end());}return out;
}
namespace {
uint64_t regular_file_size(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if(!GetFileAttributesExW(p.c_str(),GetFileExInfoStandard,&a)||
       (a.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)))return 0;
    return (uint64_t(a.nFileSizeHigh)<<32)|a.nFileSizeLow;
}
struct IndexedCommit {
    Record record;
    uint64_t bytes=0;
};
std::vector<IndexedCommit> scan_all_commits() {
    const auto dirs=batch_dirs();
    std::set<std::wstring> ignored;
    for(const auto& dir:dirs)for(const auto& marker:matching(dir,L"ignored-*.marker")) {
        auto b=read(marker);verify(b);Cursor c{b};auto p=c.str();
        if(c.at!=b.size()||canonical(p)!=p||p.compare(0,root().size()+1,root()+L"\\"))bad("invalid quarantine receipt");
        ignored.insert(p);
    }
    std::vector<IndexedCommit> out;
    std::set<std::wstring> seen;
    size_t files=0;
    for(const auto& dir:dirs) {
        Dirs guard;guard.hold(dir,false);
        WIN32_FIND_DATAW fd{};
        HANDLE h=FindFirstFileW((dir+L"\\*.rbc").c_str(),&fd);
        if(h==INVALID_HANDLE_VALUE){if(GetLastError()!=ERROR_FILE_NOT_FOUND)bad("library enumeration failed");continue;}
        try {
            do {
                check_cancel();
                if(++files>FILE_LIMIT)too_many_files(L"提交文件");
                const auto full=dir+L"\\"+fd.cFileName;
                if(ignored.count(full))continue;
                auto r=decode(read(full));
                if(filename(r)!=fd.cFileName||!seen.insert(filename(r)).second)bad("index filename mismatch or duplicate revision");
                r.file=full;
                const uint64_t sz=(uint64_t(fd.nFileSizeHigh)<<32)|fd.nFileSizeLow;
                out.push_back({std::move(r),sz});
            }while(FindNextFileW(h,&fd));
            if(GetLastError()!=ERROR_NO_MORE_FILES)bad("library enumeration interrupted");
        }catch(...){FindClose(h);throw;}
        FindClose(h);
    }
    return out;
}
void sweep_unreferenced_objects(const std::set<std::wstring>& live_objects,bool dry_run,PruneStats& stats) {
    const auto obj_dir=root()+L"\\objects";
    if(location_attributes(obj_dir)==INVALID_FILE_ATTRIBUTES)return;
    Dirs guard;guard.hold(obj_dir,false);
    for(const auto& blob:matching(obj_dir,L"*.blob")) {
        check_cancel();
        const auto name=base(blob);
        if(name.size()!=69||name.compare(64,5,L".blob")!=0)continue;
        const auto id=name.substr(0,64);
        if(id.find_first_not_of(L"0123456789abcdef")!=std::wstring::npos||live_objects.count(id))continue;
        const uint64_t sz=regular_file_size(blob);
        if(dry_run||DeleteFileW(blob.c_str())) {
            ++stats.removed_objects;
            stats.freed_bytes+=sz;
        }
    }
}
void remove_empty_batches() {
    for(const auto& dir:batch_dirs()) {
        if(!same_location(dir,root()))RemoveDirectoryW(dir.c_str());
    }
}
}
PruneStats prune_history(const std::set<std::wstring>& active_ids,bool dry_run,
                         const std::set<std::wstring>& only_ids,bool clean_all_recoveries) {
    Dirs dirs;dirs.hold(root(),true);
    Handle lock(CreateFileW((root()+L"\\library.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    if(lock.h==INVALID_HANDLE_VALUE)refuse(L"资料库正在忙，请稍后再试。");
    BY_HANDLE_FILE_INFORMATION info{};
    if(!GetFileInformationByHandle(lock.h,&info)||(info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT))bad("unsafe lock file");
    if(!dry_run&&other_sai_running())refuse(L"检测到还有其他 SAI2 窗口正在运行，请先关闭其他 SAI2 窗口后再清理。");
    const auto commits=scan_all_commits();
    std::map<std::wstring,uint64_t> latest;
    std::set<std::wstring> superseded;
    for(const auto& item:commits) {
        auto& rev=latest[item.record.id];
        rev=std::max(rev,item.record.revision);
        if(!item.record.supersedes.empty())superseded.insert(item.record.supersedes);
    }
    std::vector<bool> drop(commits.size(),false);
    size_t protect_index=commits.size();
    if(!only_ids.empty()) {
        for(size_t i=0;i<commits.size();++i) {
            const auto& r=commits[i].record;
            if(!only_ids.count(r.id))continue;
            if(protect_index==commits.size()) {
                protect_index=i;
            }else {
                const auto& best=commits[protect_index].record;
                const bool r_sup=superseded.count(r.id)!=0,best_sup=superseded.count(best.id)!=0;
                if((r_sup!=best_sup&&!r_sup)||
                   (r_sup==best_sup&&(r.time!=best.time?r.time>best.time:r.revision>best.revision)))
                    protect_index=i;
            }
        }
    }
    for(size_t i=0;i<commits.size();++i) {
        if(i==protect_index)continue;
        const auto& r=commits[i].record;
        if(!only_ids.empty()&&!only_ids.count(r.id))continue;
        if(r.revision<latest.at(r.id)||(superseded.count(r.id)&&!active_ids.count(r.id)))drop[i]=true;
    }
    std::set<std::wstring> live_objects;
    std::map<std::wstring,uint64_t> kept_latest;
    for(size_t i=0;i<commits.size();++i) {
        if(drop[i])continue;
        const auto& r=commits[i].record;
        kept_latest[r.id]=std::max(kept_latest[r.id],r.revision);
        for(const auto& oid:r.objects)live_objects.insert(oid);
    }
    struct DropRecovery { std::wstring refs,meta; uint64_t bytes=0; };
    std::vector<DropRecovery> drop_rec;
    if(only_ids.empty()&&location_attributes(root()+L"\\recovery")!=INVALID_FILE_ATTRIBUTES) {
        const auto rec_dir=recovery_dir();
        Dirs rec_guard;rec_guard.hold(rec_dir,false);
        for(const auto& f:matching(rec_dir,L"*.refs")) {
            check_cancel();
            const auto meta=f+L".rbc";
            const bool has_meta=location_attributes(meta)!=INVALID_FILE_ATTRIBUTES;
            bool removable=clean_all_recoveries;
            if(!removable&&has_meta) {
                try {
                    const auto rec=recovery_record(f,read_legacy(f));
                    auto it=kept_latest.find(rec.id);
                    if((it!=kept_latest.end()&&it->second>=rec.revision)||
                       (superseded.count(rec.id)&&!active_ids.count(rec.id)))
                        removable=true;
                }catch(const std::exception&){}
            }
            if(removable) {
                const auto stem=base(f);
                if(stem.size()>33&&stem[32]==L'-'&&active_ids.count(stem.substr(0,32))&&clean_all_recoveries&&!has_meta)continue;
                uint64_t sz=regular_file_size(f)+(has_meta?regular_file_size(meta):0);
                drop_rec.push_back({f,has_meta?meta:std::wstring(),sz});
            }
        }
    }
    PruneStats stats;
    // Crash-atomic order: delete unreferenced commit indexes and settled journals first, then sweep unreferenced blobs last.
    for(size_t i=0;i<commits.size();++i) {
        if(!drop[i])continue;
        if(dry_run||DeleteFileW(commits[i].record.file.c_str())) {
            ++stats.removed_commits;
            stats.freed_bytes+=commits[i].bytes;
        }
    }
    for(const auto& rec:drop_rec) {
        if(dry_run) {
            ++stats.removed_recoveries;
            stats.freed_bytes+=rec.bytes;
        }else {
            const bool ok=DeleteFileW(rec.refs.c_str())!=FALSE;
            if(!rec.meta.empty())DeleteFileW(rec.meta.c_str());
            if(ok){++stats.removed_recoveries;stats.freed_bytes+=rec.bytes;}
        }
    }
    sweep_unreferenced_objects(live_objects,dry_run,stats);
    if(!dry_run)remove_empty_batches();
    return stats;
}
PruneStats delete_records(const std::vector<std::wstring>& record_files,const std::set<std::wstring>& active_ids) {
    Dirs dirs;dirs.hold(root(),true);
    Handle lock(CreateFileW((root()+L"\\library.lock").c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    if(lock.h==INVALID_HANDLE_VALUE)refuse(L"资料库正在忙，请稍后再试。");
    BY_HANDLE_FILE_INFORMATION info{};
    if(!GetFileInformationByHandle(lock.h,&info)||(info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT))bad("unsafe lock file");
    if(other_sai_running())refuse(L"检测到还有其他 SAI2 窗口正在运行，请先关闭其他 SAI2 窗口后再删除记录。");
    std::set<std::wstring> targets;
    for(const auto& f:record_files)targets.insert(canonical(f));
    const auto commits=scan_all_commits();
    std::vector<bool> drop(commits.size(),false);
    std::set<std::wstring> removed_ids,remaining_ids,live_objects;
    for(size_t i=0;i<commits.size();++i) {
        const auto& r=commits[i].record;
        bool hit=false;
        for(const auto& t:targets)if(same_location(r.file,t)){hit=true;break;}
        if(hit) {
            if(active_ids.count(r.id))refuse(L"该作品当前正在 SAI2 中打开，请先关闭该画稿窗口后再删除其参考图记录。");
            drop[i]=true;
            removed_ids.insert(r.id);
        }else {
            remaining_ids.insert(r.id);
            for(const auto& oid:r.objects)live_objects.insert(oid);
        }
    }
    PruneStats stats;
    for(size_t i=0;i<commits.size();++i) {
        if(!drop[i])continue;
        if(DeleteFileW(commits[i].record.file.c_str())) {
            ++stats.removed_commits;
            stats.freed_bytes+=commits[i].bytes;
        }
    }
    if(!removed_ids.empty()&&location_attributes(root()+L"\\recovery")!=INVALID_FILE_ATTRIBUTES) {
        const auto rec_dir=recovery_dir();
        Dirs rec_guard;rec_guard.hold(rec_dir,false);
        for(const auto& f:matching(rec_dir,L"*.refs")) {
            const auto stem=base(f);
            const auto meta=f+L".rbc";
            const bool has_meta=location_attributes(meta)!=INVALID_FILE_ATTRIBUTES;
            bool match=stem.size()>33&&stem[32]==L'-'&&removed_ids.count(stem.substr(0,32))&&!remaining_ids.count(stem.substr(0,32));
            if(!match&&has_meta) {
                try {
                    const auto rec=recovery_record(f,read_legacy(f));
                    match=removed_ids.count(rec.id)&&!remaining_ids.count(rec.id);
                }catch(const std::exception&){}
            }
            if(match) {
                const uint64_t sz=regular_file_size(f)+(has_meta?regular_file_size(meta):0);
                if(DeleteFileW(f.c_str())){++stats.removed_recoveries;stats.freed_bytes+=sz;}
                if(has_meta)DeleteFileW(meta.c_str());
            }
        }
    }
    sweep_unreferenced_objects(live_objects,false,stats);
    remove_empty_batches();
    return stats;
}
#ifdef REFBOARD_TEST
Bytes test_bundle(uint32_t type,const std::vector<std::pair<std::wstring,Bytes>>& members){return bundle(type,members);}
Bytes test_reseal(Bytes b){if(b.size()<32)bad("test fixture too short");b.resize(b.size()-32);seal(b);return b;}
Bytes test_encode(const Record& r){return encode(r);}
#endif
}
