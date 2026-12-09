#include "library.h"
#include <windows.h>
#include <psapi.h>
#include <cstdio>
#include <fstream>
static uint64_t private_bytes(){PROCESS_MEMORY_COUNTERS_EX p{};p.cb=sizeof p;if(!GetProcessMemoryInfo(GetCurrentProcess(),reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&p),sizeof p))throw std::runtime_error("memory query failed");return p.PrivateUsage;}
static int errors=0;static void check(const char* s,bool ok){printf("%s %s\n",ok?"PASS":"FAIL",s);errors+=!ok;}
int wmain(int argc,wchar_t** argv){if(argc<2)return 80;std::wstring dir=argv[1];const size_t N=32,S=4u<<20;
 if(argc==3){library::test_root=dir+L"\\restored";library::list();size_t calls=0;auto baseline=private_bytes(),peak=baseline;
  auto validate=[&](const library::Bytes& b){++calls;peak=std::max(peak,private_bytes());if(b.size()!=S||b.front()!=0||b.back()!=uint8_t((S-1)%251))throw std::runtime_error("payload mismatch");};
  try{auto count=library::restore(dir+L"\\shared.rbbackup",validate);printf("expanded_total=%llu private_peak_delta=%llu calls=%zu\n",(unsigned long long)(N*S),(unsigned long long)(peak-baseline),calls);
   check("real shared multi-MiB history restores every version",count==N&&calls==N&&library::list(true,false).size()==N);
   check("restore peak does not retain all materialized history",peak-baseline<(64u<<20));
   auto before=library::list(true,false).size();size_t invoked=0;bool rejected=false;try{library::restore(dir+L"\\shared.rbbackup",[&](const library::Bytes& b){validate(b);if(++invoked==N/2)throw std::runtime_error("validation resource failure");});}catch(...){rejected=true;}
   check("mid-validation failure publishes no partial restored entries",rejected&&library::list(true,false).size()==before);
  }catch(const std::exception& e){printf("FAIL restore: %s\n",e.what());++errors;}return errors?1:0;}
 library::test_root=dir+L"\\library";library::Record r;r.refs.resize(S);for(size_t i=0;i<S;++i)r.refs[i]=uint8_t(i%251);
 for(size_t i=0;i<N;++i)r=library::commit(r,i);library::backup(dir+L"\\shared.rbbackup",[](const library::Bytes& b){if(b.size()!=(4u<<20))throw std::runtime_error("wrong backup payload");});
 wchar_t exe[260];GetModuleFileNameW(nullptr,exe,260);auto command=L"\""+std::wstring(exe)+L"\" \""+dir+L"\" --child";STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};DWORD code=999;
 if(CreateProcessW(nullptr,command.data(),nullptr,nullptr,FALSE,0,nullptr,nullptr,&si,&pi)){WaitForSingleObject(pi.hProcess,120000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}printf("restore child exit=%lu\n",code);return code?1:0;
}
