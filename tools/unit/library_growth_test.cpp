#include <windows.h>
#include <cstdio>
#include "library.h"
static uint64_t bytes(const std::wstring& dir){uint64_t n=0;WIN32_FIND_DATAW f{};HANDLE h=FindFirstFileW((dir+L"\\*").c_str(),&f);if(h==INVALID_HANDLE_VALUE)return 0;
do{if(!wcscmp(f.cFileName,L".")||!wcscmp(f.cFileName,L".."))continue;auto p=dir+L"\\"+f.cFileName;if(f.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)n+=bytes(p);else n+=(uint64_t(f.nFileSizeHigh)<<32)|f.nFileSizeLow;}while(FindNextFileW(h,&f));FindClose(h);return n;}
int wmain(int argc,wchar_t** argv){if(argc!=2)return 80;library::test_root=argv[1];try{
library::Record r;r.refs.resize(2u<<20);for(size_t i=0;i<r.refs.size();++i)r.refs[i]=uint8_t(i%251);r=library::commit(r,0);auto first=bytes(library::root());r.refs.back()^=1;r=library::commit(r,1);auto growth=bytes(library::root())-first;
bool exact=library::list()[0].refs==r.refs;printf("%s real immutable chunk writer preserves exact payload\n",exact?"PASS":"FAIL");
bool small=growth<(128u<<10);printf("%s one small edit stores under 128 KiB, actual=%llu\n",small?"PASS":"FAIL",(unsigned long long)growth);
bool measured=library::storage_bytes()==bytes(library::root());printf("%s user-visible storage usage matches actual files\n",measured?"PASS":"FAIL");
return exact&&small&&measured?0:1;}catch(const std::exception& e){printf("FAIL %s\n",e.what());return 1;}}
