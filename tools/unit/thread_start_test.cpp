// Review r1 item 4 (high): a worker thread that fails to start (2nd or a later thread of the pool) must
// not terminate the process; every started thread is joined, the current thread does the rest, and the
// result is complete with nothing done twice. Real refsfile.cpp decode pool (v4 writer/parser) and the
// real board.cpp row-band renderer, each in a real child process whose exit code is checked.
#define REFBOARD_REAL_MANAGEMENT
#define REFBOARD_REAL_LOAD
#define main original_interaction_suite
#include "interaction_test.cpp"
#undef main
#include "workers.h"
#include "refsfile.h"
namespace sai {uintptr_t base;const Host* host;
bool doc_size(uintptr_t,int* w,int* h){*w=1600;*h=1000;return true;}
bool safe_read(uintptr_t,void*,size_t){return false;}
void* inline_hook(uintptr_t,const unsigned char*,size_t,void*){return nullptr;}
void* inline_hook_at(void*,const unsigned char*,size_t,void*){return nullptr;}}
void loaded_ref(RefImage&){}
std::unique_ptr<RefImage> decode_image(refcore::SharedBytes bytes,const std::wstring& name,std::string*){
    Sleep(3);auto r=std::make_unique<RefImage>();r->w=10;r->h=10;r->name=name;r->encoded=std::move(bytes);return r;}
std::unique_ptr<RefImage> decode_image(std::vector<uint8_t> bytes,const std::wstring& name,std::string* err){return decode_image(std::make_shared<const std::vector<uint8_t>>(std::move(bytes)),name,err);}

int test_read(const std::wstring&,std::vector<std::unique_ptr<RefImage>>*,int*,int*,DocRefs::StoredFile*);
bool test_write(const std::wstring&,const std::vector<std::unique_ptr<RefImage>>&,int,int,DocRefs::StoredFile*);
static int decode_child(const std::wstring& dir,int fail_at){
    std::vector<std::unique_ptr<RefImage>> refs;
    for(int i=0;i<40;++i){auto r=std::make_unique<RefImage>();r->w=10;r->h=10;r->scale=1;r->x=i;r->name=L"img"+std::to_wstring(i)+L".png";
        r->encoded=std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{uint8_t(i),1,2,3});refs.push_back(std::move(r));}
    const auto p=dir+L"\\forty-"+std::to_wstring(fail_at)+L".refs";DocRefs::StoredFile st;if(!test_write(p,refs,1600,1000,&st))return 6;
    test_thread_starts=0;test_thread_faults=0;test_thread_fail_at=fail_at;
    std::vector<std::unique_ptr<RefImage>> back;int w,h;DocRefs::StoredFile st2;const int r=test_read(p,&back,&w,&h,&st2);
    printf("decode fail_at=%d read=%d loaded=%zu starts=%d faults=%d\n",fail_at,r,back.size(),test_thread_starts,test_thread_faults);
    if(r!=1||back.size()!=40)return 7;
    for(int i=0;i<40;++i)if(!back[i]||!back[i]->encoded||(*back[i]->encoded)[0]!=i||back[i]->name!=L"img"+std::to_wstring(i)+L".png"||back[i]->x!=i)return 8;
    return test_thread_faults==1?0:9;
}
static int render_child(int fail_at){
    auto d=std::make_shared<DocRefs>();Board b(HWND(1),1,d);
    std::vector<uint32_t> cache(1000*800);b.cache_w=1000;b.cache_h=800;b.cache_bits=cache.data();
    auto r=std::make_unique<RefImage>();r->id=1;r->w=600;r->h=500;r->x=50;r->y=0;r->scale=1;r->set_rot(0);
    Level l;l.w=600;l.h=500;l.bits.reset(new uint32_t[600*500]);for(uint32_t i=0;i<600u*500u;++i)l.bits[i]=0xff000000u|((i*2654435761u)>>8);
    r->levels.push_back(std::move(l));b.refs.push_back(std::move(r));
    const sai::View v=view(0,2);const RECT all{0,0,1000,800};
    try{
        b.span_lo.assign(800,1000);b.span_hi.assign(800,0);test_thread_fail_at=0;render(b,v,all,false);
        const auto reference=cache;const auto lo=b.span_lo,hi=b.span_hi;size_t covered=0;for(auto c:reference)covered+=c!=0;
        std::fill(cache.begin(),cache.end(),0xdeadbeefu);b.span_lo.assign(800,1000);b.span_hi.assign(800,0);
        test_thread_starts=0;test_thread_faults=0;test_thread_fail_at=fail_at;render(b,v,all,false);
        printf("render fail_at=%d starts=%d faults=%d covered=%zu same=%d\n",fail_at,test_thread_starts,test_thread_faults,covered,cache==reference&&b.span_lo==lo&&b.span_hi==hi);
        if(covered<500000)return 12;
        return cache==reference&&b.span_lo==lo&&b.span_hi==hi&&test_thread_faults==1?0:10;
    }catch(const std::exception& e){printf("render threw: %s\n",e.what());return 11;}
}
static DWORD child(const wchar_t* mode,int fail_at,const std::wstring& dir){
    wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);
    auto cmd=L"\""+std::wstring(exe)+L"\" \""+dir+L"\" "+mode+L" "+std::to_wstring(fail_at);
    STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
    if(!CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi))return 998;
    WaitForSingleObject(pi.hProcess,30000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);return code;
}
int wmain(int argc,wchar_t** argv){
    setvbuf(stdout,nullptr,_IONBF,0);if(argc<2)return 80;const std::wstring dir=argv[1];
    if(argc==4){const int at=_wtoi(argv[3]);return !wcscmp(argv[2],L"--decode")?decode_child(dir,at):render_child(at);}
    printf("hardware_concurrency=%u\n",std::thread::hardware_concurrency());
    struct Case{const wchar_t* mode;int at;const char* name;} cases[]={
        {L"--decode",1,"decode pool: 2nd thread fails to start, child exits 0 with all 40 refs once"},
        {L"--decode",3,"decode pool: 4th thread fails to start, child exits 0 with all 40 refs once"},
        {L"--render",2,"render pool: 3rd thread fails to start, child exits 0 with identical complete pixels"},
        {L"--render",6,"render pool: 7th thread fails to start, child exits 0 with identical complete pixels"}};
    for(auto& c:cases){DWORD code=child(c.mode,c.at,dir);printf("child %ls %d exit=%lu (0x%08lx)\n",c.mode,c.at,code,code);check(c.name,code==0);}
    printf(failures?"%d failed\n":"all passed\n",failures);return failures?1:0;
}
