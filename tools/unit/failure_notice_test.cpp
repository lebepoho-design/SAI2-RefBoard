#define wmain previous_refs_suite
#include "refs_test.cpp"
#undef wmain
extern int test_notice_count;
int wmain(int argc,wchar_t** argv){if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\library";
auto p=fresh(L"failure.sai2");auto& b=open_board(p,false);add(b,-500);test_sync();test_notice_count=0;library::fail_point=3;
for(int i=0;i<3;++i)test_sync();yes("persistent storage failure gives one notice, not a modal storm",test_notice_count==1);
yes("same unsaved version reuses one durable recovery snapshot",library::recovery_records().size()==1&&b.saved_version!=b.content_version);
library::fail_point=0;test_sync();yes("storage recovery commits current edits",b.saved_version==b.content_version);
add(b,-600);library::fail_point=3;test_sync();test_sync();yes("new failure after success is visible exactly once",test_notice_count==2);library::fail_point=0;
return failed?1:0;}
