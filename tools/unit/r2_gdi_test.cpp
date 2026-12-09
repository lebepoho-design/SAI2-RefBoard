// Controlled multi-MiB repeated encoding, actual production GDI+ decoder/refmem/parser.
#define REFBOARD_REAL_REFMEM
#define decode_image fixture_decode_image
#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
#undef decode_image
#include "../../src/image.cpp"
#include "image_budget.h"
#include <psapi.h>
int wmain(int argc,wchar_t** argv){
    if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\lib";
    try{
        // Uncompressed valid BMP: 1024x684, just above 2 MiB; no OOM or GiB fixture.
        const int w=1024,h=684;Bytes bmp(54+size_t(w)*h*3,0);bmp[0]='B';bmp[1]='M';
        poke<uint32_t>(bmp,2,uint32_t(bmp.size()));poke<uint32_t>(bmp,10,54);poke<uint32_t>(bmp,14,40);
        poke<int32_t>(bmp,18,w);poke<int32_t>(bmp,22,h);poke<uint16_t>(bmp,26,1);poke<uint16_t>(bmp,28,24);
        for(size_t i=54;i<bmp.size();++i)bmp[i]=uint8_t(i*131);
        std::string error;auto encoding=std::make_shared<const Bytes>(std::move(bmp));
        auto image=decode_image(encoding,L"multiMiB.bmp",&error);
        yes("R2 real GDI+ accepts multiMiB valid BMP",image&&image->w==w&&image->h==h&&image->encoded==encoding);
        if(!image)return 81;
        std::vector<std::unique_ptr<RefImage>> refs;
        for(int i=0;i<32;++i){auto r=std::make_unique<RefImage>();r->name=L"multiMiB.bmp";r->encoded=encoding;r->w=w;r->h=h;r->scale=1;r->x=i;refs.push_back(std::move(r));}
        const auto p=dir+L"\\repeated.refs";DocRefs::StoredFile st;
        yes("R2 actual v4 writer stores repeated shared record",test_write(p,refs,1600,1000,&st));refs.clear();image.reset();
        PROCESS_MEMORY_COUNTERS_EX before{};before.cb=sizeof before;GetProcessMemoryInfo(GetCurrentProcess(),reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&before),sizeof before);
        std::vector<std::unique_ptr<RefImage>> parsed;
        yes("R2 actual parser and concurrent GDI+ decode all 32 rows",read(p,&parsed)==OK&&parsed.size()==32);
        bool shared=parsed.size()==32;for(const auto& r:parsed)shared=shared&&r->encoded==parsed.front()->encoded;
        yes("R2 parsed RefImage owners share exact immutable encoding",shared);
        PROCESS_MEMORY_COUNTERS_EX after{};after.cb=sizeof after;GetProcessMemoryInfo(GetCurrentProcess(),reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&after),sizeof after);
        printf("MEASURE encoded=%zu rows=%zu private_before=%zu private_after=%zu peak_working_set=%zu\n",encoding->size(),parsed.size(),size_t(before.PrivateUsage),size_t(after.PrivateUsage),size_t(after.PeakWorkingSetSize));
        parsed.clear();
        image_memory::single_limit_override=8u<<20;image_memory::total_limit_override=1u<<20;
        yes("R2 parser rejects encoded budget before decode as LOW_MEMORY",read(p)==LOW_MEMORY);
        yes("R2 resource refusal retains original bytes without damage",count_damaged(p)==0&&load(p).size()>(2u<<20));
        image_memory::single_limit_override=0;image_memory::total_limit_override=0;
        yes("R2 encoded and pixel reservations release after last owner",image_memory::used()==0);
    }catch(const std::exception& e){printf("FAIL r2 GDI fixture: %s\n",e.what());++failed;}
    return failed?1:0;
}
