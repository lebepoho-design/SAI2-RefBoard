// Real input deletion + Board + refsfile parse/write/flush/reload, host/decode boundaries only.
#define REFBOARD_REAL_LOAD
#define REFBOARD_DOUBLECLICK_FIXTURE_ONLY
#include "doubleclick_test.cpp"
#include "canvas.h"
#include "library.h"
#include <fstream>
namespace sai {
uintptr_t base;const Host* host;
bool doc_size(uintptr_t,int* w,int* h){*w=1600;*h=1000;return true;}
bool safe_read(uintptr_t,void*,size_t){return false;}
void* inline_hook(uintptr_t,const unsigned char*,size_t,void*){return nullptr;}
void* inline_hook_at(void*,const unsigned char*,size_t,void*){return nullptr;}
}
void loaded_ref(RefImage&){}
std::unique_ptr<RefImage> decode_image(refcore::SharedBytes bytes,const std::wstring& name,std::string*) {
    auto r=std::make_unique<RefImage>();r->w=200;r->h=120;r->name=name;
    r->encoded=std::move(bytes);return r;
}
std::unique_ptr<RefImage> decode_image(std::vector<uint8_t> bytes,const std::wstring& name,std::string* err){return decode_image(std::make_shared<const std::vector<uint8_t>>(std::move(bytes)),name,err);}

