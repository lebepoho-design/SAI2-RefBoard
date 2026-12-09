#define wmain prior_input_suite
#include "input_management_test.cpp"
#undef wmain
#include "refsfile.h"
#include "library.h"
#include <thread>
#include <fstream>
int wmain(int argc,wchar_t** argv){if(argc<2)return 80;std::wstring dir=argv[1];library::test_root=dir+L"\\lib";
 if(argc==3){_wfreopen((dir+L"\\input-child.stdout").c_str(),L"wb",stdout);setvbuf(stdout,nullptr,_IONBF,0);
  HWND w=CreateWindowW(L"STATIC",L"own hidden actual canvas close",WS_POPUP,0,0,300,200,nullptr,nullptr,nullptr,nullptr);install_input(w);
  auto d=std::make_shared<DocRefs>();d->doc_w=1600;d->doc_h=1000;d->loading=true;d->origin_observed=true;d->origin_untitled=true;auto b=std::make_unique<Board>(w,1,d);
  auto r=std::make_unique<RefImage>();r->id=next_ref_id();r->w=r->h=10;r->x=-401;r->name=L"real-close.png";r->encoded=std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{9,1,2,3});b->refs.push_back(std::move(r));++b->content_version;boards[w]=std::move(b);
  std::thread loader([d]{Sleep(1100);std::lock_guard<std::recursive_mutex> g(boards_lock);d->loading=false;});auto start=GetTickCount();DestroyWindow(w);auto elapsed=GetTickCount()-start;loader.join();
  printf("actual_WM_DESTROY_elapsed=%lu boards=%zu\n",elapsed,boards.size());check("actual canvas WM_DESTROY/NCDESTROY persists and releases board without waiting",elapsed<500&&boards.empty()&&!library::recovery_records().empty());fflush(stdout);ExitProcess(failures?1:0);
 }
 wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);auto cmd=L"\""+std::wstring(exe)+L"\" \""+dir+L"\" --close";STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
 if(CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)){WaitForSingleObject(pi.hProcess,15000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}
 std::ifstream log((dir+L"\\input-child.stdout").c_str(),std::ios::binary);std::string text(std::istreambuf_iterator<char>(log),{});fwrite(text.data(),1,text.size(),stdout);check("actual input closing child exited successfully",code==0);
 bool exact=false;for(auto& rec:library::recovery_records()){std::vector<std::unique_ptr<RefImage>> items;int w,h;decode_refs_snapshot(rec.refs,&items,&w,&h);exact=items.size()==1&&items[0]->x==-401&&(*items[0]->encoded)[0]==9;}
 check("independent process decodes the actual input lifecycle's durable snapshot",exact);return failures?1:0;
}
