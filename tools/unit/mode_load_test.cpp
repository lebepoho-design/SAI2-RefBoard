// Deterministically interleave the actual menu action inside real finish_load's unlocked decode.
// The parser, load merge, Board, menu, geometry and preference code are all the product code.
#define REFBOARD_REAL_LOAD
#define main interaction_suite_main
#include "interaction_test.cpp"
#undef main
#include <functional>
#include "canvas.h"
namespace sai {
uintptr_t base;
const Host* host;
bool doc_size(uintptr_t,int* w,int* h) {*w=1600;*h=1000;return true;}
bool safe_read(uintptr_t,void*,size_t) {return false;}
void* inline_hook(uintptr_t,const unsigned char*,size_t,void*) {return nullptr;}
void* inline_hook_at(void*,const unsigned char*,size_t,void*) {return nullptr;}
}
void loaded_ref(RefImage&) {}
static std::function<void()> during_decode;
std::unique_ptr<RefImage> decode_image(refcore::SharedBytes bytes,const std::wstring& name,std::string*) {
    if (during_decode) {auto once=std::move(during_decode);during_decode={};once();}
    auto r=std::make_unique<RefImage>();r->w=80;r->h=40;r->name=name;
    r->encoded=std::move(bytes);return r;
}
std::unique_ptr<RefImage> decode_image(std::vector<uint8_t> bytes,const std::wstring& name,std::string* err){return decode_image(std::make_shared<const std::vector<uint8_t>>(std::move(bytes)),name,err);}