void test_sync();
int test_read(const std::wstring&,std::vector<std::unique_ptr<RefImage>>*,int*,int*,DocRefs::StoredFile*);
using Bytes=std::vector<uint8_t>;
static Bytes file_bytes(const std::wstring& p){std::ifstream f(p.c_str(),std::ios::binary);return Bytes(std::istreambuf_iterator<char>(f),{});}
static bool file_put(const std::wstring& p,const Bytes& b){HANDLE f=CreateFileW(p.c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,0,nullptr);if(f==INVALID_HANDLE_VALUE)return false;DWORD n;bool ok=WriteFile(f,b.data(),DWORD(b.size()),&n,nullptr)&&n==b.size();CloseHandle(f);return ok;}
static bool exists(const std::wstring& p){return GetFileAttributesW(p.c_str())!=INVALID_FILE_ATTRIBUTES;}
static void sync_due(Board& b){b.edited_at=GetTickCount()-5000;test_sync();}
static int source_image(Board& b,const std::wstring& name,const Bytes& bytes,double x,double y,bool pin=false){int id=image(b,x,y,pin);auto& r=*b.find(id);r.name=name;r.encoded=std::make_shared<const Bytes>(bytes);return id;}
static const uint8_t png_data[]={137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,0,200,0,0,0,120,8,6,0,0,0,183,146,189,235,0,0,1,78,73,68,65,84,120,156,237,211,33,17,0,32,0,192,64,226,208,63,25,13,160,0,55,11,226,197,251,153,141,53,231,6,238,198,235,0,248,153,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,130,65,32,24,4,194,1,52,122,158,143,222,116,128,22,0,0,0,0,73,69,78,68,174,66,96,130};
int main(int,char**){
    wchar_t scratch[32768]{};GetEnvironmentVariableW(L"LOCALAPPDATA",scratch,32768);std::wstring dir=scratch;
    const Bytes png(png_data,png_data+sizeof png_data),jpg={0xff,0xd8,'s','y','n','t','h','e','t','i','c',0xff,0xd9};
    const auto src=dir+L"\\original.png",src2=dir+L"\\original.jpg",project=dir+L"\\board.sai2";
    check("create isolated PNG/JPG source sentinels and project",file_put(src,png)&&file_put(src2,jpg)&&file_put(project,{1,2,3}));
    canvas=CreateWindowExW(0,L"STATIC",L"RefBoard persistence unit hidden",WS_POPUP,0,0,1000,800,nullptr,nullptr,nullptr,nullptr);
    install_input(canvas);document_path=project;auto& b=fresh_board();
    int removed=source_image(b,src,png,100,100),kept=source_image(b,src2,png,500,100),pinned=source_image(b,L"pinned.png",png,700,500,true);
    b.find(kept)->set_rot(31);b.find(kept)->scale=.7;b.find(kept)->set_crop(20,0,180,120,host_view);b.find(kept)->x=500;b.find(kept)->y=100;
    b.find(pinned)->locked=true;
    test_sync();check("initial load finishes through real sync",b.loaded);sync_due(b);
    check("initial board saves three references",(!library::resolve(project).id.empty()&&!exists(project+L".refs"))&&b.saved_version==b.content_version);
    auto saved=library::resolve(project).refs;auto document=file_bytes(project);
    b.selected={removed,kept,pinned};click();b.selected={removed,kept,pinned};message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
    check("real input removes exactly one before persistence",!b.find(removed)&&b.find(kept)&&b.find(pinned)&&b.refs.size()==2);
    sync_due(b);check("real delayed writer persists removal",b.saved_version==b.content_version&&library::resolve(project).refs!=saved);
    check("PNG source still exists with exact bytes",exists(src)&&file_bytes(src)==png);
    check("JPG source and project file never changed",exists(src2)&&file_bytes(src2)==jpg&&file_bytes(project)==document);
    std::wstring problem;check("real close flush succeeds",flush_refs(b,&problem));
    auto closed=library::resolve(project).refs;auto& reopened=fresh_board();test_sync();
    check("real parser reopen has two remaining refs, no resurrection",reopened.loaded&&reopened.refs.size()==2&&std::none_of(reopened.refs.begin(),reopened.refs.end(),[&](auto& r){return r->name==src;}));
    bool ordinary=false,fixed=false;
    for(auto& r:reopened.refs){
        if(r->name==src2)ordinary=!r->fixed_size&&r->rot==31&&r->scale==.7&&r->crop_l()==20&&r->crop_r()==180&&r->x==500&&r->y==100&&*r->encoded==png;
        if(r->name==L"pinned.png")fixed=r->fixed_size&&r->locked&&r->x==700&&r->y==500&&*r->encoded==png;
    }
    check("remaining ordinary/fixed refs retain bytes crop angle placement and lock",ordinary&&fixed);
    check("opening and closing unchanged board does not create another revision",flush_refs(reopened)&&library::resolve(project).refs==closed);
    // Preserve 0.5.2's export barrier even when deletion is the new dirty edit.
    const auto export_path=dir+L"\\export.png";check("create synthetic exported file",file_put(export_path,png));
    int victim=0;for(auto& r:reopened.refs)if(r->name==src2){victim=r->id;r->set_rot(0);r->scale=1;r->crop[0]=r->crop[2]=0;r->x=100;r->y=100;}
    document_path=export_path;click_time+=GetDoubleClickTime()+1;click();message(WM_LBUTTONDOWN);message(WM_LBUTTONUP);sync_due(reopened);
    check("export-time doubleclick still removes only intended image",victim&&!reopened.find(victim)&&reopened.refs.size()==1);
    check("deletion after image export writes no sidecar and updates stable library",!exists(export_path+L".refs")&&library::resolve(project).refs!=closed);
    problem.clear();bool flushed=flush_refs(reopened,&problem);std::vector<std::unique_ptr<RefImage>> recovered;int w=0,h=0;DocRefs::StoredFile st;
    library::consume(library::resolve(project).refs,[&](const auto& p){test_read(p,&recovered,&w,&h,&st);});
    check("close after export retains deletion durably in library",flushed&&recovered.size()==1&&recovered[0]->name==L"pinned.png");
    check("library snapshot preserves source images and never writes sidecars",file_bytes(src)==png&&file_bytes(src2)==jpg&&library::resolve(project).refs!=closed&&!exists(export_path+L".refs"));
    // Last image: actual save commits an empty board and preserves source/history.
    document_path=dir+L"\\last.sai2";check("create second synthetic project",file_put(document_path,{4,5}));
    auto& last=fresh_board();source_image(last,src,png,100,100);test_sync();sync_due(last);
    check("single image initially persisted",(!library::resolve(document_path).id.empty()&&!exists(document_path+L".refs")));click();message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
    check("last removal close uses real empty-board save",last.refs.empty()&&flush_refs(last)&&!exists(document_path+L".refs")&&file_bytes(src)==png);
    auto& empty=fresh_board();test_sync();check("last removed ref never resurrects on reopen",empty.loaded&&empty.refs.empty());
    boards.clear();DestroyWindow(canvas);printf("failures=%d\n",failures);return failures?1:0;
}
