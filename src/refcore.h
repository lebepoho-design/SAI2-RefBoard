#pragma once
// Portable core of the reference persistence: decisions and parsing with no Win32 dependency.
// The Windows product (refsfile.cpp, management.cpp, board.h) calls exactly this code; the Mac
// native tests (tools/mac) compile the same refcore.cpp. Platform I/O, locks and host access are
// passed in as callbacks, so the algorithms here are the production algorithms, not models.
// No std::min/std::max in this header: windows.h may define min/max macros before it is included.
#include <cstdint>
#include <array>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace refcore {
using Bytes = std::vector<uint8_t>;
using SharedBytes = std::shared_ptr<const Bytes>;

// ---------------------------------------------------------------- .refs table rows and records (R2)
constexpr uint64_t HEADER = 32;
struct Edits {  // everything non-destructive about a ref besides its place
    double rot = 0;
    int32_t crop[4] = {0, 0, 0, 0};
    uint32_t flags = 0, opacity = 255;
};
struct Entry {
    double x = 0, y = 0, scale = 0;
    Edits e;
    std::wstring name;
    SharedBytes bytes;
    uint64_t record = 0;
};
inline const uint8_t* entry_data(const Entry& e) { return e.bytes ? e.bytes->data() : nullptr; }
inline size_t entry_size(const Entry& e) { return e.bytes ? e.bytes->size() : 0; }
// Numbers the geometry can work with; anything else means the file is not what it claims.
bool sane(const Entry& e);
// The platform's view of one image record: { u32 name_len, utf16 name, u64 size, bytes }.
struct RecordSource {
    // Name and payload size of the record at `at`, and where its bytes start (inside the file).
    std::function<bool(uint64_t at, std::wstring* name, uint64_t* size, uint64_t* data_at)> header;
    std::function<bool(uint64_t pos, void* out, size_t n)> fill;
};
struct ParseBudget {
    uint64_t limit = 0;  // encoded bytes one file may bring into memory
    uint64_t total = 0;
    std::shared_ptr<void> reservation;  // retained by every encoding admitted by this parser
    std::function<bool(uint64_t)> admit;  // optional resource admission before an allocation
};
enum class Rows { ok, invalid, resource };
Rows read_record(uint64_t at, Entry& e, ParseBudget& budget, const RecordSource& source, uint64_t* next);
// Rows of one table (12-byte head + count rows) -> entries with their image bytes.
Rows read_rows(const Bytes& table, uint32_t row_size, uint32_t version, ParseBudget& budget, std::vector<Entry>* entries,
               const RecordSource& source);

// ---------------------------------------------------------------- load retry / notices (R8)
// Order matches refsfile.cpp's former enum Read (tests read it as int).
enum class LoadResult {
    missing,     // no sidecar: nothing to load
    ok,
    retry,       // could not be opened or read (in use, I/O error): try again, nothing written meanwhile
    low_memory,  // nothing wrong with the file as far as we know: try again
    damaged,     // not understood, completely or in part: must not be overwritten
};
constexpr int LOAD_FAST_TRIES = 6;
constexpr uint32_t LOAD_PATIENCE_MS = 10000;  // after LOAD_FAST_TRIES failures: one read per 10 s (tests too)
struct LoadBackoff {
    int tries = 0;      // failed reads in a row
    uint32_t at = 0;    // tick (ms, wrapping) when the last read ended
    bool notified = false;
    LoadResult error = LoadResult::missing;
};
bool load_due(const LoadBackoff& b, uint32_t now);
// A read ended with `r` (not ok/missing). True: announce NOTICE_WAITING now.
bool load_failed(LoadBackoff& b, LoadResult r, uint32_t now);
bool load_aborted(LoadBackoff& b, uint32_t now);  // the attempt ended by an exception before a result
void load_succeeded(LoadBackoff& b);
void load_retry_requested(LoadBackoff& b);        // the user asked to read again now

