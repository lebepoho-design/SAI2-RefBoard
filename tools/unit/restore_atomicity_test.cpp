#include "library.h"
#include <windows.h>
#include <fstream>
#include <cstdio>
static int errors=0;static void check(const char* s,bool ok){printf("%s %s\n",ok?"PASS":"FAIL",s);errors+=!ok;}
static library::Bytes read(const std::wstring& p){std::ifstream f(p.c_str(),std::ios::binary);return library::Bytes(std::istreambuf_iterator<char>(f),{});}
static void write(const std::wstring& p,const library::Bytes& b){std::ofstream f(p.c_str(),std::ios::binary);f.write(reinterpret_cast<const char*>(b.data()),b.size());}
int wmain(int argc,wchar_t** argv){if(argc!=2)return 80;std::wstring dir=argv[1];auto validate=[](const library::Bytes&){};
 for(int mode=0;mode<3;++mode){library::test_root=dir+L"\\lib"+std::to_wstring(mode);auto project=dir+L"\\p"+std::to_wstring(mode)+L".sai2";write(project,{1,2});
  library::Record r;r.path=library::canonical(project);r.identity=library::identity(project);r.refs={7,8,9};r=library::commit(r,0);auto original=read(r.file);auto backup=dir+L"\\b"+std::to_wstring(mode)+L".rbbackup";library::backup(backup,validate);
  HANDLE held=INVALID_HANDLE_VALUE;library::Bytes want=original;
  if(mode==0){held=CreateFileW(r.file.c_str(),GENERIC_WRITE,FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);check("real handle denies read while permitting delete sharing",held!=INVALID_HANDLE_VALUE);}
  if(mode==1){want[0]^=1;write(r.file,want);}
  if(mode==2){uint32_t version=999;memcpy(want.data()+8,&version,4);want=library::test_reseal(want);write(r.file,want);}
  library::fail_point=mode==2?0:5;bool refused=false;try{library::restore(backup,validate);}catch(const std::exception& e){printf("mode=%d error=%s\n",mode,e.what());refused=true;}
  library::fail_point=0;if(held!=INVALID_HANDLE_VALUE)CloseHandle(held);
  check("failed/unsupported restore preserves original commit bytes in place",refused&&read(r.file)==want);
  check("failure never prematurely blocks original document ID",!library::blocked(r.id));
  if(mode==0)check("transient refusal leaves original association fully usable",library::resolve(project).id==r.id);
  if(mode==1){library::restore(backup,validate);check("successful explicit restore can still preserve true damage",library::blocked(r.id)&&!library::quarantine_files().empty()&&!library::list(false,false).empty());}
 }
 return errors?1:0;
}
