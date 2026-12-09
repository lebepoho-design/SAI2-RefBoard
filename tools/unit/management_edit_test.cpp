#define wmain prior_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "management.h"
int wmain(int argc,wchar_t** argv){if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\lib";auto p=fresh(L"live.sai2");auto& b=open_board(p,false);test_sync();add(b,-111);flush_refs(b);auto before=library::resolve(p);
 test_during_decode=[&]{add(b,-222);};bool refused=false;try{recover_board(b,before.refs);}catch(...){refused=true;}
 yes("actual recovery decode cannot replace edits made after the user's choice",refused&&b.refs.size()==2&&b.refs.back()->x==-222);
 yes("aborted recovery keeps original library history unchanged",library::resolve(p).refs==before.refs);return failed?1:0;
}