// ---------------------------------------------------------------- closing on the UI thread (R1 R3 R6)
struct CloseState {
    bool path_ok = false;       // closing path, canonical form and identity were obtained
    bool project = false;       // is_project_path(closing path)
    bool same_binding = false;  // the document is bound to that path and identity (or is no project)
    bool loaded = false;        // the complete board was loaded (and no load is running)
    bool unsaved = false;       // content_version != saved_version, or a snapshot is forced
    bool had_path = false;      // the document was already bound to a project path
    bool pending_recovery = false;
    uint64_t revision = 0;      // the committed generation N of the document's library ID
};
enum class CloseAction {
    nothing,               // nothing to write: the binding stays as it is
    journal,               // complete board: durable close journal, then committed in the background
    incremental_recovery,  // edits made before the complete board loaded: an independent recovery copy only
    unbound_recovery,      // the path/identity failed: the board is kept as an unbound recovery copy
    lost,                  // nothing is kept (the former behaviour after a path failure)
};
struct ClosePlan {
    CloseAction action = CloseAction::nothing;
    bool new_id = false;             // explicit host save-as: a new branch ID
    bool rebind_path = false;        // the document's library_path becomes the closing path
    bool resolve_supersede = false;  // the commit may supersede the binding the path had
    bool clear_supersedes = false;
    bool metadata_required = false;  // the recovery copy must carry its metadata to count as kept
    bool queue_commit = false;       // the persistence thread commits it as a final save
    uint64_t commit_expected = 0;    // generation the commit expects in the library
    uint64_t journal_revision = 0;   // generation written in the journal metadata (base + 1)
};
ClosePlan plan_ui_close(const CloseState& s);
// Capture must finish before any host/path/identity access. Identity failure keeps that capture.
ClosePlan prepare_ui_close(CloseState& s, const std::function<void()>& capture, const std::function<void()>& identify);
// Replaying a close journal found for a project that has no library binding yet.
struct JournalCandidate {
    uint64_t journal_revision = 0;     // generation the journal metadata names
    bool library_has_id = false;       // the journal's ID has commits in the library
    uint64_t library_revision = 0;     // its latest generation
    bool library_untitled = false;     // that latest commit is bound to no path (untitled document)
};
bool journal_replay_base(const JournalCandidate& c, uint64_t* base);

// ---------------------------------------------------------------- recovering a chosen board (R4)
struct DocVersion {
    bool live = false, previewing = false;
    uint64_t content = 0, saved = 0, epoch = 0;
};
struct RecoverSteps {
    bool has_selection = false;
    DocVersion selection;  // captured when the user selects, before reading the chosen payload
    std::function<DocVersion()> observe;                                  // under the board lock
    std::function<void()> decode;                                         // the chosen snapshot, completely
    std::function<bool(std::wstring* problem, uint64_t* own_epoch)> flush;                     // save the current board first
    std::function<void(bool current_saved, const std::function<bool()>& unchanged)> commit;
    std::function<void(const std::function<bool()>& unchanged)> apply;    // replace the live board
};
// Throws std::runtime_error when the document changed or the current board could not be kept.
void recover_transaction(const RecoverSteps& s);

// Shared persistence writer and recovery binding operations, mechanically extracted from
// refsfile.cpp:604-645 and management.cpp:97-118 (frozen baseline).
struct RecoveryTag {};
using OwnerToken = std::shared_ptr<const RecoveryTag>;
struct PendingRecovery { OwnerToken owner; bool cancel = false; };
struct PersistenceView {
    std::wstring &id, &path, &identity, &supersedes, &error;
    uint64_t &revision, &content, &saved, &final_version, &epoch;
    bool &blocked, &force_snapshot, &needs_supersede, &failure_notified;
    PendingRecovery* pending = nullptr;
};
struct CommitInfo { std::wstring id, identity, supersedes; uint64_t revision = 0; };
struct BindingAnchor { std::wstring id, path, identity, supersedes; uint64_t revision = 0, epoch = 0; };
BindingAnchor binding_anchor(const PersistenceView&);
bool binding_matches(const PersistenceView&, const BindingAnchor&);

