#include "library.h"
#include <windows.h>
#include <cstdio>
#include <fstream>
static int errors=0;
static void check(const char* s,bool ok){printf("%s %s\n",ok?"PASS":"FAIL",s);errors+=!ok;}
static void putfile(const std::wstring& p,const std::string& s){std::ofstream f(p.c_str(),std::ios::binary);f<<s;}
static bool exists(const std::wstring& p){return GetFileAttributesW(p.c_str())!=INVALID_FILE_ATTRIBUTES;}
int wmain(int argc,wchar_t** argv){if(argc!=2)return 80;std::wstring dir=argv[1];library::test_root=dir+L"\\library";
    auto project=dir+L"\\project.sai2",replacement=dir+L"\\replacement.sai2",out=dir+L"\\race.rbpack";
    putfile(project,"saved-original");putfile(replacement,"different-project");library::Record r;r.path=library::canonical(project);r.identity=library::identity(project);r.refs={1,2,3};
    bool replaced=false;library::test_package_before_open=[&]{replaced=MoveFileExW(replacement.c_str(),project.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH);};
    bool refused=false;try{library::package(r,project,out,[]{return true;});}catch(const std::exception& e){printf("rejected: %s\n",e.what());refused=true;}
    check("actual replacement occurs after precheck before locked read",replaced);
    check("different handle identity refuses mixed package without output",refused&&!exists(out));
    library::test_package_before_open={};r.identity=library::identity(project);putfile(replacement,"third-version");bool blocked=false;
    auto valid=dir+L"\\valid.rbpack";library::package(r,project,valid,[&]{blocked=!MoveFileExW(replacement.c_str(),project.c_str(),MOVEFILE_REPLACE_EXISTING);return true;});
    check("same held project handle rejects actual rename throughout packaging",blocked&&exists(valid));
    auto target=library::import_package(valid,dir+L"\\imported",[](const library::Bytes& b){if(b!=library::Bytes({1,2,3}))throw std::runtime_error("board mismatch");});
    std::ifstream f(target.c_str(),std::ios::binary);std::string bytes((std::istreambuf_iterator<char>(f)),{});
    check("uncontended package contains exact held native bytes",bytes=="different-project");return errors?1:0;
}
