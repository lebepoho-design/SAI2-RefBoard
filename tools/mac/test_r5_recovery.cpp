// R5 R7: recovery copy protocol of the shared production core (refcore::keep_recovery, called by
// refsfile.cpp keep_recovery for every recovery copy and every close journal). FakeDisk is the
// I/O adapter: it records each full-payload write and each metadata write, and injects failures.
#include <map>
#include <stdexcept>
#include "mac_check.h"
#include "refcore.h"

struct FakeDisk {
    std::map<std::wstring, int> files;  // path -> 1 payload, 2 metadata
    int payload_writes = 0, metadata_writes = 0, next = 0;
    bool fail_payload = false;
    int fail_metadata = 0;  // this many metadata writes throw (disk full, publish failure)
    refcore::RecoveryMark doc_mark;
    bool has_doc = true;
    refcore::RecoveryOps ops() {
        refcore::RecoveryOps o;
        o.exists = [this](const std::wstring& p) { return files.count(p) != 0; };
        o.verify_payload = [this](const refcore::RecoveryMark& m) {return files.count(m.file) && files.at(m.file)==1;};
        o.verify = [this](const refcore::RecoveryMark& m) {return files.count(m.file) && files.count(m.file+L".rbc");};
        o.new_file = [this] { return L"recovery-" + std::to_wstring(++next) + L".refs"; };
        o.write_payload = [this](const std::wstring& p) {
            if (fail_payload) return false;
            ++payload_writes;
            files[p] = 1;
            return true;
        };
        o.describe = [this](const std::wstring& p) {
            if (fail_metadata > 0) { --fail_metadata; throw std::runtime_error("rename/index commit failed"); }
            ++metadata_writes;
            files[p + L".rbc"] = 2;
        };
        o.load_mark = [this](refcore::RecoveryMark* m) { if (!has_doc) return false; *m = doc_mark; return true; };
        o.store_mark = [this](const refcore::RecoveryMark& m) { doc_mark = m; };
        return o;
    }
};

static refcore::RecoveryRequest snapshot_request(uint64_t version) {
    refcore::RecoveryRequest r;
    r.id = L"0123456789abcdef0123456789abcdef"; r.version = version;
    return r;
}
static refcore::RecoveryRequest journal_request(uint64_t version, uint64_t revision) {
    refcore::RecoveryRequest r = snapshot_request(version);
    r.journal_revision = revision; r.path = L"C:\\art\\a.sai2"; r.identity = L"1:2:3"; r.metadata_required = true;
    return r;
}

static void characterization() {
    {
        FakeDisk d; refcore::RecoveryMark job;
        const auto k = refcore::keep_recovery(snapshot_request(3), job, d.ops());
        CHECK("char: background copy written once with metadata", k == refcore::Kept::durable && d.payload_writes == 1 && d.metadata_writes == 1 &&
                                                                  job.file == L"recovery-1.refs" && d.doc_mark.file == job.file);
        const auto again = refcore::keep_recovery(snapshot_request(3), job, d.ops());
        CHECK("char: the same job reuses its copy", again == refcore::Kept::durable && d.payload_writes == 1);
        refcore::RecoveryMark other;
        const auto same_version = refcore::keep_recovery(snapshot_request(3), other, d.ops());
        CHECK("char: another job of the same version reuses the document's copy", same_version == refcore::Kept::durable && d.payload_writes == 1 &&
                                                                                 other.file == job.file);
        refcore::RecoveryMark newer;
        refcore::keep_recovery(snapshot_request(4), newer, d.ops());
        CHECK("char: a newer version writes a new copy", d.payload_writes == 2 && newer.file != job.file);
    }
    {
        FakeDisk d; refcore::RecoveryMark job;
        d.fail_payload = true;
        CHECK("char: payload write failure keeps nothing", refcore::keep_recovery(snapshot_request(1), job, d.ops()) == refcore::Kept::none && job.file.empty());
    }
    {
        FakeDisk d; refcore::RecoveryMark job;
        const auto k = refcore::keep_recovery(journal_request(9, 5), job, d.ops());
        CHECK("char: close journal: one full payload write and one metadata write", k == refcore::Kept::durable && d.payload_writes == 1 && d.metadata_writes == 1);
    }
}

int main() {
    characterization();
    {
        FakeDisk d;refcore::RecoveryMark job;d.fail_metadata=1;
        CHECK("R5 required metadata failure is raw, never durable", refcore::keep_recovery(journal_request(9,5),job,d.ops())==refcore::Kept::raw && !job.described);
    }
    {
        FakeDisk d;refcore::RecoveryMark job;
        refcore::keep_recovery(snapshot_request(9),job,d.ops());
        const auto k=refcore::keep_recovery(journal_request(9,5),job,d.ops());
        CHECK("R5 snapshot cannot masquerade as journal on exists alone", k==refcore::Kept::durable && job.described && job.journal_revision==5 && job.path==journal_request(9,5).path && d.metadata_writes==2);
    }
    {
        FakeDisk d;refcore::RecoveryMark job;
        refcore::keep_recovery(journal_request(9,5),job,d.ops());
        d.files.erase(job.file+L".rbc");
        refcore::keep_recovery(journal_request(9,5),job,d.ops());
        CHECK("R5 missing metadata is not accepted as durable reuse", d.metadata_writes==2);
    }
    {
        refcore::Bytes payload(2<<20,73);size_t encoded_payload=0;
        auto metadata=refcore::recovery_metadata(payload,[&](const refcore::Bytes& bytes){
            encoded_payload=bytes.size();refcore::Bytes b(64,1);b.insert(b.end(),bytes.begin(),bytes.end());return b;
        },[](const refcore::Bytes& bytes){refcore::Digest d{};d[0]=uint8_t(bytes.size());return d;});
        std::printf("MEASURE metadata_bytes=%zu encoded_payload_bytes=%zu\n",metadata.size(),encoded_payload);
        CHECK("R7 metadata never embeds a second full payload", metadata.size()<16384 && encoded_payload==0);
    }
    {
        FakeDisk d;refcore::RecoveryMark job;d.fail_metadata=10;
        const auto request=journal_request(9,5);
        refcore::keep_recovery(request,job,d.ops());
        const auto again=refcore::keep_recovery(request,job,d.ops());
        CHECK("R5 verified raw reuse avoids duplicate payload but stays raw",again==refcore::Kept::raw && d.payload_writes==1 && !job.described);
        d.fail_metadata=0;
        CHECK("R5 verified raw becomes durable only after metadata publishes",refcore::keep_recovery(request,job,d.ops())==refcore::Kept::durable && d.payload_writes==1 && job.described);
    }
    {
        FakeDisk d;refcore::RecoveryMark job;d.fail_metadata=10;
        const auto request=journal_request(9,5);refcore::keep_recovery(request,job,d.ops());
        d.files[job.file]=7; // the raw file still exists, but no longer matches its snapshot
        CHECK("R5 corrupt raw payload cannot reuse existence alone",refcore::keep_recovery(request,job,d.ops())==refcore::Kept::raw && d.payload_writes==2);
    }
    return DONE();
}