// ---------------------------------------------------------------- cross-DocRefs load barrier (ProjectGate)
using DocKey = uint64_t;
using TicketId = uint64_t;
using LoadToken = uint64_t;

// Monotonic, never-reused in-process document key (always non-zero).
DocKey next_doc_key() noexcept;
// Case-insensitive canonical path key matching Windows canonical path comparison semantics.
std::wstring normalize_path_key(const std::wstring& canonical_path);

enum class LoadLeaseState { idle, settling, reading };
enum class FlushOutcome { saved, deferred, expired, failed_kept, failed_unkept };

struct JobTicket {
    TicketId ticket_id = 0;
    DocKey doc_key = 0;
    std::wstring path_key;
    std::wstring identity;
    std::wstring id;
    uint64_t version = 0;
    bool final_save = false;
    uint64_t final_version = 0;
    uint64_t seq = 0;
    bool active_writer = false;
    bool retired = false;
};

struct RecoveryIntent {
    uint64_t intent_id = 0;
    DocKey doc_key = 0;
    OwnerToken token;
    std::wstring path_key;
    uint64_t seq = 0;
};

struct LiveProducerView {
    DocKey doc_key = 0;
    std::wstring path_key;
    bool live = false;
    bool loaded = false;
    bool blocked = false;
    uint64_t content = 0;
    uint64_t saved = 0;
    bool force_snapshot = false;
    bool pending_rebind = false;
    const std::wstring* path_ptr = nullptr;
};
using LiveProducerVisitor = std::function<void(const LiveProducerView&)>;
using LiveProducerEnumerator = std::function<void(const LiveProducerVisitor&)>;
bool is_dirty_publish_capable_producer(const LiveProducerView& v) noexcept;

struct LoadLeaseView {
    LoadLeaseState state = LoadLeaseState::idle;
    LoadToken token = 0;
    DocKey doc_key = 0;
    uint64_t cutoff_seq = 0;
    uint64_t seal_seq = 0;
    bool invalidated = false;
};

// In-process project coordination gate. Holds NO internal physical mutex: all state operations
// MUST be called while the caller holds the shared state lock S (boards_lock on Windows).
class ProjectGate {
    struct ActiveWriterEntry {
        uint64_t writer_id = 0;
        DocKey doc_key = 0;
        std::wstring path_key;
        TicketId ticket_id = 0;
    };
    struct LeaseEntry {
        LoadLeaseState state = LoadLeaseState::idle;
        LoadToken token = 0;
        DocKey doc_key = 0;
        OwnerToken authority;
        uint64_t cutoff_seq = 0;
        uint64_t seal_seq = 0;
        bool invalidated = false;
    };

    std::function<std::wstring(const std::wstring&)> normalizer_;
    uint64_t event_seq_ = 0;
    TicketId next_ticket_id_ = 0;
    uint64_t next_writer_id_ = 0;
    uint64_t next_intent_id_ = 0;
    LoadToken next_load_token_ = 0;
    std::map<std::wstring, uint64_t> path_seq_;
    std::map<TicketId, JobTicket> tickets_;
    std::map<uint64_t, ActiveWriterEntry> active_writers_;
    std::map<uint64_t, RecoveryIntent> intents_;
    std::map<std::wstring, LeaseEntry> leases_;

    void invalidate_active_lease_locked(const std::wstring& key, DocKey foreign_doc_key, const OwnerToken& foreign_token, bool check_owner);
    bool barrier_clear_for_key(const std::wstring& key, DocKey doc_key, const OwnerToken& authority, bool own_cancelled,
                               const LiveProducerEnumerator& enumerate) const;

public:
    explicit ProjectGate(std::function<std::wstring(const std::wstring&)> normalizer = {});
    std::wstring normalize(const std::wstring& path) const;
    uint64_t event_seq() const noexcept { return event_seq_; }
    uint64_t path_event_seq(const std::wstring& path) const;

