#include <windows.h>
#include <vector>
#include <algorithm>
#include <stdexcept>
#include <commdlg.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <sstream>
#include <cstring>
#include <thread>
#include <atomic>
#include <set>
#include <map>
#include <future>
#include <deque>
#include "management.h"
#include "input.h"  // WM_RB_INIT
#include "board.h"
#include "refsfile.h"
#include "library.h"
static thread_local std::set<HWND> busy_windows;
void position_management(HWND) {}
void install_management(HWND) {}
HMENU management_menu(){
    auto m=CreatePopupMenu();
    const wchar_t* names[]={
        L"打包当前画稿和参考图（换电脑/发人用）",
        L"导入画稿和参考图打包文件",
        L"备份全部参考图（防丢失）",
        L"从备份文件恢复参考图",
        L"按作品查看历史并找回参考图…",
        L"查看参考图保存位置和占用空间",
        L"更改保存位置并搬迁参考图…",
        L"清理旧历史版本并释放空间…",
        L"清理搬家留下的旧资料库副本…",
    };
    for(int i=0;i<int(sizeof names/sizeof names[0]);++i)AppendMenuW(m,MF_STRING,MANAGEMENT_EXPORT+i,names[i]);
    return m;
}
bool is_management_command(int cmd){
    return cmd>=MANAGEMENT_EXPORT&&cmd<=MANAGEMENT_CLEAN_PREVIOUS;
}

