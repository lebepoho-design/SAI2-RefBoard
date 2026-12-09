// Review r1 item 6 (medium): a permanently damaged legacy .refs is held for manual recovery and reported
// once, not re-read and re-announced every pass; a resource (low memory) failure records its time and
// backs off with the PRODUCTION patience (10 s, real clock), and the user can explicitly retry.
// Real refsfile.cpp persistence loop; the fake decoder only reports "out of memory" for 0xED images.
#define wmain previous_refs_suite
#include "refs_test.cpp"
#undef wmain
#include "library.h"
extern int test_notice_count,test_file_reads;
int wmain(int argc,wchar_t** argv){
    if(argc!=2)return 80;setvbuf(stdout,nullptr,_IONBF,0);dir=argv[1];library::test_root=dir+L"\\library";
    try{
        // ---- permanently damaged legacy sidecar
        const auto a=fresh(L"damaged.sai2");const Bytes junk={'S','A','I','R','E','F','S',0,4,0,0,0};save(L"damaged.sai2.refs",junk);
        auto& b=open_board(a,false);test_notice_count=0;test_file_reads=0;
        for(int i=0;i<20;++i)test_sync();
        printf("damaged: reads=%d notices=%d\n",test_file_reads,test_notice_count);
        yes("damaged legacy: one notice for the same error, not one per pass",test_notice_count==1&&test_last_notice==NOTICE_WAITING);
        yes("damaged legacy: held for manual recovery, not re-read every pass",test_file_reads==1);
        yes("damaged legacy: bytes exact, never loaded or set aside, state visible",load(a+L".refs")==junk&&!b.loaded&&!b.doc->loading&&!b.doc->library_error.empty()&&count_damaged(a)==0);
        retry_refs_load(b);test_sync();
        yes("explicit user retry reads once more and reports once more",test_file_reads==2&&test_notice_count==2);
        for(int i=0;i<10;++i)test_sync();
        yes("after the explicit retry the hold is back",test_file_reads==2&&test_notice_count==2);
        {std::vector<std::unique_ptr<RefImage>> one;one.push_back(ref(1));DocRefs::StoredFile st;DeleteFileW((a+L".refs").c_str());test_write(a+L".refs",one,1600,1000,&st);}
        test_sync();yes("a replaced legacy file is read again and loads",b.loaded&&b.refs.size()==1);

        // ---- resource failure: production back-off on the real clock
        const auto c=fresh(L"lowmem.sai2");{std::vector<std::unique_ptr<RefImage>> one;one.push_back(ref(1));one[0]->encoded=std::make_shared<const Bytes>(Bytes{0xed,1});DocRefs::StoredFile st;test_write(c+L".refs",one,1600,1000,&st);}
        const auto image=load(c+L".refs");auto& m=open_board(c,false);memory_failures=100000;test_notice_count=0;test_file_reads=0;
        for(int i=0;i<6;++i)test_sync();
        yes("low memory: six real tries, then one notice",test_file_reads==6&&test_notice_count==1&&test_last_notice==NOTICE_WAITING);
        yes("low memory: time of the last attempt is recorded",m.doc->load_backoff.at!=0&&GetTickCount()-m.doc->load_backoff.at<5000);
        const DWORD t0=GetTickCount();int passes=0;while(GetTickCount()-t0<8000){test_sync();++passes;Sleep(100);}
        printf("low memory: %d passes in 8 s, reads=%d\n",passes,test_file_reads);
        yes("low memory: no re-read within the production patience",test_file_reads==6);
        Sleep(2500);test_sync();
        yes("low memory: retried once the 10 s production patience passed",test_file_reads==7&&test_notice_count==1&&!m.loaded);
        test_sync();yes("low memory: then backs off again",test_file_reads==7);
        // R8: real share denial, following six actual decoder low-memory failures.
        HANDLE held=CreateFileW((c+L".refs").c_str(),GENERIC_READ,0,nullptr,OPEN_EXISTING,0,nullptr);
        yes("R8 exclusive source handle obtained",held!=INVALID_HANDLE_VALUE);
        if(held==INVALID_HANDLE_VALUE)throw std::runtime_error("cannot lock synthetic source");
        Sleep(10100);test_sync();const DWORD io_at=m.doc->load_backoff.at;
        yes("R8 real sharing denial changes error state and notifies once",m.doc->load_backoff.error==refcore::LoadResult::retry&&test_notice_count==2&&!m.loaded);
        for(int i=0;i<6;++i){Sleep(500);test_sync();}
        yes("R8 polling does not repeat read attempt or notice inside ten seconds",m.doc->load_backoff.at==io_at&&test_notice_count==2);
        Sleep(7100);test_sync();
        yes("R8 next real I/O failure renews time without duplicate notification",m.doc->load_backoff.at!=io_at&&test_notice_count==2);
        CloseHandle(held);
        memory_failures=0;retry_refs_load(m);test_sync();
        yes("explicit retry after resources return loads the board",m.loaded&&m.refs.size()==1);
        yes("resource failure never touches or sets aside the file",load(c+L".refs")==image&&count_damaged(c)==0);
    }catch(const std::exception& e){printf("FAIL legacy notice fixture: %s\n",e.what());++failed;}
    boards.clear();printf(failed?"%d failed\n":"all passed\n",failed);return failed?1:0;
}