    // JobTicket registry (returns 0 if path normalizes to empty).
    TicketId register_ticket(DocKey doc_key, const std::wstring& path, const std::wstring& identity, const std::wstring& id,
                             uint64_t version, bool final_save, uint64_t final_version = 0, uint64_t* seq_out = nullptr);
    bool retire_ticket(TicketId ticket_id) noexcept;
    bool is_ticket_active(TicketId ticket_id) const noexcept;
    const JobTicket* find_ticket(TicketId ticket_id) const noexcept;
    size_t active_ticket_count() const noexcept { return tickets_.size(); }
    size_t active_tickets_for_path(const std::wstring& path) const;

    // ActiveWriter admission (returns 0 if path currently has an active Reading lease).
    uint64_t try_begin_writer(DocKey doc_key, const std::wstring& path, TicketId ticket_id = 0);
    void end_writer(uint64_t writer_id) noexcept;
    size_t active_writers_for_path(const std::wstring& path) const;

    // RecoveryIntent registry (held from reservation until final apply/cancel).
    uint64_t register_recovery_intent(DocKey doc_key, const OwnerToken& token, const std::wstring& path = {});
    void update_recovery_intent_path(uint64_t intent_id, const std::wstring& path);
    void release_recovery_intent(uint64_t intent_id) noexcept;
    std::wstring recovery_intent_path_key(uint64_t intent_id) const;
    size_t active_recovery_intents_for_path(const std::wstring& path) const;
    bool has_foreign_recovery_intent(const std::wstring& path, DocKey doc_key, const OwnerToken& authority = {},
                                     bool own_cancelled = false) const;

    // Live dirty publish-capable producer check (foreign documents on the same normalized path).
    bool has_foreign_dirty_producer(const std::wstring& path, DocKey loading_doc_key, const LiveProducerEnumerator& enumerate) const;

    // Invalidatable logical LoadLease (Idle -> Settling -> Reading -> Idle).
    LoadLeaseState lease_state(const std::wstring& path) const;
    LoadLeaseView lease_view(const std::wstring& path) const;
    bool is_reading(const std::wstring& path) const;
    LoadToken reserve_load(const std::wstring& path, DocKey doc_key, const OwnerToken& authority = {}, uint64_t* cutoff_seq_out = nullptr);
    bool seal_load(const std::wstring& path, LoadToken token, DocKey doc_key, const OwnerToken& authority, bool own_cancelled,
                   const LiveProducerEnumerator& enumerate);
    bool seal_load_key(const std::wstring& normalized_key, LoadToken token, DocKey doc_key, const OwnerToken& authority,
                       bool own_cancelled, const LiveProducerEnumerator& enumerate);
    bool can_finalize_load(const std::wstring& path, LoadToken token, DocKey doc_key, const OwnerToken& authority, bool own_cancelled,
                           const LiveProducerEnumerator& enumerate) const;
    bool can_finalize_load_key(const std::wstring& normalized_key, LoadToken token, DocKey doc_key, const OwnerToken& authority,
                               bool own_cancelled, const LiveProducerEnumerator& enumerate) const;
    bool release_load(LoadToken token) noexcept;
    bool release_load(const std::wstring&, LoadToken token) noexcept { return release_load(token); }

    void reset() noexcept;
};

// RAII guard for an admitted writer spanning file publication and S-locked live settlement.
// Never retires the JobTicket on destruction or exception.
class ActiveWriter {
    ProjectGate* gate_ = nullptr;
    uint64_t writer_id_ = 0;
    std::function<void(const std::function<void()>&)> locked_;

public:
    ActiveWriter() = default;
    ActiveWriter(ProjectGate* gate, uint64_t writer_id, std::function<void(const std::function<void()>&)> locked);
    ~ActiveWriter();
    ActiveWriter(const ActiveWriter&) = delete;
    ActiveWriter& operator=(const ActiveWriter&) = delete;
    ActiveWriter(ActiveWriter&& other) noexcept;
    ActiveWriter& operator=(ActiveWriter&& other) noexcept;
    explicit operator bool() const noexcept { return gate_ != nullptr && writer_id_ != 0; }
    uint64_t id() const noexcept { return writer_id_; }
    void release_locked() noexcept;  // caller already holds S
    void release() noexcept;         // acquires S via locked_
};