namespace {
thread_local std::function<void(const std::function<void()>&)> ui_submit;
void on_ui(const std::function<void()>& work){if(ui_submit)ui_submit(work);else work();}
}
#ifdef REFBOARD_TEST
std::function<void()> test_recovery_waiting_ui; // unlocked, deterministic normal-writer integration seam
std::function<void()> test_recovery_committed; // timing only: after durable commit, before UI apply
#endif
static Board* live_document(const std::shared_ptr<DocRefs>& doc){for(auto& p:boards)if(p.second->doc==doc)return p.second.get();return nullptr;}
void package_board(Board& initial,const std::wstring& destination,bool saved_confirmed){
    if(!saved_confirmed)throw std::runtime_error("save in SAI and confirm first");
    std::shared_ptr<DocRefs> doc;HWND hwnd;uintptr_t view;
    {std::lock_guard<std::recursive_mutex> g(boards_lock);doc=initial.doc;hwnd=initial.hwnd;view=initial.view_obj;doc->force_snapshot=true;}
    // SAI's document object and its path are read only on the UI thread, as a snapshot (never under
    // boards_lock: the UI thread takes it while it waits for this worker).
    auto host=[&](uintptr_t* native,std::wstring* path){on_ui([&]{*native=sai::view_doc(view);*path=sai::doc_path(*native);});};
    uintptr_t native=0;std::wstring ignored;host(&native,&ignored);
    Board temporary(hwnd,view,doc);std::wstring problem;if(!flush_refs(temporary,&problem))throw std::runtime_error("references not saved; package cancelled");
    library::Record record;std::wstring project,id;uint64_t version;uintptr_t now=0;host(&now,&project);
    {std::lock_guard<std::recursive_mutex> g(boards_lock);version=doc->content_version;id=doc->library_id;
        if(!live_document(doc)||now!=native)throw std::runtime_error("document closed or changed; package cancelled");
        if(doc->saved_version!=version||doc->previewing||!is_project_path(project))throw std::runtime_error("save as a project and finish editing references first");
    }
    for(auto& r:library::list(false,false))if(r.id==id)record=std::move(r);
    if(record.id.empty())throw std::runtime_error("saved library record missing");
    record.refs=library::board_bytes(record);  // only this entry is rebuilt
    library::package(record,project,destination,[&]{uintptr_t again=0;std::wstring path;host(&again,&path);std::lock_guard<std::recursive_mutex> g(boards_lock);
        return live_document(doc)&&doc->content_version==version&&doc->library_revision==record.revision&&again==native&&path==project;});
}
void backup_references(Board& b,const std::wstring& destination){
    if(!flush_refs(b)||!flush_all_refs())throw std::runtime_error("all active reference edits must be saved before backup");library::backup(destination,validate_refs_snapshot);
}
static std::set<std::wstring> open_library_ids(){
    std::set<std::wstring> ids;
    std::lock_guard<std::recursive_mutex> g(boards_lock);
    for(const auto& p:boards)if(!p.second->doc->library_id.empty())ids.insert(p.second->doc->library_id);
    return ids;
}
library::PruneStats prune_references(Board& b,bool dry_run,const std::set<std::wstring>& only_ids,bool clean_all_recoveries){
    if(!dry_run&&(!flush_refs(b)||!flush_all_refs()))
        throw std::runtime_error(u8"请先等待当前参考图保存完成后再执行清理。");
    library::PruneStats out;
    with_refs_writer([&]{out=library::prune_history(open_library_ids(),dry_run,only_ids,clean_all_recoveries);});
    return out;
}
library::PruneStats delete_project_references(Board& b,const std::vector<std::wstring>& record_files,const std::wstring& project_path){
    if(!project_path.empty()){
        std::wstring target;
        try{target=library::canonical(project_path);}catch(const std::exception&){}
        if(!target.empty()){
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            for(const auto& p:boards){
                std::wstring live_canon;
                if(!p.second->doc->library_path.empty())live_canon=p.second->doc->library_path;
                else if(is_project_path(p.second->doc->path)){
                    try{live_canon=library::canonical(p.second->doc->path);}catch(const std::exception&){}
                }
                if(!live_canon.empty()&&!_wcsicmp(live_canon.c_str(),target.c_str()))
                    throw std::runtime_error(u8"该作品当前正在 SAI2 中打开，请先关闭该画稿窗口后再删除其参考图记录。");
            }
        }
    }
    if(!flush_refs(b)||!flush_all_refs())
        throw std::runtime_error(u8"请先等待当前参考图保存完成后再删除记录。");
    library::PruneStats out;
    with_refs_writer([&]{out=library::delete_records(record_files,open_library_ids());});
    return out;
}
// The order and the version/epoch checks between the steps are refcore::recover_transaction (shared
// with the Mac tests); the steps below are this platform's decode, flush, library commit and UI apply.
static refcore::DocVersion recovery_version(const std::shared_ptr<DocRefs>& doc){
    std::lock_guard<std::recursive_mutex> g(boards_lock);refcore::DocVersion v;
    v.live=live_document(doc)!=nullptr;v.previewing=doc->previewing;v.content=doc->content_version;v.saved=doc->saved_version;v.epoch=doc->load_epoch;return v;
}
static std::shared_ptr<refcore::RecoveryOwner> reserve_recovery(const std::shared_ptr<DocRefs>& doc) {
    std::wstring initial_canon;
    {
        std::wstring lib_path, raw_path;
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            lib_path = doc->library_path;
            raw_path = doc->path;
        }
        if (!lib_path.empty()) initial_canon = std::move(lib_path);
        else if (is_project_path(raw_path)) {
            try { initial_canon = library::canonical(raw_path); }
            catch (const std::exception&) {}
        }
    }
    return std::make_shared<refcore::RecoveryOwner>(
        persistence_view(*doc),
        [](const std::function<void()>& f) { std::lock_guard<std::recursive_mutex> g(boards_lock); f(); },
        [doc] { return live_document(doc) != nullptr; },
        &refs_project_gate(),
        doc->doc_key,
        std::move(initial_canon));
}
static void recover_selected(const std::shared_ptr<DocRefs>& doc, const refcore::DocVersion& chosen,
                             const std::vector<unsigned char>& encoded,
                             std::shared_ptr<refcore::RecoveryOwner> reserved = {}) {
    auto owner = reserved ? std::move(reserved) : reserve_recovery(doc);
    struct Finish { refcore::RecoveryOwner& owner; ~Finish() { owner.cancel(); } } finish{*owner};
    // Drain an already admitted normal writer, never while the UI or board lock is held.
    with_refs_writer([] {});
    std::vector<std::unique_ptr<RefImage>> items;
    int w = 0, h = 0;
    uintptr_t original_native = 0, view = 0;
    std::wstring original_path;
    on_ui([&] {
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        auto* b = live_document(doc);
        if (!b) throw std::runtime_error("document closed");
        view = b->view_obj;
    });
    on_ui([&] {
        original_native = sai::view_doc(view);
        original_path = sai::doc_path(original_native);
    });
    std::wstring verified_project_canon;
    if (is_project_path(original_path)) {
        try {
            auto canon = library::canonical(original_path);
            if (!library::identity(canon).empty()) verified_project_canon = std::move(canon);
        } catch (const std::exception&) {}
    }
    if (!verified_project_canon.empty()) owner->set_target_path(verified_project_canon);
    refcore::RecoverSteps s;
    s.has_selection = true;
    s.selection = chosen;
    s.observe = [&] { return recovery_version(doc); };
    s.decode = [&] { decode_refs_snapshot(encoded, &items, &w, &h); };
    s.flush = [&](std::wstring* problem, uint64_t* own_epoch) {
        HWND hwnd;
        uintptr_t current_view;
        {
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            auto* b = live_document(doc);
            if (!b) throw std::runtime_error("document closed");
            hwnd = b->hwnd;
            current_view = b->view_obj;
        }
        Board temporary(hwnd, current_view, doc);
        refcore::FlushOutcome outcome = refcore::FlushOutcome::failed_unkept;
        const bool ok = flush_refs(temporary, problem, own_epoch, owner->token(), &outcome);
        if (outcome == refcore::FlushOutcome::deferred || outcome == refcore::FlushOutcome::expired)
            throw std::runtime_error("current board flush deferred; recovery cancelled");
        std::lock_guard<std::recursive_mutex> g(boards_lock);
        return ok && doc->saved_version == doc->content_version;
    };
    s.commit = [&](bool current_saved, const std::function<bool()>& unchanged) {
        with_refs_writer([&] {
            library::Record r;
            uint64_t expected = 0;
            bool was_loaded = false;
            bool path_rebound = false;
            std::wstring target_canon;
            {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                if (!unchanged()) throw std::runtime_error("document changed before recovery commit");
                was_loaded = doc->loaded;
                const std::wstring effective_path =
                    !verified_project_canon.empty() ? verified_project_canon : doc->library_path;
                r.path = effective_path;
            }
            if (!r.path.empty()) target_canon = library::canonical(r.path);
            {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                if (!unchanged()) throw std::runtime_error("document changed before recovery commit");
                const std::wstring effective_path =
                    !verified_project_canon.empty() ? verified_project_canon : doc->library_path;
                if (effective_path.empty()) target_canon.clear();
                path_rebound = !target_canon.empty() && _wcsicmp(doc->library_path.c_str(), target_canon.c_str()) != 0;
                owner->begin_commit(target_canon);
                was_loaded = doc->loaded;
                expected = doc->library_revision;
                r.id = doc->library_id;
                r.path = target_canon;
                r.supersedes = path_rebound ? std::wstring() : doc->library_supersedes;
            }
            const bool branch = !current_saved || path_rebound || r.id.empty() || library::blocked(r.id);
            if (branch) r.id = library::new_id();
            if (!r.path.empty()) r.identity = library::identity(r.path);
            r.refs = encoded;
            if (branch && !r.path.empty()) {
                auto prev = library::resolve(r.path).id;
                if (prev != r.id) r.supersedes = std::move(prev);
            }
            auto c = library::commit(r, branch ? 0 : expected, unchanged);
            owner->published({std::move(c.id), std::move(c.identity), std::move(c.supersedes), c.revision},
                             r.path, was_loaded);
#ifdef REFBOARD_TEST
            if (test_recovery_committed) { auto once = std::move(test_recovery_committed); test_recovery_committed = {}; once(); }
#endif
        });
    };
    s.apply = [&](const std::function<bool()>& unchanged) {
#ifdef REFBOARD_TEST
        if (test_recovery_waiting_ui) { auto once = std::move(test_recovery_waiting_ui); test_recovery_waiting_ui = {}; once(); }
#endif
        on_ui([&] {
            {
                std::lock_guard<std::recursive_mutex> g(boards_lock);
                if (!unchanged()) throw std::runtime_error("document changed or closed");
            }
            // Host objects and file attributes are read on UI, before the no-throw replacement section.
            if (sai::view_doc(view) != original_native || sai::doc_path(original_native) != original_path) {
                owner->lose_binding();
                throw std::runtime_error("host document/path changed");
            }
            std::wstring prepared_saved_path = is_project_path(original_path) ? original_path : std::wstring();
            WIN32_FILE_ATTRIBUTE_DATA attr{};
            const bool has_doc_written =
                !original_path.empty() && GetFileAttributesExW(original_path.c_str(), GetFileExInfoStandard, &attr) != 0;
            std::lock_guard<std::recursive_mutex> g(boards_lock);
            owner->apply(unchanged, [&] {
                Board& b = *live_document(doc);
                for (auto& item : items) item->id = next_ref_id();
                b.refs = std::move(items);
                b.selected.clear();
                b.doc_w = w;
                b.doc_h = h;
                b.canvas_history.clear();
                b.canvas_pos = b.file_pos = 0;
                ++b.content_version;
                b.saved_version = b.content_version;
                ++doc->load_epoch;
                b.loaded = true;
                doc->loading = false;
                doc->load_held = false;
                doc->held_file.clear();
                doc->held_bytes = 0;
                doc->held_written = {};
                refcore::load_succeeded(doc->load_backoff);
                if (!prepared_saved_path.empty()) b.saved_path.swap(prepared_saved_path);
                if (has_doc_written) b.doc_written = attr.ftLastWriteTime;
                doc->pending_rebind = false;
                doc->pending_rebind_path.clear();
                b.changed();
                PostMessageW(b.hwnd, WM_RB_INIT, 0, 0);
            });
        });
    };
    refcore::recover_transaction(s);
}

