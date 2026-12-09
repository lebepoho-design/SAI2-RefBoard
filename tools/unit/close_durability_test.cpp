#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
#include <thread>
int wmain(int argc,wchar_t** argv){setvbuf(stdout,nullptr,_IONBF,0);if(argc<2)return 80;dir=argv[1];library::test_root=dir+L"\\lib";
 if(argc==3){_wfreopen((dir+L"\\close-child.stdout").c_str(),L"wb",stdout);setvbuf(stdout,nullptr,_IONBF,0);printf("child started\n");auto w=CreateWindowW(L"STATIC",L"own hidden close test",WS_POPUP,0,0,200,200,nullptr,nullptr,nullptr,nullptr);auto& b=open_board(L"",false);auto node=std::move(boards[HWND(1)]);boards.erase(HWND(1));node->hwnd=w;boards[w]=std::move(node);auto& closing=*boards[w];add(closing,-321);closing.doc->loading=true;
  auto doc=closing.doc;std::thread loader([doc]{Sleep(1100);std::lock_guard<std::recursive_mutex> g(boards_lock);doc->loading=false;});
  auto start=GetTickCount();std::wstring recovery;flush_refs(closing,&recovery);auto elapsed=GetTickCount()-start;printf("close_elapsed=%lu recovery=%ls\n",elapsed,recovery.c_str());loader.join();
  yes("UI close persists current edits without waiting for an active load",elapsed<500&&!recovery.empty()&&recovery!=L"-");
  boards.clear();DestroyWindow(w);fflush(stdout);ExitProcess(failed?1:0);
 }
 wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);auto command=L"\""+std::wstring(exe)+L"\" \""+dir+L"\" --close";STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
 if(CreateProcessW(nullptr,command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)){WaitForSingleObject(pi.hProcess,15000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}
 printf("child_exit=%lu\n",code);auto childlog=load(dir+L"\\close-child.stdout");fwrite(childlog.data(),1,childlog.size(),stdout);yes("closing child exits with its recovery on disk",code==0);
 bool exact=false;for(const auto& r:library::recovery_records()){std::vector<std::unique_ptr<RefImage>> items;int w,h;decode_refs_snapshot(r.refs,&items,&w,&h);if(items.size()==1&&items[0]->x==-321&&items[0]->encoded&&(*items[0]->encoded)[0]==9)exact=true;}
 yes("new process can recover exact unsaved image and placement after exit",exact);return failed?1:0;
}