class RecoveryOwner {
    PersistenceView doc_;
    OwnerToken token_;
    BindingAnchor anchor_;
    CommitInfo committed_;
    std::wstring committed_path_;
    std::function<void(const std::function<void()>&)> locked_;
    std::function<bool()> live_;
    ProjectGate* gate_ = nullptr;
    DocKey doc_key_ = 0;
    uint64_t intent_id_ = 0;
    bool published_ = false;
    bool has_committed_path_ = false;
    bool settle_on_cancel_ = true;
    bool done_ = false;
    bool binding_lost_ = false;
    bool owns() const;

public:
    RecoveryOwner(PersistenceView, const std::function<void(const std::function<void()>&)>&, std::function<bool()>,
                  ProjectGate* gate = nullptr, DocKey doc_key = 0, std::wstring initial_path = {});
    ~RecoveryOwner();
    RecoveryOwner(const RecoveryOwner&) = delete;
    RecoveryOwner& operator=(const RecoveryOwner&) = delete;
    OwnerToken token() const { return token_; }
    uint64_t intent_id() const noexcept { return intent_id_; }
    void set_target_path(const std::wstring& path);
    void begin_commit(const std::wstring& target_path = {});
    void published(CommitInfo&& c, std::wstring committed_path = {}, bool settle_on_cancel = true) noexcept;
    void apply(const std::function<bool()>& unchanged, const std::function<void()>& payload);
    void cancel() noexcept;
    void lose_binding();
};
bool recovery_pending(const PersistenceView&, const OwnerToken& authority = {});
void request_recovery_cancel(PersistenceView);
struct WriterJobView { const std::wstring& id; uint64_t& expected; uint64_t version; };
enum class WriteResult { saved, obsolete_kept, failed, deferred };
struct WriterGate {
    ProjectGate* gate = nullptr;
    DocKey doc_key = 0;
    std::wstring path_key;
    TicketId ticket_id = 0;
};
struct WriterOps {
    std::function<void(const std::function<void()>&)> locked;
    std::function<bool()> keep_obsolete;
    std::function<void()> prepare;
    std::function<CommitInfo(const std::function<bool()>&)> commit;
    std::function<void()> saved_platform;
    std::function<void(const std::exception&)> failed_platform;
};
WriteResult normal_write(PersistenceView*, WriterJobView, bool final_save, const WriterOps&,
                         const OwnerToken& authority = {}, const WriterGate& gate = {});

// Iteration and retirement decision extracted from refsfile.cpp baseline:749-753.
// The platform owns the list/locks; no queued job is copied by this protocol.
template<class Jobs, class Matches, class Run, class Keep, class Blocked, class OnRetire>
void settle_write_queue(Jobs& jobs, bool loading, Matches matches, Run run, Keep keep, Blocked blocked, OnRetire on_retire) {
    for (auto it = jobs.begin(); it != jobs.end();) {
        if (!matches(*it)) { ++it; continue; }
        const auto result = run(*it);
        if (result == WriteResult::saved || result == WriteResult::obsolete_kept) {
            on_retire(*it);
            it = jobs.erase(it);
        } else if (result == WriteResult::deferred) {
            ++it;
        } else {
            const bool kept = keep(*it);
            if (kept && (loading || blocked(*it))) {
                on_retire(*it);
                it = jobs.erase(it);
            } else {
                ++it;
            }
        }
    }
}
template<class Jobs, class Matches, class Run, class Keep, class Blocked>
void settle_write_queue(Jobs& jobs, bool loading, Matches matches, Run run, Keep keep, Blocked blocked) {
    settle_write_queue(jobs, loading, std::move(matches), std::move(run), std::move(keep), std::move(blocked),
                       [](const typename Jobs::value_type&) {});
}

