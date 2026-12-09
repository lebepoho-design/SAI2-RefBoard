#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <vector>
#include <functional>

// All persistent user data. No operation in this module writes beside a project.
namespace library {
using Bytes = std::vector<uint8_t>;
struct Record {
    std::wstring id, path, identity, file, supersedes;
    uint64_t revision = 0, time = 0;
    Bytes refs;
    uint64_t payload_size = 0;
    std::vector<std::wstring> objects; // history listing is metadata-only; expand on selection
};
std::wstring root();
struct Location {
    std::wstring active, pending, previous, error;
    bool deferred = false;
};
struct PruneStats {
    size_t removed_commits = 0, removed_recoveries = 0, removed_objects = 0;
    uint64_t freed_bytes = 0;
};
Location location();
void schedule_move(const std::wstring& destination);  // applies when the next sole SAI2 instance starts
bool consume_deferred_move_notice(std::wstring* pending_target);
uint64_t previous_location_bytes();
uint64_t clean_previous_location();
PruneStats prune_history(const std::set<std::wstring>& active_ids = {}, bool dry_run = false,
                         const std::set<std::wstring>& only_ids = {}, bool clean_all_recoveries = false);
PruneStats delete_records(const std::vector<std::wstring>& record_files, const std::set<std::wstring>& active_ids = {});
extern thread_local std::function<bool()> cancelled;
void check_cancel();
std::wstring new_id();
std::wstring canonical(const std::wstring& path);
std::wstring identity(const std::wstring& path);
// Current entries (history=false) or every commit. contents=false skips rebuilding board bytes.
std::vector<Record> list(bool history = false, bool contents = true);
Bytes board_bytes(const Record&);
uint64_t storage_bytes();
Record resolve(const std::wstring& project);  // empty id: uncertain or unknown, never guess
enum class CommitMode { new_revision, reuse_identical };
Record commit(Record record, uint64_t expected,const std::function<bool()>& unchanged = {},
              CommitMode mode = CommitMode::new_revision);  // CAS, immutable history
Bytes capture(const std::function<bool(const std::wstring&)>& writer);
void consume(const Bytes& bytes,const std::function<void(const std::wstring&)>& reader);
std::wstring recovery_dir();
using Validator = std::function<void(const Bytes&)>;
void package(const Record&,const std::wstring& project,const std::wstring& destination,const std::function<bool()>& unchanged);
std::wstring import_package(const std::wstring& package,const std::wstring& new_directory,const Validator&);
void backup(const std::wstring& destination,const Validator&);
size_t restore(const std::wstring& backup,const Validator&);
std::wstring last_backup();
std::vector<Record> recovery_records();
std::vector<Record> recovery_index();  // filename and timestamp, without reading image data
Bytes recovery_bytes(const std::wstring& file);  // verifies the selected recovery payload
bool verify_recovery(const Record&,const std::wstring& refs_file);
void describe_recovery(const Record&,const std::wstring& refs_file);
Bytes read_legacy(const std::wstring& path);
bool blocked(const std::wstring& id);
std::vector<std::wstring> quarantine_files();
uint64_t package_limit();  // single package/backup file size limit (512 MiB)
std::wstring message(const std::exception&);  // user-visible text of a library failure (UTF-8 aware)
#ifdef REFBOARD_TEST
extern std::wstring test_root;
extern std::wstring test_location_home;
void test_restart_location();
extern int fail_point;  // 1 write, 2 flush, 3 rename/index commit
extern uint64_t test_package_limit;  // 0: the real package_limit(); smaller only to test the boundary
extern std::function<void()> test_package_before_open;
extern std::function<void(const std::wstring&)> test_directory_held;
Bytes test_bundle(uint32_t,const std::vector<std::pair<std::wstring,Bytes>>&);
Bytes test_reseal(Bytes);
Bytes test_encode(const Record&);  // a commit container exactly as the real encoder writes it
#endif
}