bool test_write(const std::wstring&,const std::vector<std::unique_ptr<RefImage>>&,int,int,DocRefs::StoredFile*);
void test_sync();
int main(int argc,char** argv) {
    if (argc>1 && strcmp(argv[1],"--expect-fixed")==0) return interaction_suite_main(argc,argv);
    wchar_t scratch[32768];GetEnvironmentVariableW(L"LOCALAPPDATA",scratch,32768);
    HWND window=CreateWindowExW(0,L"STATIC",L"SAI2 load unit hidden",WS_POPUP,0,0,1000,800,nullptr,nullptr,nullptr,nullptr);
    auto owned=std::make_unique<Board>(window,1,std::make_shared<DocRefs>());Board& b=*owned;
    b.doc_w=1600;b.doc_h=1000;boards[window]=std::move(owned);host_view=view(37);
    // A genuinely new board: live host path and cached path empty, no load begun/completed.
    document_path.clear();save_default_fixed_size(false);add_image(b);
    check("untitled starts with real unread lifecycle and no pending path",!b.loaded&&!b.doc->loading&&b.doc->path.empty()&&document_path.empty());
    auto* untitled=b.refs.front().get();const auto before_pin=untitled->frame(host_view);
    show_ref_menu(window,untitled->id);
    check("untitled both board modes available without saving",fixed_enabled&&free_enabled);
    auto old_version=b.content_version;run_ref_command(b,fixed_command);
    check("untitled fixed action changes board and persists preference",untitled->fixed_size&&default_fixed_size()&&b.content_version>old_version);
    check("untitled fixed switch keeps full screen geometry",equal(before_pin,untitled->frame(host_view)));
    add_image(b);check("untitled new import follows fixed mode",b.refs.back()->fixed_size);
    double at[2]={-200,100};add_image(b,at);check("untitled positioned paste follows fixed mode",b.refs.back()->fixed_size);
    wchar_t exe[MAX_PATH]{};GetModuleFileNameW(nullptr,exe,MAX_PATH);
    std::wstring command=L"\""+std::wstring(exe)+L"\" --expect-fixed";
    STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=9;
    bool launched=CreateProcessW(nullptr,command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi);
    if(launched){WaitForSingleObject(pi.hProcess,10000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}
    check("untitled fixed preference survives a fresh process",launched&&code==0);
    old_version=b.content_version;run_ref_command(b,free_command);
    check("untitled ordinary action works without saving",!default_fixed_size()&&b.content_version>old_version&&std::all_of(b.refs.begin(),b.refs.end(),[](auto& r){return !r->fixed_size;}));
    add_image(b,at);check("untitled positioned paste follows ordinary mode",!b.refs.back()->fixed_size);
    check("untitled mode actions never fake completion or create a path",!b.loaded&&!b.doc->loading&&b.doc->path.empty()&&document_path.empty());
    b.refs.clear();b.selected.clear();
    document_path=std::wstring(scratch)+L"\\load-race.sai2";
    HANDLE file=CreateFileW(document_path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,0,nullptr);
    check("create isolated synthetic document",file!=INVALID_HANDLE_VALUE);if(file!=INVALID_HANDLE_VALUE)CloseHandle(file);
    std::vector<std::unique_ptr<RefImage>> saved;
    for (bool pin:{false,true}) {auto r=std::make_unique<RefImage>();r->w=80;r->h=40;r->fixed_size=pin;r->x=-200;
        r->encoded=std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{1,2,3});saved.push_back(std::move(r));}
    DocRefs::StoredFile st;check("write real mixed old refs",test_write(document_path+L".refs",saved,1600,1000,&st));
    // Host path is already named, but sync_once has not populated DocRefs::path yet.
    save_default_fixed_size(false);add_image(b);auto* imported=b.refs.back().get();
    check("named old document cache is genuinely unsynchronized",!document_path.empty()&&b.doc->path.empty()&&!b.loaded&&!b.doc->loading);
    int reads_before=document_path_reads;
    auto initial=imported->frame(host_view);const auto content=b.content_version;
    show_ref_menu(window,imported->id);
    check("unsynchronized named decision reads live host document path",document_path_reads>reads_before);
    check("before first load both board entries are disabled",!fixed_enabled&&!free_enabled);
    check("before load partial refs cannot claim whole-board consistency",!fixed_checked&&!free_checked);
    run_ref_command(b,fixed_command);
    check("before first load fixed command cannot partly succeed",!default_fixed_size()&&!imported->fixed_size&&b.content_version==content&&equal(initial,imported->frame(host_view)));
    save_default_fixed_size(true);run_ref_command(b,free_command);
    check("unsynchronized named free command cannot alter preference or refs",default_fixed_size()&&!imported->fixed_size&&b.content_version==content&&equal(initial,imported->frame(host_view)));
    save_default_fixed_size(false);
    during_decode=[&]{
        std::lock_guard<std::recursive_mutex> lock(boards_lock);
        check("actual finish_load decoder sees loading and unread",b.doc->loading&&!b.loaded);
        show_ref_menu(window,imported->id);
        check("during real decode both mode entries are disabled",!fixed_enabled&&!free_enabled);
        check("during decode partial refs cannot claim whole-board consistency",!fixed_checked&&!free_checked);
        const auto version=b.content_version;const auto geometry=imported->frame(host_view);
        save_default_fixed_size(false);run_ref_command(b,fixed_command);
        check("during real decode fixed command leaves preference and refs untouched",!default_fixed_size()&&!imported->fixed_size&&b.content_version==version&&equal(geometry,imported->frame(host_view)));
        save_default_fixed_size(true);run_ref_command(b,free_command);
        check("during real decode free command leaves preference and refs untouched",default_fixed_size()&&!imported->fixed_size&&b.content_version==version&&equal(geometry,imported->frame(host_view)));
        save_default_fixed_size(false);
    };
    test_sync();
    check("actual load completes and merges all three images",b.loaded&&!b.doc->loading&&b.refs.size()==3&&!during_decode);
    check("no accepted mode means old fixed flags stay mixed",b.refs.size()==3&&!b.refs[0]->fixed_size&&b.refs[1]->fixed_size&&!imported->fixed_size);
    show_ref_menu(window,imported->id);
    check("after load both mode entries become enabled",fixed_enabled&&free_enabled);
    run_ref_command(b,fixed_command);
    check("after load user can truly fix all old and new refs",default_fixed_size()&&std::all_of(b.refs.begin(),b.refs.end(),[](auto& r){return r->fixed_size;}));
    run_ref_command(b,free_command);
    check("after load user can truly release all old and new refs",!default_fixed_size()&&std::all_of(b.refs.begin(),b.refs.end(),[](auto& r){return !r->fixed_size;}));
    // 0.5.2: an untitled document only exported as an image. The real sync never reads or writes a
    // sidecar for the image, the refs stay unsaved in memory, and as nothing will ever be loaded the
    // board modes must stay usable (0.5.1 instead loaded and wrote "<image>.refs").
    boards.clear();
    {
        auto again=std::make_unique<Board>(window,1,std::make_shared<DocRefs>());Board& u=*again;
        u.doc_w=1600;u.doc_h=1000;boards[window]=std::move(again);
        document_path.clear();save_default_fixed_size(false);add_image(u);add_image(u);
        // Bytes as a decoded image has them: 0.5.1 writes these refs, and must fail the checks, not crash.
        for (auto& r:u.refs) r->encoded=std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{1,2,3});
        const std::wstring exported=std::wstring(scratch)+L"\\exported-untitled.png";
        HANDLE image=CreateFileW(exported.c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,0,nullptr);
        check("create isolated synthetic exported image",image!=INVALID_HANDLE_VALUE);if(image!=INVALID_HANDLE_VALUE)CloseHandle(image);
        document_path=exported;u.edited_at=GetTickCount()-5000;const auto version=u.content_version;
        test_sync();test_sync();test_sync();
        check("untitled exported image gets no sidecar from the real sync",GetFileAttributesW((exported+L".refs").c_str())==INVALID_FILE_ATTRIBUTES);
        check("untitled exported image persists refs in the user library",u.refs.size()==2&&u.content_version==version&&u.saved_version==version&&u.loaded&&!u.doc->loading);
        show_ref_menu(window,u.refs.front()->id);
        check("untitled exported image keeps both board modes usable",fixed_enabled&&free_enabled);
        const auto before=u.content_version;run_ref_command(u,fixed_command);
        check("untitled exported image whole-board fixed really applies",u.content_version>before&&std::all_of(u.refs.begin(),u.refs.end(),[](auto& r){return r->fixed_size;}));
        run_ref_command(u,free_command);save_default_fixed_size(false);
    }
    boards.clear();DestroyWindow(window);
    printf("failures=%d\n",failures);return failures?1:0;
}