// Exact parked-list lifecycle formerly in work_queue: retry_run (R), splice under S (QueueLock), RAII return.
// Parameterized over lock types to support std::mutex and std::recursive_mutex with strict R -> S lock order.
template<class Jobs, class RunLock, class QueueLock, class Matches, class Run, class Keep, class Blocked, class OnRetire>
void settle_queue_pass(Jobs& shared, RunLock& run_lock, QueueLock& queue_lock, bool loading,
                       Matches matches, Run run, Keep keep, Blocked blocked, OnRetire on_retire) {
    std::lock_guard<RunLock> serial(run_lock);
    Jobs parked;
    {
        std::lock_guard<QueueLock> q(queue_lock);
        parked.splice(parked.end(), shared);
    }
    struct Return {
        Jobs& shared;
        Jobs& parked;
        QueueLock& mutex;
        ~Return() {
            std::lock_guard<QueueLock> q(mutex);
            shared.splice(shared.begin(), parked);
        }
    } returning{shared, parked, queue_lock};
    settle_write_queue(parked, loading, std::move(matches), std::move(run), std::move(keep), std::move(blocked),
                       std::move(on_retire));
}
template<class Jobs, class RunLock, class QueueLock, class Matches, class Run, class Keep, class Blocked>
void settle_queue_pass(Jobs& shared, RunLock& run_lock, QueueLock& queue_lock, bool loading,
                       Matches matches, Run run, Keep keep, Blocked blocked) {
    settle_queue_pass(shared, run_lock, queue_lock, loading, std::move(matches), std::move(run), std::move(keep),
                      std::move(blocked), [](const typename Jobs::value_type&) {});
}

// Load state/data views shared by legacy load_current and barrier-protected load_with_barrier.
struct RecordBindingView {
    const std::wstring &id, &path, &identity, &supersedes;
    const uint64_t& revision;
};
struct LoadStateView {
    PersistenceView persistence;
    bool &loading, &loaded, &held, &origin_observed, &origin_untitled;
    LoadBackoff& backoff;
};
struct LoadDataView {
    RecordBindingView record, target;
    LoadResult& result;
    bool& migrated;
    std::wstring &error, &recovery_hint;
};
struct LoadSteps {
    std::function<void()> settle;
    std::function<void(const std::function<void()>&)> locked;
    std::function<void(bool first_save)> read;
    std::function<void()> find_recovery;
    std::function<bool()> live;
    std::function<uint32_t()> now;
    std::function<void()> damaged, notify_waiting;
    std::function<std::wstring()> new_id;
    std::function<void()> bind_missing;
    std::function<size_t()> install_items;
    std::function<void(size_t)> fit;
    std::function<void()> saved_platform;
    std::function<void(uint32_t)> migrated_platform;
    std::function<void()> notify_recovery, changed, post_init;
};
enum class LoadCompletion { ready, expired, cancelled, no_view, read_failed, edited, deferred };
LoadCompletion load_current(LoadStateView, LoadDataView, bool project, const LoadSteps&, const OwnerToken& authority = {});

