// Real local files and child exit around the SAME recovery protocol and manifest serializer.
// POSIX adapter only: this does not establish Windows locking, NTFS or FlushFileBuffers semantics.
#include "refcore.h"
#include "mac_check.h"
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>

using refcore::Bytes;
// Deterministic test hash injection. Production library.cpp supplies BCrypt SHA-256.
static refcore::Digest test_hash(const Bytes& b) {
    uint64_t h=14695981039346656037ull;
    for(auto v:b){h^=v;h*=1099511628211ull;}
    refcore::Digest d{};for(unsigned i=0;i<32;++i)d[i]=uint8_t(h>>((i%8)*8));return d;
}
static Bytes read(const std::string& p) {
    std::ifstream f(p,std::ios::binary);if(!f)throw std::runtime_error("open read failed");
    return Bytes(std::istreambuf_iterator<char>(f),{});
}
static void publish(const std::string& p,const Bytes& b) {
    const auto tmp=p+".tmp";int fd=open(tmp.c_str(),O_CREAT|O_EXCL|O_WRONLY,0600);
    if(fd<0)throw std::runtime_error("create failed");
    size_t at=0;while(at<b.size()){
        auto n=write(fd,b.data()+at,b.size()-at);if(n<=0){close(fd);throw std::runtime_error("write failed");}at+=size_t(n);
    }
    const bool flushed=fsync(fd)==0;close(fd);
    if(!flushed || rename(tmp.c_str(),p.c_str()))throw std::runtime_error("publish failed");
}
static bool rejected(const Bytes& m,const Bytes& p){
    try{refcore::recovery_metadata_record(m,p,test_hash);return false;}catch(const std::exception&){return true;}
}
int main(){
    const char* scratch=std::getenv("REFBOARD_MAC_SCRATCH");if(!scratch)return 80;
    Bytes payload(2<<20,41);payload.back()=197;const Bytes record={7,8,9,10};
    auto metadata=refcore::recovery_metadata(payload,[&](const Bytes& empty){
        CHECK("R7 sealed record encoder receives no payload",empty.empty());return record;
    },test_hash);
    CHECK("R7 manifest reconstructs exact metadata record",refcore::recovery_metadata_record(metadata,payload,test_hash)==record);
    auto changed=payload;changed.back()^=1;
    CHECK("R7 payload mutation is rejected",rejected(metadata,changed));
    changed.pop_back();CHECK("R7 payload truncation is rejected",rejected(metadata,changed));
    auto broken=metadata;broken.resize(40);CHECK("R7 manifest truncation is rejected",rejected(broken,payload));
    broken=metadata;broken[0]^=1;CHECK("R7 wrong manifest magic is rejected",rejected(broken,payload));
    for(int fail=0;fail<2;++fail){
        const std::string file=std::string(scratch)+(fail?"/raw.refs":"/final.refs");
        fflush(stdout);const pid_t child=fork();
        if(child==0){
            refcore::RecoveryRequest r;r.id=L"0123456789abcdef0123456789abcdef";r.version=19;r.journal_revision=8;r.metadata_required=true;
            refcore::RecoveryMark job;refcore::RecoveryOps ops;
            ops.exists=[](const std::wstring&){return false;};
            ops.load_mark=[](refcore::RecoveryMark*){return false;};ops.store_mark=[](const refcore::RecoveryMark&){};
            ops.new_file=[&]{return std::wstring(file.begin(),file.end());};
            ops.write_payload=[&](const std::wstring&){publish(file,payload);return true;};
            ops.describe=[&](const std::wstring&){
                if(fail)throw std::runtime_error("injected metadata publish failure");
                publish(file+".rbc",refcore::recovery_metadata(read(file),[&](const Bytes&){return record;},test_hash));
            };
            const auto kept=refcore::keep_recovery(r,job,ops);
            _exit(kept==(fail?refcore::Kept::raw:refcore::Kept::durable)?0:7);
        }
        int status=0;const bool exited=child>0&&waitpid(child,&status,0)==child&&WIFEXITED(status)&&WEXITSTATUS(status)==0;
        CHECK("R7 child exits after protocol result",exited);
        const auto disk=read(file);
        CHECK("R7 final edit survives immediate child exit in local adapter",disk==payload&&disk.back()==197);
        if(!fail){auto m=read(file+".rbc");
            CHECK("R7 disk manifest binds exact final payload",refcore::recovery_metadata_record(m,disk,test_hash)==record);
            std::printf("MEASURE payload_file_bytes=%zu metadata_file_bytes=%zu\n",disk.size(),m.size());
        }else CHECK("R5 metadata failure leaves only explicit raw recovery",access((file+".rbc").c_str(),F_OK)!=0);
    }
    return DONE();
}