void recover_board(Board& initial,const std::vector<unsigned char>& encoded){
    std::shared_ptr<DocRefs> doc;
    {std::lock_guard<std::recursive_mutex> g(boards_lock);doc=initial.doc;}
    recover_selected(doc,recovery_version(doc),encoded);
}

namespace {
struct Choice {
    std::vector<std::wstring> rows;
    std::wstring text;
    const wchar_t* prompt=nullptr;
    HWND field=nullptr;
    bool edit=false,done=false,accepted=false;
    int selected=-1;
};
LRESULT CALLBACK choice_proc(HWND w,UINT m,WPARAM wp,LPARAM lp) {
    auto* d=reinterpret_cast<Choice*>(GetWindowLongPtrW(w,GWLP_USERDATA));
    if(m==WM_NCCREATE){d=static_cast<Choice*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);SetWindowLongPtrW(w,GWLP_USERDATA,LONG_PTR(d));}
    if(!d)return DefWindowProcW(w,m,wp,lp);
    if(m==WM_CREATE) {
        const wchar_t* prompt=d->prompt?d->prompt:(d->edit?L"输入要新建的完整目录路径（已有目录不会覆盖）：":
            L"选择要复制到当前作品的条目。原条目和当前历史均保留。");
        CreateWindowW(L"STATIC",prompt,WS_CHILD|WS_VISIBLE,12,10,720,40,w,nullptr,nullptr,nullptr);
        d->field=CreateWindowExW(WS_EX_CLIENTEDGE,d->edit?L"EDIT":L"LISTBOX",d->edit?d->text.c_str():L"",WS_CHILD|WS_VISIBLE|WS_TABSTOP|(d->edit?ES_AUTOHSCROLL:LBS_NOTIFY|WS_VSCROLL|WS_HSCROLL),12,52,720,d->edit?30:280,w,HMENU(10),nullptr,nullptr);
        if(!d->edit){for(auto& row:d->rows)SendMessageW(d->field,LB_ADDSTRING,0,LPARAM(row.c_str()));SendMessageW(d->field,LB_SETHORIZONTALEXTENT,1800,0);SendMessageW(d->field,LB_SETCURSEL,0,0);}
        CreateWindowW(L"BUTTON",L"确定",WS_CHILD|WS_VISIBLE|WS_TABSTOP|BS_DEFPUSHBUTTON,530,345,95,30,w,HMENU(IDOK),nullptr,nullptr);
        CreateWindowW(L"BUTTON",L"取消",WS_CHILD|WS_VISIBLE|WS_TABSTOP,638,345,95,30,w,HMENU(IDCANCEL),nullptr,nullptr);
        for(HWND c=GetWindow(w,GW_CHILD);c;c=GetWindow(c,GW_HWNDNEXT))SendMessageW(c,WM_SETFONT,WPARAM(GetStockObject(DEFAULT_GUI_FONT)),TRUE);
        return 0;
    }
    if(m==WM_COMMAND&&(LOWORD(wp)==IDOK||(LOWORD(wp)==10&&HIWORD(wp)==LBN_DBLCLK))) {
        if(d->edit){wchar_t value[260];GetWindowTextW(d->field,value,260);d->text=value;if(d->text.empty())return 0;}
        else {d->selected=int(SendMessageW(d->field,LB_GETCURSEL,0,0));if(d->selected<0)return 0;}
        d->accepted=true;d->done=true;DestroyWindow(w);return 0;
    }
    if(m==WM_CLOSE||(m==WM_COMMAND&&LOWORD(wp)==IDCANCEL)){d->done=true;DestroyWindow(w);return 0;}
    return DefWindowProcW(w,m,wp,lp);
}
HWND choice_window(HWND owner,const wchar_t* title,Choice& d) {
    WNDCLASSW wc{};wc.lpfnWndProc=choice_proc;wc.lpszClassName=L"SAI2RefBoard.Library.060";wc.hInstance=GetModuleHandleW(nullptr);wc.hCursor=LoadCursorW(nullptr,MAKEINTRESOURCEW(32512));wc.hbrBackground=HBRUSH(COLOR_BTNFACE+1);RegisterClassW(&wc);
    RECT r{};GetWindowRect(owner,&r);HWND w=CreateWindowExW(WS_EX_DLGMODALFRAME,wc.lpszClassName,title,WS_CAPTION|WS_SYSMENU|WS_POPUP,(r.left+r.right-760)/2,(r.top+r.bottom-420)/2,760,420,owner,nullptr,wc.hInstance,&d);
    if(!w)throw std::runtime_error("cannot open management dialog");
    return w;
}
bool choose(HWND owner,const wchar_t* title,Choice& d) {
    HWND w=choice_window(owner,title,d);
    bool enabled=IsWindowEnabled(owner);if(enabled)EnableWindow(owner,FALSE);ShowWindow(w,SW_SHOW);SetFocus(d.field);
    MSG msg{};while(!d.done){int got=GetMessageW(&msg,nullptr,0,0);if(got<=0){if(got==0)PostQuitMessage(int(msg.wParam));break;}if(!IsDialogMessageW(w,&msg)){TranslateMessage(&msg);DispatchMessageW(&msg);}}
    if(IsWindow(w))DestroyWindow(w);if(enabled)EnableWindow(owner,TRUE);SetActiveWindow(owner);return d.accepted;
}

