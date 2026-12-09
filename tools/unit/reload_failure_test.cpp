#define REFBOARD_REAL_REFMEM
#define wmain old_refs_suite
#include "refs_test.cpp"
#undef wmain
extern int test_reload_start_failures,test_reload_queue_failures;
int wmain(int argc,wchar_t** argv){setvbuf(stdout,nullptr,_IONBF,0);if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\lib";
 auto& b=open_board(L"",true);auto r=ref(3);r->id=next_ref_id();r->w=4096;r->h=2048;
 Level fine;fine.w=4096;fine.h=2048;r->levels.push_back(std::move(fine));Level coarse;coarse.w=1024;coarse.h=512;coarse.bits.reset(new uint32_t[1024*512]);r->levels.push_back(std::move(coarse));b.refs.push_back(std::move(r));
 auto& image=*b.refs[0];
 for(int i=0;i<2;++i){image.reloading=false;if(i==0)test_reload_start_failures=1;else test_reload_queue_failures=1;bool escaped=false;try{image.source_for(1);}catch(...){escaped=true;}
  yes(i?"queue admission failure stays in renderer and clears reloading":"thread startup failure stays in renderer and clears reloading",!escaped&&!image.reloading);}
 image.reloading=false;image.source_for(1);DWORD start=GetTickCount();while(GetTickCount()-start<5000){{std::lock_guard<std::recursive_mutex> g(boards_lock);if(!image.reloading)break;}Sleep(1);}
 yes("a refused reload can be retried through the actual worker",!image.reloading);
 // The successful worker is process-lifetime, just like the plugin; no static teardown race.
 fflush(stdout);ExitProcess(failed?1:0);
}