struct LoadTarget {
    ProjectGate* gate = nullptr;
    DocKey doc_key = 0;
    std::wstring canonical_path;
    bool project = false;
    OwnerToken authority;
    bool has_expected_epoch = false;
    uint64_t expected_epoch = 0;
};
struct BarrierLoadSteps {
    std::function<void(const std::function<void()>&)> locked;              // acquires S
    std::function<void(uint64_t cutoff_seq)> settle;                       // outside S: finite-cut settle (seq <= cutoff_seq)
    LiveProducerEnumerator for_each_live_producer;                         // inside S: enumerates live DocRefs views
    std::function<void(bool first_save)> read;                             // outside S: storage read/decode
    std::function<void()> find_recovery;                                   // outside S: recovery scan
    std::function<bool()> verify_identity;                                 // outside S (optional): false => identity mismatch
    std::function<bool(bool first_save, LoadResult result)> prepare_apply; // outside S (optional): precompute IO/bindings/layout/allocs
    std::function<bool()> live;                                            // inside S: document still has a live view
    std::function<uint32_t()> now;                                         // tick clock (ms)
    std::function<std::wstring()> new_id;                                  // outside S: called only if first_save && unbound && id empty
    std::function<void()> install_damaged_locked;                          // inside S (no-throw): install prepared held-file metadata
    std::function<void()> install_missing_binding_locked;                  // inside S (no-throw): install prepared missing-binding state
    std::function<size_t()> install_prepared_locked;                       // inside S (no-throw): install prepared items & metadata
    std::function<void()> damaged;                                         // outside S: post-damaged hook
    std::function<void()> notify_waiting;                                  // outside S: NOTICE_WAITING
    std::function<void()> saved_platform;                                  // outside S: optional post-ready hook
    std::function<void(uint32_t)> migrated_platform;                       // outside S: post-ready migrated hook
    std::function<void()> notify_recovery;                                 // outside S: NOTICE_RECOVERY
    std::function<void()> changed;                                         // outside S: repaint / view invalidation
    std::function<void()> post_init;                                       // outside S: WM_RB_INIT
};
LoadCompletion load_with_barrier(const LoadTarget& target, LoadStateView state, LoadDataView data, const BarrierLoadSteps& ops);

// Same canonical path predicate formerly supplied directly by work_queue's lambda.
struct QueueTarget { bool by_path; const std::wstring& canonical; const void* loading_doc; };
bool queue_targets(const QueueTarget&, const std::wstring& job_path, const void* job_doc,
                   const std::function<bool(const std::wstring&, const std::wstring&)>& path_equal);
// Metadata portion of baseline snapshot(): caller still performs bind_live and capture_items.
struct WriteCapture { std::wstring id, path, identity, supersedes; uint64_t version = 0, expected = 0; bool resolve_supersede = false; };
WriteCapture capture_writer(PersistenceView, const std::function<std::wstring(const std::wstring&)>& identity);

// ---------------------------------------------------------------- recovery copies (R5 R7)
struct RecoveryMark {
    std::wstring file, id;
    uint64_t version = UINT64_MAX;
    bool described = false;          // the metadata file was written and published
    uint64_t journal_revision = 0;
    std::wstring path, identity;
};
struct RecoveryRequest {
    std::wstring id;
    uint64_t version = 0;
    uint64_t journal_revision = 0;
    std::wstring path, identity;
    bool metadata_required = false;  // a close journal: replay needs identity and generation
};
struct RecoveryOps {
    std::function<bool(const std::wstring&)> exists;
    std::function<bool(const RecoveryMark&)> verify_payload; // raw reuse needs exact snapshot bytes, not just existence
    std::function<bool(const RecoveryMark&)> verify;         // validate payload + metadata, never exists alone
    std::function<std::wstring()> new_file;                  // a fresh payload path
    std::function<bool(const std::wstring&)> write_payload;  // the whole board, flushed
    std::function<void(const std::wstring&)> describe;       // metadata beside it; throws on failure
    std::function<bool(RecoveryMark*)> load_mark;            // the document's last copy (false: none usable)
    std::function<void(const RecoveryMark&)> store_mark;
};
using Digest = std::array<uint8_t,32>;
using Hasher = std::function<Digest(const Bytes&)>;
// Shared recovery metadata protocol. The record encoder and SHA provider are platform adapters.
Bytes recovery_metadata(const Bytes& payload, const std::function<Bytes(const Bytes&)>& encode, const Hasher& hash);
bool compact_recovery_metadata(const Bytes& metadata);
Bytes recovery_metadata_record(const Bytes& metadata, const Bytes& payload, const Hasher& hash);
enum class Kept { none, raw, durable };
Kept keep_recovery(const RecoveryRequest& r, RecoveryMark& job, const RecoveryOps& ops);
}  // namespace refcore