struct Versions {
    std::wstring project;
    std::vector<size_t> rows;
    bool recovery=false,named=false;
    size_t history=0;
    uint64_t latest_time=0;
};
struct WindowsPathOrder {
    bool operator()(const std::wstring& a,const std::wstring& b) const {
        return CompareStringOrdinal(a.c_str(),-1,b.c_str(),-1,TRUE)==CSTR_LESS_THAN;
    }
};
std::vector<Versions> group_versions(const std::vector<library::Record>& entries,
                                    const std::vector<library::Record>& recoveries,
                                    std::vector<bool>& historical) {
    std::map<std::wstring,uint64_t> latest;
    std::set<std::wstring> superseded;
    for(const auto& r:entries) {
        auto& version=latest[r.id];version=std::max(version,r.revision);
        if(!r.supersedes.empty())superseded.insert(r.supersedes);
    }
    historical.resize(entries.size());
    std::map<std::wstring,Versions,WindowsPathOrder> groups;
    for(size_t i=0;i<entries.size();++i) {
        const auto& r=entries[i];
        auto& group=groups[r.path.empty()?L"1:"+r.id:L"0:"+r.path];
        if(group.rows.empty()){
            group.named=!r.path.empty();
            group.project=r.path.empty()?L"未命名／无工程路径　"+r.id.substr(0,8):r.path;
        }
        group.rows.push_back(i);
        historical[i]=r.revision!=latest.at(r.id)||superseded.count(r.id)!=0;
        if(historical[i])++group.history;
    }
    auto sorted=[&](const auto& records,std::vector<size_t>& rows) {
        std::sort(rows.begin(),rows.end(),[&](size_t a,size_t b) {
            if(records[a].time!=records[b].time)return records[a].time>records[b].time;
            return records[a].revision>records[b].revision;
        });
    };
    std::vector<Versions> out;
    for(auto& entry:groups) {
        sorted(entries,entry.second.rows);
        entry.second.latest_time=entries[entry.second.rows.front()].time;
        out.push_back(std::move(entry.second));
    }
    std::sort(out.begin(),out.end(),[](const Versions& a,const Versions& b) {
        if(a.latest_time!=b.latest_time)return a.latest_time>b.latest_time;
        if(a.named!=b.named)return a.named;
        return WindowsPathOrder{}(a.project,b.project);
    });
    if(!recoveries.empty()) {
        Versions group{L"恢复副本",{},true};
        for(size_t i=0;i<recoveries.size();++i)group.rows.push_back(i);
        sorted(recoveries,group.rows);
        group.latest_time=recoveries[group.rows.front()].time;
        out.push_back(std::move(group));
    }
    return out;
}
std::wstring version_time(uint64_t value) {
    FILETIME ft{},local_ft{};memcpy(&ft,&value,8);
    SYSTEMTIME t{};wchar_t stamp[48]=L"时间未知";
    if(value&&FileTimeToLocalFileTime(&ft,&local_ft)&&FileTimeToSystemTime(&local_ft,&t))
        swprintf(stamp,48,L"%04u-%02u-%02u %02u:%02u",t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute);
    return stamp;
}
std::wstring human_bytes(uint64_t bytes) {
    if(!bytes)return L"0 KB";
    if(bytes<1024*1024)return std::to_wstring((bytes+1023)/1024)+L" KB";
    wchar_t buf[64]{};
    swprintf(buf,64,L"%.1f MB",double(bytes)/(1024.0*1024.0));
    return buf;
}
std::wstring project_row_label(const Versions& g) {
    if(g.recovery)return L"恢复副本　[共 "+std::to_wstring(g.rows.size())+L" 条]";
    std::wstring badge=g.history?
        (L"[共 "+std::to_wstring(g.rows.size())+L" 条，含旧历史 "+std::to_wstring(g.history)+L" 条]"):
        (L"["+std::to_wstring(g.rows.size())+L" 条（最新）]");
    if(!g.named)return g.project+L"　"+badge;
    const auto slash=g.project.find_last_of(L"\\/");
    const std::wstring name=slash==std::wstring::npos?g.project:g.project.substr(slash+1);
    return name+L"　"+badge+L"　"+g.project;
}
#ifdef REFBOARD_TEST
bool controls_check(){
    HWND owner=CreateWindowExW(0,L"STATIC",L"own hidden control test",WS_POPUP,0,0,800,600,nullptr,nullptr,nullptr,nullptr);
    Choice edit;edit.edit=true;edit.text=L"F:\\合成目录";HWND w=choice_window(owner,L"hidden path",edit);SendMessageW(w,WM_COMMAND,IDOK,0);
    bool ok=edit.done&&edit.accepted&&edit.text==L"F:\\合成目录";
    Choice list;list.rows={L"合成条目一",L"合成条目二"};w=choice_window(owner,L"hidden choice",list);SendMessageW(list.field,LB_SETCURSEL,1,0);SendMessageW(w,WM_COMMAND,MAKEWPARAM(10,LBN_DBLCLK),0);
    ok=ok&&list.done&&list.accepted&&list.selected==1;
    Choice cancel;cancel.rows={L"合成条目"};w=choice_window(owner,L"hidden cancel",cancel);SendMessageW(w,WM_CLOSE,0,0);ok=ok&&cancel.done&&!cancel.accepted;
    std::vector<library::Record> entries(4),recovery(1);
    entries[0].path=L"D:\\Work\\Scene.sai2";entries[0].id=L"scene";entries[0].revision=1;
    entries[1].path=L"d:\\work\\scene.sai2";entries[1].id=L"scene";entries[1].revision=2;
    entries[2].id=L"untitled-first";entries[3].id=L"untitled-second";
    std::vector<bool> historical;
    const auto groups=group_versions(entries,recovery,historical);
    ok=ok&&groups.size()==4&&groups[0].rows==std::vector<size_t>({1,0})&&
       groups[0].history==1&&historical[0]&&!historical[1]&&groups[1].rows.size()==1&&
       groups[2].rows.size()==1&&groups[3].recovery;
    entries[3].time=200;entries[1].time=100;
    const auto by_recent=group_versions(entries,recovery,historical);
    const auto formatted=version_time(133776000000000000ull);
    ok=ok&&by_recent[0].rows==std::vector<size_t>({3})&&by_recent[1].rows==std::vector<size_t>({1,0})&&
       formatted.find(L"UTC")==std::wstring::npos&&formatted!=L"时间未知";
    DestroyWindow(owner);return ok;
}
#endif
std::wstring folder_dialog(HWND owner,const wchar_t* title) {
    const HRESULT co=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED|COINIT_DISABLE_OLE1DDE);
    struct CoGuard { HRESULT hr; ~CoGuard(){if(SUCCEEDED(hr))CoUninitialize();} } guard{co};
    IFileOpenDialog* dialog=nullptr;
    if(SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog)))&&dialog) {
        struct ReleaseDialog { IFileOpenDialog* p; ~ReleaseDialog(){if(p)p->Release();} } rel{dialog};
        DWORD opts=0;
        if(SUCCEEDED(dialog->GetOptions(&opts)))
            dialog->SetOptions(opts|FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM|FOS_NOCHANGEDIR|FOS_PATHMUSTEXIST);
        dialog->SetTitle(title);
        const HRESULT hr=dialog->Show(owner);
        if(hr==HRESULT_FROM_WIN32(ERROR_CANCELLED))return {};
        if(SUCCEEDED(hr)) {
            IShellItem* item=nullptr;
            if(SUCCEEDED(dialog->GetResult(&item))&&item) {
                PWSTR raw=nullptr;
                std::wstring chosen;
                if(SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH,&raw))&&raw){chosen=raw;CoTaskMemFree(raw);}
                item->Release();
                if(!chosen.empty())return chosen;
            }
        }
        throw std::runtime_error(u8"请选择本机磁盘上的有效文件夹。");
    }
    BROWSEINFOW browse{};
    browse.hwndOwner=owner;
    browse.lpszTitle=title;
    browse.ulFlags=BIF_RETURNONLYFSDIRS|BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE folder=SHBrowseForFolderW(&browse);
    if(!folder)return {};
    wchar_t path[MAX_PATH]{};
    const bool selected=SHGetPathFromIDListW(folder,path)!=FALSE;
    CoTaskMemFree(folder);
    if(!selected)throw std::runtime_error(u8"请选择本机磁盘上的文件夹。");
    return path;
}
std::wstring file_dialog(HWND owner,bool save,const wchar_t* title,const wchar_t* filter,const wchar_t* extension) {
    wchar_t path[260]{};OPENFILENAMEW o{sizeof o};o.hwndOwner=owner;o.lpstrTitle=title;o.lpstrFilter=filter;o.lpstrFile=path;o.nMaxFile=260;o.lpstrDefExt=extension;
    o.Flags=OFN_EXPLORER|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|(save?0:OFN_FILEMUSTEXIST);
    if(save?GetSaveFileNameW(&o):GetOpenFileNameW(&o))return path;
    if(CommDlgExtendedError())throw std::runtime_error("file selection dialog failed");return {};
}
std::unique_ptr<Board> current(HWND w){std::lock_guard<std::recursive_mutex> g(boards_lock);auto it=boards.find(w);if(it==boards.end())throw std::runtime_error("current board unavailable");return std::make_unique<Board>(w,it->second->view_obj,it->second->doc);}
void show_error(HWND w,const std::exception& e){std::wstring detail=library::message(e);
    MessageBoxW(w,(L"操作未完成。已有资料保留。\n请检查位置、空间、权限和文件完整性。\n\n"+detail).c_str(),L"参考资料",MB_OK|MB_ICONWARNING);}
}
#ifdef REFBOARD_TEST
bool test_management_controls(){return controls_check();}
#endif
void run_management_command(HWND canvas,int cmd) {
    if(!is_management_command(cmd)||busy_windows.count(canvas))return;
    HWND owner=GetAncestor(canvas,GA_ROOT);
    auto task=[&](const std::function<void()>& work){std::wstring error;
        if(management_task(canvas,work,&error))return true;
        if(IsWindow(owner))MessageBoxW(owner,(L"操作未完成。已有资料保留。\n\n"+error).c_str(),L"参考资料",MB_OK|MB_ICONWARNING);return false;};
    try {
        if(cmd==MANAGEMENT_EXPORT){
            auto selected=current(canvas);std::wstring confirmation=L"请先在 SAI 中保存作品，再点“是”确认。\n插件无法可靠检测画稿未保存状态，也不会替你保存。\n\n确认后打包当前磁盘工程和参考；过程中发生变化将取消。";
            {std::lock_guard<std::recursive_mutex> g(boards_lock);if(selected->refs.empty())confirmation+=L"\n\n当前板为空。若原有参考，请取消并先用找回参考；继续将打包空板。";}
            if(MessageBoxW(owner,confirmation.c_str(),L"打包作品和参考",MB_YESNO|MB_ICONQUESTION|MB_DEFBUTTON2)!=IDYES)return;
            auto p=file_dialog(owner,true,L"打包作品和参考（已有文件不会覆盖）",L"作品携带包\0*.rbpack\0\0",L"rbpack");if(p.empty())return;
            if(!task([&]{package_board(*selected,p,true);}))return;MessageBoxW(owner,(L"打包成功：\n"+p).c_str(),L"参考资料",MB_OK);
        }else if(cmd==MANAGEMENT_IMPORT){
            auto p=file_dialog(owner,false,L"导入携带包",L"作品携带包\0*.rbpack\0\0",L"rbpack");if(p.empty())return;
            Choice d;d.edit=true;d.text=p.substr(0,p.find_last_of(L"\\/"))+L"\\携带包导入-"+library::new_id().substr(0,8);
            if(!choose(owner,L"选择新的导入目录",d))return;
            std::wstring target;if(!task([&]{target=library::import_package(p,d.text,validate_refs_snapshot);}))return;MessageBoxW(owner,(L"导入成功，请在 SAI 中打开：\n"+target+L"\n参考已进入当前用户资料库。").c_str(),L"参考资料",MB_OK);
        }else if(cmd==MANAGEMENT_BACKUP){
            auto p=file_dialog(owner,true,L"备份参考资料（全部历史与恢复副本）",L"参考资料备份\0*.rbbackup\0\0",L"rbbackup");if(p.empty())return;
            auto selected=current(canvas);if(!task([&]{backup_references(*selected,p);}))return;MessageBoxW(owner,(L"备份成功：\n"+p).c_str(),L"参考资料",MB_OK);
        }else if(cmd==MANAGEMENT_RESTORE){
            auto p=file_dialog(owner,false,L"恢复备份",L"参考资料备份\0*.rbbackup\0\0",L"rbbackup");if(p.empty())return;
            if(MessageBoxW(owner,L"备份将完整验证后恢复为独立条目，当前资料和较新历史保留。\n恢复后通过“找回参考”选择复制，不自动覆盖当前作品。",L"恢复备份",MB_OKCANCEL|MB_ICONINFORMATION)!=IDOK)return;
            size_t n=0;if(!task([&]{n=library::restore(p,validate_refs_snapshot);}))return;MessageBoxW(owner,(L"恢复成功："+std::to_wstring(n)+L" 个条目。\n请用“找回参考”选择。").c_str(),L"参考资料",MB_OK);
        }else if(cmd==MANAGEMENT_RECOVER){
            std::vector<library::Record> entries,recoveries;
            std::vector<Versions> groups;
            std::vector<bool> historical;
            if(!task([&]{entries=library::list(true,false);recoveries=library::recovery_index();
                         groups=group_versions(entries,recoveries,historical);}))return;
            Choice projects;
            projects.prompt=L"按最近修改时间排序（最新画的作品在最前）。可选作品找回参考图，或清理旧历史。";
            projects.rows.push_back(L"从旧 .refs 文件只读复制…");
            for(const auto& g:groups)projects.rows.push_back(project_row_label(g));
            if(!choose(owner,L"参考图资料库 · 按作品查看与清理",projects))return;
            const library::Record* record=nullptr;
            bool recovery=false;
            if(projects.selected>0) {
                const auto& g=groups.at(size_t(projects.selected-1));
                const auto& records=g.recovery?recoveries:entries;
                recovery=g.recovery;
                Choice versions;
                constexpr size_t shown=5000;
                const size_t version_count=std::min(shown,g.rows.size());
                versions.prompt=g.rows.size()>shown?L"显示最近 5000 条（本地时间）。选中版本可复制到当前画稿，底部可清理此作品记录。":
                    L"显示本机本地时间。选中一条版本可复制到当前画稿；底部可清理旧历史或删除此作品记录。";
                for(size_t i=0;i<version_count;++i) {
                    const auto& item=records[g.rows[i]];
                    if(g.recovery)versions.rows.push_back(version_time(item.time)+L"　"+item.file.substr(item.file.find_last_of(L'\\')+1));
                    else {
                        const wchar_t* kind=historical[g.rows[i]]?L"历史版本":
                            item.path.empty()||item.identity.empty()?L"未绑定":L"当前最新";
                        versions.rows.push_back(std::wstring(kind)+L"　"+version_time(item.time)+L"　第 "+
                                                std::to_wstring(item.revision)+L" 版　"+item.id.substr(0,8));
                    }
                }
                int clean_history_idx=-1,delete_all_idx=-1,clean_rec_idx=-1;
                if(g.recovery) {
                    clean_rec_idx=int(versions.rows.size());
                    versions.rows.push_back(L"【清理】清空全部恢复副本…");
                }else {
                    if(g.history>0) {
                        clean_history_idx=int(versions.rows.size());
                        versions.rows.push_back(L"【清理】仅保留最新一版，清理此作品的 "+std::to_wstring(g.history)+L" 条旧历史…");
                    }
                    delete_all_idx=int(versions.rows.size());
                    versions.rows.push_back(L"【删除】彻底删除此作品的全部参考图记录…");
                }
                if(!choose(owner,L"参考图资料库 · 查看版本与清理",versions))return;
                if(versions.selected==clean_history_idx) {
                    std::set<std::wstring> ids;
                    for(size_t idx:g.rows)ids.insert(entries[idx].id);
                    const std::wstring ask=L"为作品保留最新一版参考图，并清理它的旧历史记录：\n\n"+g.project+
                        L"\n\n清理后旧历史无法回退，但该作品最新一版参考图完整保留。是否继续？";
                    if(MessageBoxW(owner,ask.c_str(),L"清理作品旧历史",MB_OKCANCEL|MB_ICONQUESTION|MB_DEFBUTTON2)!=IDOK)return;
                    auto selected=current(canvas);library::PruneStats st;
                    if(!task([&]{st=prune_references(*selected,false,ids,false);}))return;
                    MessageBoxW(owner,(L"已清理该作品的 "+std::to_wstring(st.removed_commits)+L" 条旧历史与 "+
                        std::to_wstring(st.removed_objects)+L" 个无用图片分块，释放空间 "+human_bytes(st.freed_bytes)+L"。").c_str(),
                        L"参考资料",MB_OK);
                    return;
                }
                if(versions.selected==delete_all_idx) {
                    std::vector<std::wstring> files;
                    for(size_t idx:g.rows)files.push_back(entries[idx].file);
                    const std::wstring ask=L"彻底删除以下作品在资料库中的全部 "+std::to_wstring(files.size())+
                        L" 条参考图记录（不会改动你的 .sai2 画稿本身）：\n\n"+g.project+
                        L"\n\n删除后不可找回（若该画稿正处于打开状态将拒绝删除）。确认删除？";
                    if(MessageBoxW(owner,ask.c_str(),L"彻底删除作品参考图记录",MB_OKCANCEL|MB_ICONWARNING|MB_DEFBUTTON2)!=IDOK)return;
                    auto selected=current(canvas);library::PruneStats st;
                    if(!task([&]{st=delete_project_references(*selected,files,g.named?g.project:std::wstring());}))return;
                    MessageBoxW(owner,(L"已删除该作品的 "+std::to_wstring(st.removed_commits)+L" 条记录与 "+
                        std::to_wstring(st.removed_objects)+L" 个独占图片分块，释放空间 "+human_bytes(st.freed_bytes)+L"。").c_str(),
                        L"参考资料",MB_OK);
                    return;
                }
                if(versions.selected==clean_rec_idx) {
                    const std::wstring ask=L"清空全部 "+std::to_wstring(recoveries.size())+
                        L" 个临时恢复副本？（各作品正常的最新参考图与历史记录不受影响。）\n\n确认清空？";
                    if(MessageBoxW(owner,ask.c_str(),L"清空恢复副本",MB_OKCANCEL|MB_ICONWARNING|MB_DEFBUTTON2)!=IDOK)return;
                    auto selected=current(canvas);library::PruneStats st;
                    const std::set<std::wstring> none={L"00000000000000000000000000000000"};
                    if(!task([&]{st=prune_references(*selected,false,{},true);}))return;
                    (void)none;
                    MessageBoxW(owner,(L"清理完成：已移除 "+std::to_wstring(st.removed_recoveries)+L" 个恢复副本、"+
                        std::to_wstring(st.removed_commits)+L" 条旧历史与 "+std::to_wstring(st.removed_objects)+
                        L" 个无用图片分块，释放空间 "+human_bytes(st.freed_bytes)+L"。").c_str(),L"参考资料",MB_OK);
                    return;
                }
                record=&records.at(g.rows.at(size_t(versions.selected)));
            }
            // Freeze the target when the choice is accepted, before any payload I/O or dialog.
            auto selected=current(canvas);const auto doc=selected->doc;const auto chosen=recovery_version(doc);
            library::Bytes bytes;
            if(!record){auto p=file_dialog(owner,false,L"选择旧 refs（仅复制，原文件保留）",L"旧参考资料\0*.refs\0\0",L"refs");if(p.empty())return;if(!task([&]{bytes=library::read_legacy(p);}))return;}
            else if(!task([&]{bytes=recovery?library::recovery_bytes(record->file):library::board_bytes(*record);}))return;
            if(MessageBoxW(owner,L"把所选参考复制到当前作品？\n当前板将先保存为历史，原条目保留；当前作品随后独立演进。",L"找回参考",MB_OKCANCEL|MB_ICONQUESTION)!=IDOK)return;
            auto recovery_owner=reserve_recovery(doc);
            if(!task([&]{recover_selected(doc,chosen,bytes,recovery_owner);}))return;MessageBoxW(owner,L"参考已找回并保存。原条目保留。",L"参考资料",MB_OK);
        }else if(cmd==MANAGEMENT_MOVE){
            const auto path=folder_dialog(owner,L"选择新的参考图资料库文件夹（建议新建或选择一个空文件夹）");
            if(path.empty())return;
            std::wstring confirmation=L"搬迁到：\n"+path+
                L"\n\n请保存作品并关闭所有 SAI2 窗口。下次启动会自动复制参考图并校验启用新位置。\n原资料库副本会暂时保留，确认新位置一切正常后可在菜单里点击“清理搬家留下的旧资料库副本”释放旧空间。";
            if(MessageBoxW(owner,confirmation.c_str(),L"搬迁参考图资料库",MB_OKCANCEL|MB_ICONINFORMATION|MB_DEFBUTTON2)!=IDOK)return;
            library::schedule_move(path);
            MessageBoxW(owner,L"已安排搬迁。请保存画稿并关闭所有 SAI2 窗口，再重新打开 SAI2。",L"搬迁参考图资料库",MB_OK);
        }else if(cmd==MANAGEMENT_PRUNE){
            auto selected=current(canvas);library::PruneStats preview;
            if(!task([&]{preview=prune_references(*selected,true);}))return;
            if(!preview.removed_commits&&!preview.removed_recoveries&&!preview.removed_objects) {
                MessageBoxW(owner,L"当前资料库已经很精简，没有冗余的旧历史版本或无用图片分块需要清理。",L"清理旧历史版本",MB_OK|MB_ICONINFORMATION);
                return;
            }
            const std::wstring ask=L"将保留每幅作品最新一版的参考图，并清理冗余历史数据：\n\n"
                L"• 旧历史记录："+std::to_wstring(preview.removed_commits)+L" 条\n"
                L"• 已入库的临时恢复副本："+std::to_wstring(preview.removed_recoveries)+L" 个\n"
                L"• 无引用的图片分块："+std::to_wstring(preview.removed_objects)+L" 个\n"
                L"• 预计可释放空间："+human_bytes(preview.freed_bytes)+
                L"\n\n清理后旧历史过程无法回退，但每幅画当前的参考图完整保留。是否立即清理？";
            if(MessageBoxW(owner,ask.c_str(),L"清理旧历史版本并释放空间",MB_OKCANCEL|MB_ICONQUESTION|MB_DEFBUTTON2)!=IDOK)return;
            library::PruneStats done;
            if(!task([&]{done=prune_references(*selected,false);}))return;
            MessageBoxW(owner,(L"清理完成！\n\n已清理 "+std::to_wstring(done.removed_commits)+L" 条旧历史、"+
                std::to_wstring(done.removed_recoveries)+L" 个已入库恢复副本、"+
                std::to_wstring(done.removed_objects)+L" 个无用图片分块。\n共释放磁盘空间："+human_bytes(done.freed_bytes)+L"。").c_str(),
                L"清理旧历史版本",MB_OK);
        }else if(cmd==MANAGEMENT_CLEAN_PREVIOUS){
            const auto loc=library::location();
            if(loc.previous.empty()) {
                MessageBoxW(owner,L"当前没有搬家后遗留的旧资料库副本需要清理。",L"清理搬家旧副本",MB_OK|MB_ICONINFORMATION);
                return;
            }
            if(!loc.pending.empty()) {
                MessageBoxW(owner,L"当前还有尚未完成的资料库搬迁计划，请先关闭所有 SAI2 窗口并重开完成搬迁后，再清理旧副本。",L"清理搬家旧副本",MB_OK|MB_ICONWARNING);
                return;
            }
            uint64_t old_bytes=0;
            if(!task([&]{old_bytes=library::previous_location_bytes();}))return;
            const std::wstring ask=L"正在使用的资料库位置：\n"+loc.active+
                L"\n\n待清理的搬家前旧副本：\n"+loc.previous+
                L"\n占用空间："+human_bytes(old_bytes)+
                L"\n\n请确认当前参考图已能正常显示后再清理。清理仅删除旧资料库副本，不会删除配置记录，也不会影响新位置的资料库。是否立即清理？";
            if(MessageBoxW(owner,ask.c_str(),L"清理搬家留下的旧资料库副本",MB_OKCANCEL|MB_ICONWARNING|MB_DEFBUTTON2)!=IDOK)return;
            uint64_t freed=0;
            if(!task([&]{freed=library::clean_previous_location();}))return;
            MessageBoxW(owner,(L"旧资料库副本已清理完成，释放磁盘空间："+human_bytes(freed)+L"。").c_str(),L"清理搬家旧副本",MB_OK);
        }else if(cmd==MANAGEMENT_STATUS){
            const auto loc=library::location();
            std::wstring status=L"参考资料是用户数据，可使用菜单自带的清理功能精简空间。\n\n当前资料库：\n"+loc.active;
            if(!loc.pending.empty()) {
                status+=L"\n\n待搬迁到：\n"+loc.pending;
                status+=loc.deferred?L"\n（上次启动时检测到后台还有其他 SAI2 进程未退出，暂未搬迁；请完全退出所有 SAI2 后重开。）":
                                     L"\n（关闭所有 SAI2 窗口后再重新启动，搬迁就会开始。）";
            }
            uint64_t prev_used=0;
            std::wstring last;uint64_t used=0,limit=library::package_limit();
            if(!task([&]{last=library::last_backup();used=library::storage_bytes();if(!loc.previous.empty())prev_used=library::previous_location_bytes();}))return;
            if(!loc.previous.empty())status+=L"\n\n搬迁前留下的旧副本（可用菜单一键清理）：\n"+loc.previous+L"（约 "+human_bytes(prev_used)+L"）";
            if(!loc.error.empty())status+=L"\n\n上次搬迁未完成，当前资料库继续使用：\n"+loc.error;
            status+=L"\n\n最近成功备份：\n";
            status+=last.empty()?L"尚无成功备份":last;
            status+=L"\n\n当前磁盘占用："+human_bytes(used)+L"（含历史及恢复副本）\n单个备份包/携带包上限："+std::to_wstring(limit/(1024*1024))+L" MB。可用“清理旧历史版本并释放空间”随时瘦身。";
            if(used>limit)status+=L"\n注意：当前占用已超过单包上限，建议先点“清理旧历史版本并释放空间”瘦身后再创建备份包，或关闭 SAI2 后直接复制资料库文件夹备份。";
            {std::lock_guard<std::recursive_mutex> g(boards_lock);auto it=boards.find(canvas);if(it!=boards.end()){status+=L"\n\n当前画稿状态："+(it->second->doc->library_error.empty()?(it->second->doc->library_revision?std::wstring(L"已正常关联参考图"):std::wstring(L"尚无关联（若改过画稿文件名，可用“按作品查看历史并找回参考图”找回）")):it->second->doc->library_error);
                if(!it->second->loaded){retry_refs_load(*it->second);status+=L"\n（参考尚未载入：已安排立即重试载入一次。）";}}}
            status+=L"\n\n在 SAI2 内“另存为”会自动延续参考图；若在资源管理器里改了画稿文件名，可通过参考图右上角“⋯ → 参考图备份与找回 → 按作品查看历史并找回参考图”恢复。";
            MessageBoxW(owner,status.c_str(),L"资料库状态",MB_OK);
        }
    }catch(const std::exception& e){show_error(owner,e);}
}
void show_management(HWND canvas) {
    if(busy_windows.count(canvas))return;
    auto menu=management_menu();
    POINT at{};GetCursorPos(&at);
    if(auto button=GetDlgItem(canvas,MANAGEMENT_BUTTON)){RECT rect{};if(GetWindowRect(button,&rect))at={rect.left,rect.bottom};}
    int cmd=TrackPopupMenuEx(menu,TPM_RETURNCMD|TPM_NONOTIFY,at.x,at.y,canvas,nullptr);DestroyMenu(menu);
    run_management_command(canvas,cmd);
}

