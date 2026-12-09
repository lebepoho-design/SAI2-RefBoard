#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
int wmain(int argc,wchar_t** argv){if(argc<2)return 80;dir=argv[1];library::test_root=dir+L"\\lib";
 if(argc==3){auto a=fresh(L"original.sai2");auto& b=open_board(a,false);test_sync();add(b,-777);if(!flush_refs(b))return 2;host_path=fresh(L"saveas.sai2");
  auto w=CreateWindowW(L"STATIC",L"own hidden save-as close",WS_POPUP,0,0,200,200,nullptr,nullptr,nullptr,nullptr);auto node=std::move(boards[HWND(1)]);boards.clear();node->hwnd=w;boards[w]=std::move(node);std::wstring where;flush_refs(*boards[w],&where);boards.clear();DestroyWindow(w);ExitProcess(0);}
 wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);auto cmd=L"\""+std::wstring(exe)+L"\" \""+dir+L"\" --saveas";STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
 if(CreateProcessW(nullptr,cmd.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)){WaitForSingleObject(pi.hProcess,15000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}
 yes("actual save-as closing child exits",code==0);for(const auto& r:library::recovery_records())printf("journal id=%ls rev=%llu path=%ls identity=%ls bytes=%zu\n",r.id.c_str(),r.revision,r.path.c_str(),r.identity.c_str(),r.refs.size());auto a=library::resolve(dir+L"\\original.sai2");auto& b=open_board(dir+L"\\saveas.sai2",false);test_sync();test_sync();
 printf("reopen loaded=%d count=%zu id=%ls rev=%llu error=%ls\n",b.loaded,b.refs.size(),b.doc->library_id.c_str(),b.doc->library_revision,b.doc->library_error.c_str());yes("new process automatically resumes references after save-as then immediate close",b.loaded&&b.refs.size()==1&&b.refs[0]->x==-777);
 yes("save-as close creates an independent association and keeps original",!b.doc->library_id.empty()&&a.id!=b.doc->library_id&&a.refs.size()>0);return failed?1:0;
}
