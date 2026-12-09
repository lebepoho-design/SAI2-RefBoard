#include "library.h"
#include <windows.h>
#include <fstream>
#include <cstdio>
static bool exists(const std::wstring& p){return GetFileAttributesW(p.c_str())!=INVALID_FILE_ATTRIBUTES;}
int wmain(int argc,wchar_t** argv){if(argc!=2)return 80;std::wstring d=library::canonical(argv[1]);library::test_root=d+L"\\lib";
 auto parent=d+L"\\parent",moved=d+L"\\moved",outside=d+L"\\outside";CreateDirectoryW(parent.c_str(),nullptr);CreateDirectoryW(outside.c_str(),nullptr);
 auto blob=library::test_bundle(1,{{L"work.sai2",{1}},{L"board.refs",{2}}});auto pack=d+L"\\fixture.rbpack";{std::ofstream f(pack.c_str(),std::ios::binary);f.write(reinterpret_cast<char*>(blob.data()),blob.size());}
 bool attempted=false,renamed=false,junction=false;
 library::test_directory_held=[&](const std::wstring& p){if(p!=parent||attempted)return;attempted=true;renamed=MoveFileW(parent.c_str(),moved.c_str());if(!renamed)return;
  auto command=L"cmd.exe /d /c mklink /J \""+parent+L"\" \""+outside+L"\"";STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
  if(CreateProcessW(nullptr,command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)){WaitForSingleObject(pi.hProcess,10000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}junction=code==0;};
 bool imported=false;try{library::import_package(pack,parent+L"\\new",[](const library::Bytes&){});imported=true;}catch(const std::exception& e){printf("rejected: %s\n",e.what());}
 library::test_directory_held={};printf("attempted=%d renamed=%d junction=%d imported=%d escaped=%d\n",attempted,renamed,junction,imported,exists(outside+L"\\new\\work.sai2"));
 bool ok=attempted&&!renamed&&!exists(outside+L"\\new\\work.sai2");printf("%s held real directory cannot be replaced by a junction during import\n",ok?"PASS":"FAIL");return ok?0:1;
}