namespace {
struct Progress {std::atomic<bool>* cancel;};
LRESULT CALLBACK progress_proc(HWND w,UINT m,WPARAM wp,LPARAM lp){
    auto p=reinterpret_cast<Progress*>(GetWindowLongPtrW(w,GWLP_USERDATA));
    if(m==WM_NCCREATE){p=static_cast<Progress*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);SetWindowLongPtrW(w,GWLP_USERDATA,LONG_PTR(p));}
    if(p&&(m==WM_CLOSE||(m==WM_COMMAND&&LOWORD(wp)==IDCANCEL))){*p->cancel=true;SetWindowTextW(w,L"正在取消；已提交的资料保留…");EnableWindow(GetDlgItem(w,IDCANCEL),FALSE);return 0;}
    return DefWindowProcW(w,m,wp,lp);
}
}
bool management_task(HWND owner,const std::function<void()>& work,std::wstring* error) {
    if(!busy_windows.insert(owner).second){if(error)*error=L"已有参考资料操作正在进行，请等待或取消。";return false;}
    struct Busy{HWND w;~Busy(){busy_windows.erase(w);if(IsWindow(w))position_management(w);}} busy{owner};
    if(auto button=GetDlgItem(owner,MANAGEMENT_BUTTON))SetWindowTextW(button,L"正在处理…");
    std::shared_ptr<DocRefs> selected_doc;
    {std::lock_guard<std::recursive_mutex> g(boards_lock);auto it=boards.find(owner);if(it!=boards.end())selected_doc=it->second->doc;}
    std::atomic<bool> cancel{false};Progress state{&cancel};
    HANDLE done=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if(!done){if(error)*error=L"无法创建后台任务。";return false;}
    struct Event{HANDLE h;~Event(){CloseHandle(h);}} event{done};
    WNDCLASSW wc{};wc.lpfnWndProc=progress_proc;wc.lpszClassName=L"SAI2RefBoard.Progress.060";wc.hInstance=GetModuleHandleW(nullptr);RegisterClassW(&wc);
    HWND progress=CreateWindowExW(WS_EX_TOOLWINDOW,wc.lpszClassName,L"正在处理参考资料…",WS_CAPTION|WS_SYSMENU|WS_POPUP,0,0,340,120,owner,nullptr,wc.hInstance,&state);
    if(!progress){if(error)*error=L"无法创建任务窗口。";return false;}
    CreateWindowW(L"STATIC",L"验证和磁盘读写正在后台进行。",WS_CHILD|WS_VISIBLE,12,10,310,25,progress,nullptr,wc.hInstance,nullptr);
    CreateWindowW(L"BUTTON",L"取消",WS_CHILD|WS_VISIBLE,220,45,90,28,progress,HMENU(IDCANCEL),wc.hInstance,nullptr);
    if(IsWindowVisible(owner))ShowWindow(progress,SW_SHOWNOACTIVATE);
    std::exception_ptr failure;std::thread worker;std::mutex callbacks_lock;
    std::deque<std::shared_ptr<std::packaged_task<void()>>> callbacks;
    try{worker=std::thread([&]{
        try{library::cancelled=[&]{return cancel.load();};
            ui_submit=[&](const std::function<void()>& fn){
                auto call=std::make_shared<std::packaged_task<void()>>([&]{if(cancel||!IsWindow(owner))throw std::runtime_error("document closed; operation cancelled");fn();});auto future=call->get_future();
                {std::lock_guard<std::mutex> g(callbacks_lock);callbacks.push_back(call);}future.get();
            };host_reads_on=ui_submit;work();}
        catch(...){failure=std::current_exception();}
        host_reads_on={};ui_submit={};library::cancelled={};SetEvent(done);
    });}catch(const std::exception& e){DestroyWindow(progress);if(error)*error=library::message(e);return false;}
    bool quit=false;WPARAM quit_code=0;
    while(WaitForSingleObject(done,0)!=WAIT_OBJECT_0){
        MsgWaitForMultipleObjects(1,&done,FALSE,50,QS_ALLINPUT);
        MSG msg{};while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){
            if(msg.message==WM_QUIT){quit=true;quit_code=msg.wParam;cancel=true;continue;}
            if(!IsDialogMessageW(progress,&msg)){TranslateMessage(&msg);DispatchMessageW(&msg);}
        }
        if(!IsWindow(owner))cancel=true;
        if(selected_doc){std::lock_guard<std::recursive_mutex> g(boards_lock);auto it=boards.find(owner);if(it==boards.end()||it->second->doc!=selected_doc)cancel=true;}
        std::deque<std::shared_ptr<std::packaged_task<void()>>> ready;
        {std::lock_guard<std::mutex> g(callbacks_lock);ready.swap(callbacks);}for(auto& call:ready)(*call)();
    }
    worker.join();DestroyWindow(progress);if(quit)PostQuitMessage(int(quit_code));
    if(failure){try{std::rethrow_exception(failure);}catch(const std::exception& e){if(error)*error=library::message(e);}catch(...){if(error)*error=L"后台操作失败，已有资料保留。";}return false;}
    return true;
}
