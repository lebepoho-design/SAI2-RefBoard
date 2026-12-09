// Comprehensive cross-DocRefs load barrier & boundary TDD suite (Mac native).
// Exercises the exact production shared refcore protocol (ProjectGate, JobTicket,
// ActiveWriter, RecoveryOwner/RecoveryIntent, load_with_barrier, normal_write,
// settle_queue_pass, load_due/load_failed/load_aborted, keep_recovery, plan_ui_close,
// recover_transaction) against a real file-backed CAS storage adapter in REFBOARD_MAC_SCRATCH.
#include "mac_check.h"
#include "refcore.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
#include <sys/stat.h>

using namespace refcore;
namespace fs = std::filesystem;

namespace {

std::string narrow(const std::wstring& s) {
    return std::string(s.begin(), s.end());
}

std::wstring wide(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

struct FileRecord {
    std::wstring id;
    std::wstring path;
    std::wstring identity;
    std::wstring supersedes;
    uint64_t revision = 0;
    std::string payload;
};

// Platform storage adapter ONLY: real files, POSIX dev:ino identity, one-shot fault injection,
// and revision CAS. Zero barrier/queue/owner/live-settlement logic lives here.
struct FileStorage {
    fs::path root;
    bool fail_next = false;
    std::mutex mutex;

    std::wstring canonical(const std::wstring& p) const {
        return fs::canonical(fs::path(p)).wstring();
    }

    std::wstring identity(const std::wstring& p) const {
        struct stat st {};
        if (::stat(fs::path(p).c_str(), &st) != 0) {
            throw std::runtime_error("fixture identity unavailable");
        }
        return std::to_wstring(st.st_dev) + L":" + std::to_wstring(st.st_ino);
    }

    FileRecord read_id(const std::wstring& id) const {
        std::ifstream in(root / (narrow(id) + ".record"));
        FileRecord r;
        if (!in) return r;
        std::string i, p, e, s;
        in >> r.revision >> std::quoted(i) >> std::quoted(p) >> std::quoted(e) >> std::quoted(s) >> std::quoted(r.payload);
        if (!in) throw std::runtime_error("fixture record invalid");
        r.id = wide(i);
        r.path = wide(p);
        r.identity = wide(e);
        r.supersedes = wide(s);
        return r;
    }

    FileRecord resolve(const std::wstring& path) const {
        const auto p = canonical(path);
        const auto e = identity(p);
        const auto p_key = normalize_path_key(p);
        for (const auto& item : fs::directory_iterator(root)) {
            if (item.path().extension() == ".record") {
                auto r = read_id(wide(item.path().stem().string()));
                if (normalize_path_key(r.path) == p_key && r.identity == e) {
                    return r;
                }
            }
        }
        return {};
    }

    CommitInfo commit(const WriteCapture& j, const std::string& payload, const std::function<bool()>& valid) {
        std::lock_guard<std::mutex> g(mutex);
        if (fail_next) {
            fail_next = false;
            throw std::runtime_error("injected storage I/O failure before publication");
        }
        const auto old = read_id(j.id);
        if (old.revision != j.expected) {
            throw std::runtime_error("revision conflict: file storage CAS");
        }
        if (canonical(j.path) != j.path || identity(j.path) != j.identity || !valid()) {
            throw std::runtime_error("fixture identity/document changed");
        }
        const auto next = old.revision + 1;
        const auto temp = root / (narrow(j.id) + ".temporary");
        {
            std::ofstream out(temp);
            out << next << '\n'
                << std::quoted(narrow(j.id)) << ' '
                << std::quoted(narrow(j.path)) << ' '
                << std::quoted(narrow(j.identity)) << ' '
                << std::quoted(narrow(j.supersedes)) << ' '
                << std::quoted(payload) << '\n';
            out.close();
            if (!out) throw std::runtime_error("fixture write failure");
        }
        fs::rename(temp, root / (narrow(j.id) + ".record"));
        return {j.id, j.identity, j.supersedes, next};
    }

    CommitInfo external_commit(const std::wstring& id, const std::wstring& path, const std::string& payload) {
        std::lock_guard<std::mutex> g(mutex);
        const auto old = read_id(id);
        const auto p = canonical(path);
        const auto e = identity(p);
        const auto next = old.revision + 1;
        const auto temp = root / (narrow(id) + ".ext.tmp");
        {
            std::ofstream out(temp);
            out << next << '\n'
                << std::quoted(narrow(id)) << ' '
                << std::quoted(narrow(p)) << ' '
                << std::quoted(narrow(e)) << ' '
                << std::quoted(narrow(old.supersedes)) << ' '
                << std::quoted(payload) << '\n';
            out.close();
            if (!out) throw std::runtime_error("external write failure");
        }
        fs::rename(temp, root / (narrow(id) + ".record"));
        return {id, e, old.supersedes, next};
    }
};

struct Doc {
    DocKey doc_key = next_doc_key();
    std::wstring id;
    std::wstring path;
    std::wstring identity;
    std::wstring supersedes;
    std::wstring error;
    uint64_t revision = 0;
    uint64_t content = 0;
    uint64_t saved = 0;
    uint64_t final_version = 0;
    uint64_t epoch = 0;
    bool blocked = false;
    bool force = false;
    bool needs = false;
    bool notified = false;
    bool live = true;
    int views = 1;
    bool loading = false;
    bool loaded = false;
    bool held = false;
    bool observed = true;
    bool untitled = false;
    bool pending_rebind = false;
    std::wstring pending_rebind_path;
    PendingRecovery pending;
    LoadBackoff backoff;
    RecoveryMark recovery_mark;
    std::string payload;

    bool is_live() const noexcept { return live && views > 0; }

    PersistenceView view() {
        return {id, path, identity, supersedes, error, revision, content, saved, final_version, epoch,
                blocked, force, needs, notified, &pending};
    }

    DocVersion version() const {
        return {is_live(), false, content, saved, epoch};
    }
};

struct Job {
    std::shared_ptr<Doc> doc;
    WriteCapture capture;
    TicketId ticket_id = 0;
    uint64_t ticket_seq = 0;
    OwnerToken authority;
    bool final_save = true;
    bool journal = false;
    uint64_t journal_revision = 0;
    RecoveryMark kept;
    std::string immutable_payload;
    std::string encoded;
};

struct World {
    FileStorage storage;
    std::recursive_mutex state;  // S (mirrors boards_lock)
    std::mutex writer;           // W (mirrors write_lock)
    std::mutex queue_serial;     // R (mirrors retry_run)
    ProjectGate gate;            // protected by S
    std::list<Job> queue;        // protected by S (mirrors retries)
    std::vector<std::shared_ptr<Doc>> docs;

    uint32_t clock_ms = 1000;
    int reads = 0;
    int writer_runs = 0;
    int waiting_notices = 0;
    int damaged_notices = 0;
    int recovery_notices = 0;
    int changed_calls = 0;
    int post_init_calls = 0;
    WriteResult last_queue_result = WriteResult::failed;
    int recovery_seq = 0;

    // Deterministic interleaving hooks
    std::function<void(uint64_t)> after_settle_hook;
    std::function<void()> before_settle_hook;
    std::function<void()> during_read_hook;
    std::function<void()> during_prepare_apply_hook;
    std::function<bool()> verify_identity_hook;
    std::function<void(Job&)> during_writer_prepare_hook;
    std::function<void(Job&)> during_writer_commit_hook;
    std::function<bool(Job&)> keep_hook;
    std::function<void(FileRecord&, FileRecord&, LoadResult&)> override_read_hook;

    explicit World(const fs::path& dir) {
        fs::create_directories(dir);
        storage.root = dir;
    }

    void lock(const std::function<void()>& fn) {
        std::lock_guard<std::recursive_mutex> g(state);
        fn();
    }

    std::wstring create_project(const std::string& filename) {
        const auto p = storage.root / filename;
        std::ofstream out(p);
        out << "synthetic project " << filename << '\n';
        out.close();
        return storage.canonical(p.wstring());
    }

    std::shared_ptr<Doc> add_doc(const std::wstring& id = {}, const std::wstring& path = {}, bool loaded = false) {
        auto d = std::make_shared<Doc>();
        d->id = id;
        d->path = path;
        if (!path.empty()) d->identity = storage.identity(path);
        d->loaded = loaded;
        lock([&] { docs.push_back(d); });
        return d;
    }

    void enumerate_live_producers_locked(const LiveProducerVisitor& visit) const {
        for (const auto& d : docs) {
            if (!d || !d->is_live()) continue;
            const bool rebind = d->pending_rebind || d->needs;
            if (!d->path.empty()) {
                LiveProducerView v;
                v.doc_key = d->doc_key;
                v.path_key = d->path;
                v.live = true;
                v.loaded = d->loaded;
                v.blocked = d->blocked;
                v.content = d->content;
                v.saved = d->saved;
                v.force_snapshot = d->force;
                v.pending_rebind = rebind;
                visit(v);
            }
            if (d->pending_rebind && !d->pending_rebind_path.empty() &&
                normalize_path_key(d->pending_rebind_path) != normalize_path_key(d->path)) {
                LiveProducerView v;
                v.doc_key = d->doc_key;
                v.path_key = d->pending_rebind_path;
                v.live = true;
                v.loaded = d->loaded;
                v.blocked = d->blocked;
                v.content = d->content;
                v.saved = d->saved;
                v.force_snapshot = d->force;
                v.pending_rebind = true;
                visit(v);
            }
        }
    }

    // Mirrors production capture + ticket registration under S with pre-allocated list slot.
    // Returns empty list if the document has no live views (stale temporary Board).
    std::list<Job> capture_slot(const std::shared_ptr<Doc>& d, bool final_save = false, bool register_ticket = true) {
        std::list<Job> slot(1);
        bool stale = false;
        lock([&] {
            if (!d || !d->is_live()) {
                stale = true;
                return;
            }
            Job& j = slot.front();
            j.doc = d;
            j.final_save = final_save;
            j.capture = capture_writer(d->view(), [&](const std::wstring& p) { return storage.identity(p); });
            j.immutable_payload = d->payload;
            if (register_ticket && !j.capture.path.empty()) {
                j.ticket_id = gate.register_ticket(
                    d->doc_key, j.capture.path, j.capture.identity, j.capture.id,
                    j.capture.version, final_save, final_save ? d->final_version : 0, &j.ticket_seq);
            }
        });
        if (stale) slot.clear();
        return slot;
    }

    void enqueue_slot(std::list<Job>& slot) {
        lock([&] { queue.splice(queue.end(), slot); });
    }

    Kept keep_job_on_disk(Job& j, bool fail_payload, bool fail_metadata) {
        RecoveryRequest req;
        req.id = j.capture.id.empty() ? L"unbound" : j.capture.id;
        req.version = j.capture.version;
        req.journal_revision = j.journal_revision;
        req.path = j.journal ? j.capture.path : std::wstring();
        req.identity = j.journal ? j.capture.identity : std::wstring();
        req.metadata_required = j.journal;

        RecoveryOps ops;
        ops.exists = [](const std::wstring& p) { return fs::exists(fs::path(p)); };
        ops.verify_payload = [&](const RecoveryMark& m) {
            std::ifstream in(fs::path(m.file));
            if (!in) return false;
            std::string body((std::istreambuf_iterator<char>(in)), {});
            return body == j.immutable_payload;
        };
        ops.verify = [&](const RecoveryMark& m) {
            return fs::exists(fs::path(m.file)) && fs::exists(fs::path(m.file + L".rbc")) && ops.verify_payload(m);
        };
        ops.new_file = [&] {
            return (storage.root / ("recovery-" + std::to_string(++recovery_seq) + ".refs")).wstring();
        };
        ops.write_payload = [&](const std::wstring& p) {
            if (fail_payload) return false;
            std::ofstream out(fs::path(p), std::ios::trunc);
            out << j.immutable_payload;
            out.close();
            return bool(out);
        };
        ops.describe = [&](const std::wstring& p) {
            if (fail_metadata) throw std::runtime_error("injected metadata failure");
            std::ofstream out(fs::path(p + L".rbc"), std::ios::trunc);
            out << narrow(req.id) << ' ' << req.journal_revision << '\n';
            out.close();
            if (!out) throw std::runtime_error("metadata stream error");
        };
        ops.load_mark = [&](RecoveryMark* m) {
            bool ok = false;
            lock([&] {
                if (j.doc) {
                    *m = j.doc->recovery_mark;
                    ok = true;
                }
            });
            return ok;
        };
        ops.store_mark = [&](const RecoveryMark& m) {
            lock([&] {
                if (j.doc) j.doc->recovery_mark = m;
            });
        };
        return keep_recovery(req, j.kept, ops);
    }

    WriteResult run_writer(Job& j, const OwnerToken& authority = {}) {
        ++writer_runs;
        std::lock_guard<std::mutex> w(writer);
        auto v = j.doc->view();
        WriterOps ops;
        ops.locked = [&](const std::function<void()>& f) { lock(f); };
        ops.keep_obsolete = [&] { return keep_hook ? keep_hook(j) : true; };
        ops.prepare = [&] {
            if (during_writer_prepare_hook) during_writer_prepare_hook(j);
            j.encoded = j.immutable_payload;
        };
        ops.commit = [&](const std::function<bool()>& valid) {
            if (during_writer_commit_hook) during_writer_commit_hook(j);
            return storage.commit(j.capture, j.encoded, valid);
        };
        ops.saved_platform = [&] {
            j.doc->pending_rebind = false;
            j.doc->pending_rebind_path.clear();
        };
        ops.failed_platform = [&](const std::exception& e) {
            j.doc->error = wide(e.what());
        };
        const WriterGate wgate{&gate, j.doc ? j.doc->doc_key : 0, j.capture.path, j.ticket_id};
        return normal_write(&v, {j.capture.id, j.capture.expected, j.capture.version}, j.final_save, ops,
                            authority ? authority : j.authority, wgate);
    }

    void drain(const std::wstring* project, const void* loading, uint64_t cutoff_seq = UINT64_MAX) {
        const std::wstring p = project ? storage.canonical(*project) : std::wstring();
        const QueueTarget target{project != nullptr, p, loading};
        settle_queue_pass(
            queue, queue_serial, state, project != nullptr,
            [&](const Job& j) {
                if (project != nullptr && j.ticket_seq > cutoff_seq) return false;
                return queue_targets(target, j.capture.path, j.doc.get(),
                                     [](const std::wstring& a, const std::wstring& b) {
                                         return normalize_path_key(a) == normalize_path_key(b);
                                     });
            },
            [&](Job& j) {
                last_queue_result = run_writer(j);
                return last_queue_result;
            },
            [&](Job& j) { return keep_hook ? keep_hook(j) : false; },
            [&](const Job& j) {
                bool b = false;
                lock([&] { b = j.doc && j.doc->blocked; });
                return b;
            },
            [&](const Job& j) {
                if (j.ticket_id != 0) {
                    lock([&] { gate.retire_ticket(j.ticket_id); });
                }
            });
    }

    LoadCompletion load(const std::shared_ptr<Doc>& b, const std::wstring& path,
                        const OwnerToken& authority = {},
                        bool has_expected_epoch = false, uint64_t expected_epoch = 0) {
        const std::wstring canon = storage.canonical(path);
        FileRecord record, target_rec;
        LoadResult result = LoadResult::missing;
        bool migrated = false;
        std::wstring error, hint;
        std::string prepared_payload;

        LoadTarget lt;
        lt.gate = &gate;
        lt.doc_key = b->doc_key;
        lt.canonical_path = canon;
        lt.project = true;
        lt.authority = authority;
        lt.has_expected_epoch = has_expected_epoch;
        lt.expected_epoch = expected_epoch;

        LoadStateView state_view{b->view(), b->loading, b->loaded, b->held, b->observed, b->untitled, b->backoff};
        LoadDataView data_view{
            {record.id, record.path, record.identity, record.supersedes, record.revision},
            {target_rec.id, target_rec.path, target_rec.identity, target_rec.supersedes, target_rec.revision},
            result, migrated, error, hint};

        BarrierLoadSteps ops;
        ops.locked = [&](const std::function<void()>& f) { lock(f); };
        ops.settle = [&](uint64_t cutoff_seq) {
            if (before_settle_hook) before_settle_hook();
            drain(&canon, b.get(), cutoff_seq);
            if (after_settle_hook) after_settle_hook(cutoff_seq);
        };
        ops.for_each_live_producer = [&](const LiveProducerVisitor& visit) {
            enumerate_live_producers_locked(visit);
        };
        ops.read = [&](bool first_save) {
            ++reads;
            if (during_read_hook) during_read_hook();
            if (override_read_hook) {
                override_read_hook(record, target_rec, result);
                return;
            }
            target_rec = storage.resolve(canon);
            if (!first_save) record = target_rec;
            result = record.id.empty() ? LoadResult::missing : LoadResult::ok;
        };
        ops.find_recovery = [] {};
        ops.verify_identity = [&] {
            if (verify_identity_hook) return verify_identity_hook();
            if (!record.id.empty() && !record.identity.empty()) {
                return storage.identity(canon) == record.identity;
            }
            return true;
        };
        ops.prepare_apply = [&](bool /*first_save*/, LoadResult r) {
            if (during_prepare_apply_hook) during_prepare_apply_hook();
            if (r == LoadResult::ok) prepared_payload = record.payload;
            return true;
        };
        ops.live = [&] { return b->is_live(); };
        ops.now = [&] { return clock_ms; };
        ops.new_id = [] { return std::wstring(L"doc-new-generated"); };
        ops.install_missing_binding_locked = [&] {
            if (b->path.empty()) b->path = canon;
        };
        ops.install_prepared_locked = [&] {
            b->payload.swap(prepared_payload);
            return size_t(1);
        };
        ops.damaged = [&] { ++damaged_notices; };
        ops.notify_waiting = [&] { ++waiting_notices; };
        ops.saved_platform = [] {};
        ops.migrated_platform = [](uint32_t) {};
        ops.notify_recovery = [&] { ++recovery_notices; };
        ops.changed = [&] { ++changed_calls; };
        ops.post_init = [&] { ++post_init_calls; };

        return load_with_barrier(lt, state_view, data_view, ops);
    }

    // Non-UI flush_refs workflow mirroring refsfile.cpp:1497-1665
    bool non_ui_flush(const std::shared_ptr<Doc>& b, const std::wstring& path,
                      const OwnerToken& authority, FlushOutcome* outcome_out,
                      std::wstring* kept_file_out = nullptr) {
        bool stale = false;
        bool need_load = false;
        bool not_due = false;
        uint64_t load_epoch = 0;
        Job unbound_copy;
        bool has_unbound = false;

        lock([&] {
            if (!b->is_live()) {
                stale = true;
                return;
            }
            if (!b->loaded) {
                if (!load_due(b->backoff, clock_ms)) {
                    not_due = true;
                    if (b->content != b->saved || b->force) {
                        unbound_copy.doc = b;
                        unbound_copy.capture.id = b->id.empty() ? L"unbound-not-due" : b->id;
                        unbound_copy.capture.version = b->content;
                        unbound_copy.immutable_payload = b->payload;
                        has_unbound = true;
                    }
                    return;
                }
                b->loading = true;
                load_epoch = ++b->epoch;
                need_load = true;
            }
        });

        if (stale) {
            Job u;
            u.capture.id = L"stale-board";
            u.capture.version = b->content;
            u.immutable_payload = b->payload;
            const auto k = keep_job_on_disk(u, false, false);
            if (kept_file_out) *kept_file_out = u.kept.file;
            if (outcome_out) *outcome_out = (k != Kept::none) ? FlushOutcome::failed_kept : FlushOutcome::failed_unkept;
            return false;
        }
        if (not_due) {
            if (has_unbound) {
                keep_job_on_disk(unbound_copy, false, false);
                if (kept_file_out) *kept_file_out = unbound_copy.kept.file;
            }
            if (outcome_out) *outcome_out = FlushOutcome::deferred;
            return false;
        }
        if (need_load) {
            const auto comp = load(b, path, authority, true, load_epoch);
            if (comp != LoadCompletion::ready) {
                bool unsaved = false;
                Job u;
                lock([&] {
                    unsaved = (b->content != b->saved || b->force);
                    if (unsaved) {
                        u.doc = b;
                        u.capture.id = b->id.empty() ? L"unbound-deferred" : b->id;
                        u.capture.version = b->content;
                        u.immutable_payload = b->payload;
                    }
                });
                bool kept = false;
                if (unsaved) {
                    kept = keep_job_on_disk(u, false, false) != Kept::none;
                    if (kept_file_out) *kept_file_out = u.kept.file;
                }
                if (outcome_out) {
                    if (comp == LoadCompletion::deferred || comp == LoadCompletion::cancelled)
                        *outcome_out = FlushOutcome::deferred;
                    else if (comp == LoadCompletion::expired)
                        *outcome_out = FlushOutcome::expired;
                    else
                        *outcome_out = kept ? FlushOutcome::failed_kept : FlushOutcome::failed_unkept;
                }
                return false;
            }
        }

        bool need_save = false;
        std::list<Job> slot;
        lock([&] {
            if (!b->loaded || b->blocked) return;
            if (b->content != b->saved || b->force) need_save = true;
        });
        if (!need_save) {
            if (outcome_out) *outcome_out = FlushOutcome::saved;
            return true;
        }
        slot = capture_slot(b, true, true);
        if (slot.empty()) {
            if (outcome_out) *outcome_out = FlushOutcome::failed_unkept;
            return false;
        }
        slot.front().authority = authority;
        const auto res = run_writer(slot.front(), authority);
        if (res == WriteResult::saved || res == WriteResult::obsolete_kept) {
            if (outcome_out) *outcome_out = FlushOutcome::saved;
            return true;
        }
        if (res == WriteResult::deferred) {
            enqueue_slot(slot);
            if (outcome_out) *outcome_out = FlushOutcome::deferred;
            return false;
        }
        const bool kept = keep_job_on_disk(slot.front(), false, false) != Kept::none;
        if (kept_file_out) *kept_file_out = slot.front().kept.file;
        enqueue_slot(slot);
        if (outcome_out) *outcome_out = kept ? FlushOutcome::failed_kept : FlushOutcome::failed_unkept;
        return false;
    }
};

// ---------------------------------------------------------------- Scenario 1
void test_1_cross_doc_main_chain(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s1.sai2");
    auto a = w.add_doc(L"doc-A", p, true);
    a->payload = "A-initial";

    auto seed = w.capture_slot(a, false, true);
    CHECK("S1: initial shared writer seeds revision N", w.run_writer(seed.front()) == WriteResult::saved);
    const auto n = w.storage.read_id(a->id).revision;
    CHECK("S1: seed retired its ticket", w.gate.active_ticket_count() == 0 && n == 1);

    a->payload = "A-latest-unsaved";
    ++a->content;
    auto slot = w.capture_slot(a, true, true);
    const TicketId tid = slot.front().ticket_id;
    w.storage.fail_next = true;
    CHECK("S1: I/O-failed A job stays unblocked with active ticket",
          w.run_writer(slot.front()) == WriteResult::failed && !a->blocked &&
          a->content != a->saved && w.gate.is_ticket_active(tid));
    w.enqueue_slot(slot);

    auto owner = std::make_unique<RecoveryOwner>(
        a->view(), [&](const std::function<void()>& f) { w.lock(f); },
        [a] { return a->is_live(); }, &w.gate, a->doc_key, p);

    auto b = w.add_doc(L"", L"", false);
    b->loading = true;
    w.clock_ms = 1000;
    const auto c1 = w.load(b, p);
    CHECK("S1: B load defers with zero storage reads while A obligation remains",
          c1 == LoadCompletion::deferred && !b->loaded && !b->loading && w.reads == 0 &&
          b->backoff.tries == 1 && b->backoff.at == 1000 && w.queue.size() == 1 &&
          w.gate.active_tickets_for_path(p) == 1 && w.gate.lease_state(p) == LoadLeaseState::idle);

    // Production backoff constants untouched (6 fast tries, 10000 ms patience)
    CHECK("S1: production backoff constants unchanged", LOAD_FAST_TRIES == 6 && LOAD_PATIENCE_MS == 10000);
    for (int i = 0; i < 5; ++i) {
        w.clock_ms += 500;
        b->loading = true;
        const auto ci = w.load(b, p);
        (void)ci;
    }
    CHECK("S1: 6th deferred attempt announces waiting once and enters 10s backoff",
          b->backoff.tries == 6 && w.waiting_notices == 1 && w.reads == 0 &&
          !load_due(b->backoff, w.clock_ms + 9999) && load_due(b->backoff, w.clock_ms + 10000));

    owner->cancel();
    CHECK("S1: A cancel releases RecoveryOwner and RecoveryIntent",
          !a->pending.owner && w.gate.active_recovery_intents_for_path(p) == 0 && a->revision == n);

    w.drain(nullptr, nullptr);
    const auto after_a = w.storage.read_id(a->id);
    CHECK("S1: same parked A job publishes N+1 and retires original ticket",
          w.queue.empty() && !w.gate.is_ticket_active(tid) && w.gate.active_tickets_for_path(p) == 0 &&
          after_a.revision == n + 1 && after_a.payload == "A-latest-unsaved" && a->content == a->saved);

    w.clock_ms += LOAD_PATIENCE_MS;
    CHECK("S1: B is due again at controlled clock + LOAD_PATIENCE_MS", load_due(b->backoff, w.clock_ms));
    b->loading = true;
    const auto c2 = w.load(b, p);
    CHECK("S1: B loads N+1 cleanly via same load_with_barrier entry",
          c2 == LoadCompletion::ready && b->loaded && !b->loading && w.reads == 1 &&
          b->revision == n + 1 && b->payload == "A-latest-unsaved" && b->backoff.tries == 0);

    b->payload = "B-edit-on-" + b->payload;
    ++b->content;
    auto bslot = w.capture_slot(b, false, true);
    const auto saved = w.run_writer(bslot.front());
    const auto final_rec = w.storage.read_id(a->id);
    CHECK("S1: B subsequent edit commits N+2 without CAS conflict",
          saved == WriteResult::saved && !b->blocked && b->revision == n + 2 &&
          final_rec.revision == n + 2 && final_rec.payload == "B-edit-on-A-latest-unsaved" &&
          w.gate.active_ticket_count() == 0);
}

// ---------------------------------------------------------------- Scenario 2
void test_2_live_dirty_producer(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s2.sai2");
    auto a = w.add_doc(L"doc-A2", p, true);
    a->payload = "A2-v1";
    auto seed = w.capture_slot(a, false, true);
    CHECK("S2: seed A2", w.run_writer(seed.front()) == WriteResult::saved);

    // Simulate failed job independently kept & retired (queue empty, 0 tickets), but A2 still live & dirty.
    a->payload = "A2-dirty";
    ++a->content;
    auto b = w.add_doc(L"", L"", false);
    b->loading = true;
    CHECK("S2: live dirty publish-capable A2 blocks B even with empty queue/tickets",
          w.queue.empty() && w.gate.active_ticket_count() == 0 &&
          w.load(b, p) == LoadCompletion::deferred && w.reads == 0 && !b->loaded);

    // force_snapshot also counts as dirty publish-capable producer
    a->saved = a->content;
    a->force = true;
    b->loading = true;
    CHECK("S2: force_snapshot live A2 blocks B",
          w.load(b, p) == LoadCompletion::deferred && w.reads == 0 && !b->loaded);

    // pending_rebind onto path P from another path also blocks B
    a->force = false;
    const auto p_other = w.create_project("s2-other.sai2");
    auto rebinding = w.add_doc(L"doc-rebind", p_other, true);
    rebinding->pending_rebind = true;
    rebinding->pending_rebind_path = p;
    b->loading = true;
    CHECK("S2: pending_rebind foreign producer targeting P blocks B",
          w.load(b, p) == LoadCompletion::deferred && w.reads == 0 && !b->loaded);
    rebinding->pending_rebind = false;
    rebinding->pending_rebind_path.clear();

    // Non-publishable boards (!loaded or blocked) MUST NOT block B
    auto partial = w.add_doc(L"doc-partial", p, false);
    partial->content = 5;
    partial->saved = 0;
    auto blocked = w.add_doc(L"doc-blocked", p, true);
    blocked->blocked = true;
    blocked->content = 9;
    blocked->saved = 1;
    CHECK("S2: !loaded and blocked boards are NOT publish-capable producers",
          !is_dirty_publish_capable_producer({partial->doc_key, p, true, false, false, 5, 0, false, false, nullptr}) &&
          !is_dirty_publish_capable_producer({blocked->doc_key, p, true, true, true, 9, 1, false, false, nullptr}));

    b->loading = true;
    CHECK("S2: B loads Ready when only !loaded and blocked foreign boards exist on P",
          w.load(b, p) == LoadCompletion::ready && b->loaded && w.reads == 1);

    // Real save by dirty A clears the producer gate for a fresh doc B_after_save
    a->payload = "A2-saved-v2";
    ++a->content;
    auto b_after_save = w.add_doc(L"", L"", false);
    b_after_save->loading = true;
    CHECK("S2: newly dirty A2 blocks fresh B_after_save",
          w.load(b_after_save, p) == LoadCompletion::deferred && !b_after_save->loaded);
    auto a_save_slot = w.capture_slot(a, false, true);
    CHECK("S2: A2 saves v2 via shared normal_write", w.run_writer(a_save_slot.front()) == WriteResult::saved);
    b_after_save->loading = true;
    CHECK("S2: saving A2 unblocks B_after_save to load Ready v2",
          w.load(b_after_save, p) == LoadCompletion::ready && b_after_save->loaded &&
          b_after_save->payload == "A2-saved-v2");

    // Closing a dirty producer also clears the producer gate on a second project P2
    const auto p2 = w.create_project("s2-close.sai2");
    auto a_close = w.add_doc(L"doc-A2-close", p2, true);
    a_close->payload = "A2-close-v1";
    auto s2 = w.capture_slot(a_close, false, true);
    CHECK("S2: seed P2", w.run_writer(s2.front()) == WriteResult::saved);
    ++a_close->content;
    auto b2 = w.add_doc(L"", L"", false);
    b2->loading = true;
    CHECK("S2: dirty live A_close blocks B2", w.load(b2, p2) == LoadCompletion::deferred && !b2->loaded);
    a_close->views = 0;
    a_close->live = false;
    b2->loading = true;
    CHECK("S2: closing A_close unblocks B2", w.load(b2, p2) == LoadCompletion::ready && b2->loaded);
}

// ---------------------------------------------------------------- Scenario 3
void test_3_invalidation_and_finite_cut(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s3.sai2");
    auto a = w.add_doc(L"doc-A3", p, true);
    a->payload = "A3-v1";
    auto seed = w.capture_slot(a, false, true);
    CHECK("S3: seed A3", w.run_writer(seed.front()) == WriteResult::saved);

    // 3a. Settling finite cut & post-cutoff registration invalidates lease without infinite loop
    a->payload = "A3-v2";
    ++a->content;
    auto j1 = w.capture_slot(a, false, true);
    w.enqueue_slot(j1);
    a->saved = a->content;  // isolate ticket/lease invalidation

    bool injected_j2 = false;
    TicketId j2_tid = 0;
    int settle_writer_runs_before = w.writer_runs;
    w.during_writer_prepare_hook = [&](Job&) {
        if (injected_j2) return;
        injected_j2 = true;
        a->payload = "A3-v3-after-cutoff";
        ++a->content;
        auto j2 = w.capture_slot(a, false, true);
        j2_tid = j2.front().ticket_id;
        a->saved = a->content;
        w.enqueue_slot(j2);
    };
    auto b = w.add_doc(L"", L"", false);
    b->loading = true;
    const auto c_settle = w.load(b, p);
    w.during_writer_prepare_hook = {};
    CHECK("S3: Settling finite cut ran only j1 (did not loop on post-cutoff j2) and deferred B",
          c_settle == LoadCompletion::deferred && w.reads == 0 && !b->loaded &&
          (w.writer_runs - settle_writer_runs_before) == 1 &&
          w.queue.size() == 1 && w.gate.is_ticket_active(j2_tid) &&
          w.gate.lease_state(p) == LoadLeaseState::idle);

    // Drain j2 so queue is empty and A3 is clean
    w.drain(nullptr, nullptr);
    CHECK("S3: drained j2", w.queue.empty() && w.gate.active_ticket_count() == 0);

    // Even if a new ticket registered during Settling is already retired before seal_load, invalidated flag rejects seal
    w.after_settle_hook = [&](uint64_t) {
        w.lock([&] {
            const auto t = w.gate.register_ticket(a->doc_key, p, a->identity, a->id, a->content + 1, false);
            w.gate.retire_ticket(t);
        });
    };
    b->loading = true;
    const auto c_settle_inv = w.load(b, p);
    w.after_settle_hook = {};
    CHECK("S3: ticket registered during Settling invalidates lease even if retired before seal",
          c_settle_inv == LoadCompletion::deferred && w.reads == 0 && !b->loaded);

    // 3b. Reading window invalidated by new JobTicket registered outside S during ops.read
    bool saw_reading_in_read = false;
    bool saw_invalidated_in_read = false;
    TicketId read_tid = 0;
    w.during_read_hook = [&] {
        w.lock([&] {
            saw_reading_in_read = (w.gate.lease_state(p) == LoadLeaseState::reading);
            read_tid = w.gate.register_ticket(a->doc_key, p, a->identity, a->id, a->content + 1, false);
            saw_invalidated_in_read = w.gate.lease_view(p).invalidated;
        });
    };
    b->loading = true;
    const int tries_before = b->backoff.tries;
    const auto c_read_ticket = w.load(b, p);
    w.during_read_hook = {};
    CHECK("S3: new JobTicket during Reading invalidates lease and finalize_load defers discarding payload",
          saw_reading_in_read && saw_invalidated_in_read &&
          c_read_ticket == LoadCompletion::deferred && !b->loaded && !b->loading &&
          b->payload.empty() && b->id.empty() && b->revision == 0 &&
          b->backoff.tries == tries_before + 1 && w.gate.lease_state(p) == LoadLeaseState::idle);
    w.lock([&] { w.gate.retire_ticket(read_tid); });

    // 3c. Reading window invalidated by foreign RecoveryIntent (initially pathless, then set_target_path)
    std::unique_ptr<RecoveryOwner> foreign_owner;
    bool saw_intent_invalidated = false;
    w.during_read_hook = [&] {
        // Foreign doc registers intent with empty initial path, then worker verifies and sets target path P
        auto saved_path = a->path;
        a->path.clear();
        foreign_owner = std::make_unique<RecoveryOwner>(
            a->view(), [&](const std::function<void()>& f) { w.lock(f); },
            [a] { return a->is_live(); }, &w.gate, a->doc_key, std::wstring());
        a->path = saved_path;
        foreign_owner->set_target_path(p);
        w.lock([&] { saw_intent_invalidated = w.gate.lease_view(p).invalidated; });
    };
    b->loading = true;
    const auto c_read_intent = w.load(b, p);
    w.during_read_hook = {};
    CHECK("S3: foreign RecoveryIntent path-update during Reading invalidates lease and defers finalize",
          saw_intent_invalidated && c_read_intent == LoadCompletion::deferred &&
          !b->loaded && b->payload.empty() && w.gate.lease_state(p) == LoadLeaseState::idle);
    foreign_owner->cancel();
    foreign_owner.reset();

    // 3d. Prepare-apply window invalidated by foreign RecoveryIntent before finalize_load
    w.during_prepare_apply_hook = [&] {
        foreign_owner = std::make_unique<RecoveryOwner>(
            a->view(), [&](const std::function<void()>& f) { w.lock(f); },
            [a] { return a->is_live(); }, &w.gate, a->doc_key, p);
    };
    b->loading = true;
    const auto c_prep_intent = w.load(b, p);
    w.during_prepare_apply_hook = {};
    CHECK("S3: foreign RecoveryIntent during prepare_apply defers finalize and discards prepared payload",
          c_prep_intent == LoadCompletion::deferred && !b->loaded && b->payload.empty() &&
          w.gate.lease_state(p) == LoadLeaseState::idle);
    foreign_owner->cancel();
}

// ---------------------------------------------------------------- Scenario 4
void test_4_spliced_and_active_writer(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s4.sai2");
    auto a = w.add_doc(L"doc-A4", p, true);
    a->payload = "A4-v1";
    auto seed = w.capture_slot(a, false, true);
    CHECK("S4: seed A4", w.run_writer(seed.front()) == WriteResult::saved);

    // 4a. Spliced node (removed from shared queue into worker private parked list) still blocks seal_load
    a->payload = "A4-spliced";
    ++a->content;
    auto slot = w.capture_slot(a, true, true);
    const TicketId tid = slot.front().ticket_id;
    a->saved = a->content;  // isolate ticket barrier from live dirty producer
    w.enqueue_slot(slot);
    std::list<Job> worker_private_parked;
    w.lock([&] { worker_private_parked.splice(worker_private_parked.end(), w.queue); });

    auto b = w.add_doc(L"", L"", false);
    b->loading = true;
    CHECK("S4: spliced job not in shared queue still blocks B seal_load",
          w.queue.empty() && w.gate.is_ticket_active(tid) &&
          w.load(b, p) == LoadCompletion::deferred && w.reads == 0 && !b->loaded);

    // Publish the spliced job -> retires tid
    CHECK("S4: spliced job runs and retires",
          w.run_writer(worker_private_parked.front()) == WriteResult::saved && !w.gate.is_ticket_active(tid));
    worker_private_parked.clear();

    // 4b. In-flight ActiveWriter (even without a JobTicket, or between file commit and live settlement) blocks seal_load
    uint64_t wid = 0;
    w.lock([&] { wid = w.gate.try_begin_writer(a->doc_key, p, 0); });
    ActiveWriter aw(&w.gate, wid, [&](const std::function<void()>& f) { w.lock(f); });
    b->loading = true;
    CHECK("S4: in-flight ActiveWriter blocks B seal_load",
          bool(aw) && w.gate.active_writers_for_path(p) == 1 &&
          w.load(b, p) == LoadCompletion::deferred && w.reads == 0 && !b->loaded);
    aw.release();
    CHECK("S4: ActiveWriter release clears active count", w.gate.active_writers_for_path(p) == 0);

    // 4c. Verify normal_write actually registers ActiveWriter across prepare/commit and clears after live settlement
    a->payload = "A4-inflight";
    ++a->content;
    auto slot2 = w.capture_slot(a, false, true);
    a->saved = a->content;
    bool saw_active_during_prepare = false;
    bool seal_blocked_during_prepare = false;
    w.during_writer_prepare_hook = [&](Job&) {
        w.lock([&] {
            saw_active_during_prepare = (w.gate.active_writers_for_path(p) == 1);
            const LoadToken tok = w.gate.reserve_load(p, b->doc_key);
            if (tok != 0) {
                seal_blocked_during_prepare = !w.gate.seal_load(p, tok, b->doc_key, {}, false, {});
            }
        });
    };
    CHECK("S4: normal_write holds ActiveWriter through prepare/commit and clears on live settlement",
          w.run_writer(slot2.front()) == WriteResult::saved &&
          saw_active_during_prepare && seal_blocked_during_prepare &&
          w.gate.active_writers_for_path(p) == 0 && w.gate.active_tickets_for_path(p) == 0);
    w.during_writer_prepare_hook = {};

    b->loading = true;
    CHECK("S4: B loads Ready after ActiveWriter settles",
          w.load(b, p) == LoadCompletion::ready && b->loaded && b->payload == "A4-inflight");
}

// ---------------------------------------------------------------- Scenario 5
void test_5_reading_blocks_writers(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s5.sai2");
    auto a = w.add_doc(L"doc-A5", p, true);
    a->payload = "A5-v1";
    auto seed = w.capture_slot(a, false, true);
    CHECK("S5: seed A5", w.run_writer(seed.front()) == WriteResult::saved);

    auto b = w.add_doc(L"", L"", false);
    b->loading = true;

    WriteResult normal_during_read = WriteResult::failed;
    WriteResult owner_writer_during_read = WriteResult::failed;
    bool owner_begin_commit_blocked = false;
    std::list<Job> deferred_slot;
    TicketId t1 = 0;

    w.during_read_hook = [&] {
        // Normal writer attempts admission while P is Reading
        a->payload = "A5-during-reading";
        ++a->content;
        deferred_slot = w.capture_slot(a, false, true);
        t1 = deferred_slot.front().ticket_id;
        normal_during_read = w.run_writer(deferred_slot.front());

        // Writer carrying RecoveryOwner authority STILL cannot enter during Reading
        auto c = w.add_doc(L"doc-C5", p, true);
        c->revision = 1;
        c->payload = "C5-owner-write";
        ++c->content;
        RecoveryOwner ro(c->view(), [&](const std::function<void()>& f) { w.lock(f); },
                         [c] { return c->is_live(); }, &w.gate, c->doc_key, p);
        auto cslot = w.capture_slot(c, false, false);
        owner_writer_during_read = w.run_writer(cslot.front(), ro.token());
        try {
            ro.begin_commit(p);
        } catch (const std::runtime_error&) {
            owner_begin_commit_blocked = true;
        }
        ro.cancel();
        c->views = 0;
        c->live = false;
    };

    const auto comp = w.load(b, p);
    w.during_read_hook = {};
    CHECK("S5: normal and owner writers defer immediately during Reading (no disk write, ticket unretired)",
          normal_during_read == WriteResult::deferred &&
          owner_writer_during_read == WriteResult::deferred &&
          owner_begin_commit_blocked &&
          w.storage.read_id(a->id).revision == 1 &&
          w.gate.is_ticket_active(t1));
    CHECK("S5: B load deferred by invalidation and released Reading lease",
          comp == LoadCompletion::deferred && !b->loaded && w.gate.lease_state(p) == LoadLeaseState::idle);

    // Once Reading lease is released, the deferred writer commits cleanly
    CHECK("S5: deferred writer succeeds once Reading lease released",
          w.run_writer(deferred_slot.front()) == WriteResult::saved &&
          !w.gate.is_ticket_active(t1) &&
          w.storage.read_id(a->id).revision == 2 &&
          w.storage.read_id(a->id).payload == "A5-during-reading");
}

// ---------------------------------------------------------------- Scenario 6
void test_6_retirement_and_exception_raii(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s6.sai2");
    auto a = w.add_doc(L"doc-A6", p, true);
    a->payload = "A6-v1";
    auto seed = w.capture_slot(a, false, true);
    CHECK("S6: seed A6", w.run_writer(seed.front()) == WriteResult::saved);

    // 6a. keep_recovery failure (Kept::none) MUST NOT retire ticket
    a->payload = "A6-journal-v2";
    ++a->content;
    auto slot = w.capture_slot(a, true, true);
    slot.front().journal = true;
    slot.front().journal_revision = 2;
    const TicketId tid = slot.front().ticket_id;
    a->saved = a->content;  // isolate ticket retirement rule
    w.enqueue_slot(slot);

    bool fail_payload = true;
    bool fail_meta = true;
    w.keep_hook = [&](Job& j) {
        const auto kept = w.keep_job_on_disk(j, fail_payload, fail_meta);
        return j.journal ? (kept == Kept::durable) : (kept != Kept::none);
    };

    auto b = w.add_doc(L"", L"", false);
    w.storage.fail_next = true;
    b->loading = true;
    CHECK("S6: Kept::none does not retire ticket; B stays Deferred",
          w.load(b, p) == LoadCompletion::deferred && w.reads == 0 &&
          w.queue.size() == 1 && w.gate.is_ticket_active(tid));

    // 6b. Close journal (metadata_required=true) yielding Kept::raw MUST NOT retire ticket
    fail_payload = false;
    fail_meta = true;
    w.storage.fail_next = true;
    b->loading = true;
    CHECK("S6: close journal Kept::raw does not retire ticket; B stays Deferred",
          w.load(b, p) == LoadCompletion::deferred && w.reads == 0 &&
          w.queue.size() == 1 && w.gate.is_ticket_active(tid));

    // Only Kept::durable retires the journal ticket
    fail_meta = false;
    w.storage.fail_next = true;
    b->loading = true;
    CHECK("S6: close journal Kept::durable retires ticket and lets B load Ready",
          w.load(b, p) == LoadCompletion::ready && b->loaded &&
          w.queue.empty() && !w.gate.is_ticket_active(tid));
    w.keep_hook = {};

    // 6c. Exceptions in prepare, commit, ActiveWriter RAII, and settle_queue_pass keep()
    a->payload = "A6-exc-prep";
    ++a->content;
    auto sprep = w.capture_slot(a, false, true);
    const TicketId t_prep = sprep.front().ticket_id;
    w.during_writer_prepare_hook = [](Job&) { throw std::bad_alloc(); };
    CHECK("S6: prepare exception releases ActiveWriter without retiring ticket",
          w.run_writer(sprep.front()) == WriteResult::failed &&
          w.gate.active_writers_for_path(p) == 0 && w.gate.is_ticket_active(t_prep));
    w.during_writer_prepare_hook = {};

    w.during_writer_commit_hook = [](Job&) { throw std::runtime_error("injected commit throw"); };
    CHECK("S6: commit exception releases ActiveWriter without retiring ticket",
          w.run_writer(sprep.front()) == WriteResult::failed &&
          w.gate.active_writers_for_path(p) == 0 && w.gate.is_ticket_active(t_prep));
    w.during_writer_commit_hook = {};

    bool aw_threw = false;
    try {
        uint64_t wid = 0;
        w.lock([&] { wid = w.gate.try_begin_writer(a->doc_key, p, t_prep); });
        ActiveWriter aw(&w.gate, wid, [&](const std::function<void()>& f) { w.lock(f); });
        throw std::runtime_error("unwind active writer");
    } catch (const std::runtime_error&) {
        aw_threw = true;
    }
    CHECK("S6: ActiveWriter exception unwind releases writer slot but never retires ticket",
          aw_threw && w.gate.active_writers_for_path(p) == 0 && w.gate.is_ticket_active(t_prep));
    w.lock([&] { w.gate.retire_ticket(t_prep); });

    // settle_queue_pass exception in keep() returns all parked nodes in FIFO order with payloads intact & tickets unretired
    a->payload = "FIFO-1"; ++a->content; auto q1 = w.capture_slot(a, true, true);
    a->payload = "FIFO-2"; ++a->content; auto q2 = w.capture_slot(a, true, true);
    a->payload = "FIFO-3"; ++a->content; auto q3 = w.capture_slot(a, true, true);
    const TicketId t1 = q1.front().ticket_id, t2 = q2.front().ticket_id, t3 = q3.front().ticket_id;
    w.enqueue_slot(q1);
    w.enqueue_slot(q2);
    w.enqueue_slot(q3);

    w.storage.fail_next = true;
    w.keep_hook = [](Job&) -> bool { throw std::bad_alloc(); };
    bool queue_threw = false;
    try {
        w.drain(nullptr, nullptr);
    } catch (const std::bad_alloc&) {
        queue_threw = true;
    }
    w.keep_hook = {};
    std::vector<std::string> fifo_payloads;
    for (const auto& item : w.queue) fifo_payloads.push_back(item.immutable_payload);
    CHECK("S6: queue keep() exception preserves FIFO order, immutable payloads, and unretired tickets",
          queue_threw && fifo_payloads.size() == 3 &&
          fifo_payloads[0] == "FIFO-1" && fifo_payloads[1] == "FIFO-2" && fifo_payloads[2] == "FIFO-3" &&
          w.gate.is_ticket_active(t1) && w.gate.is_ticket_active(t2) && w.gate.is_ticket_active(t3));
    w.lock([&] {
        w.queue.clear();
        w.gate.retire_ticket(t1);
        w.gate.retire_ticket(t2);
        w.gate.retire_ticket(t3);
        a->saved = a->content;
    });

    // 6d. load_with_barrier exception RAII in settle, read, and prepare_apply (epoch-matched vs epoch-mismatched)
    auto c = w.add_doc(L"", L"", false);
    c->epoch = 10;
    c->loading = true;
    w.before_settle_hook = [] { throw std::runtime_error("settle throw"); };
    bool threw_settle = false;
    try { (void)w.load(c, p); } catch (const std::runtime_error&) { threw_settle = true; }
    w.before_settle_hook = {};
    CHECK("S6: load_with_barrier settle exception releases lease, clears loading, records load_aborted",
          threw_settle && !c->loading && c->backoff.tries == 1 && w.gate.lease_state(p) == LoadLeaseState::idle);

    c->loading = true;
    w.during_read_hook = [] { throw std::runtime_error("read throw"); };
    bool threw_read = false;
    try { (void)w.load(c, p); } catch (const std::runtime_error&) { threw_read = true; }
    w.during_read_hook = {};
    CHECK("S6: load_with_barrier read exception releases lease, clears loading, records load_aborted",
          threw_read && !c->loading && c->backoff.tries == 2 && w.gate.lease_state(p) == LoadLeaseState::idle);

    // Epoch changed before prepare_apply throws: RAII releases own token ONLY, does NOT touch new epoch's loading/backoff
    c->loading = true;
    const int tries_before_mismatch = c->backoff.tries;
    w.during_prepare_apply_hook = [&] {
        w.lock([&] {
            ++c->epoch;
            c->loading = true;  // belongs to new epoch 11
        });
        throw std::runtime_error("prepare_apply throw after epoch bump");
    };
    bool threw_prep = false;
    try { (void)w.load(c, p); } catch (const std::runtime_error&) { threw_prep = true; }
    w.during_prepare_apply_hook = {};
    CHECK("S6: load_with_barrier exception after epoch bump releases lease without touching new epoch loading/backoff",
          threw_prep && c->loading && c->backoff.tries == tries_before_mismatch &&
          w.gate.lease_state(p) == LoadLeaseState::idle);
}

// ---------------------------------------------------------------- Scenario 7
void test_7_owner_preflush(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s7.sai2");
    auto seed_doc = w.add_doc(L"doc-S7-seed", p, true);
    seed_doc->payload = "S7-v1";
    auto s = w.capture_slot(seed_doc, false, true);
    CHECK("S7: seed P", w.run_writer(s.front()) == WriteResult::saved);
    seed_doc->views = 0;
    seed_doc->live = false;

    // 7a. Unloaded doc A own RecoveryIntent self-exclusion succeeds when no other obligations exist
    auto a = w.add_doc(L"", L"", false);
    {
        RecoveryOwner own(a->view(), [&](const std::function<void()>& f) { w.lock(f); },
                          [a] { return a->is_live(); }, &w.gate, a->doc_key, p);
        a->loading = true;
        CHECK("S7: owner preflush excludes own uncancelled RecoveryIntent and loads Ready",
              w.load(a, p, own.token()) == LoadCompletion::ready && a->loaded && a->payload == "S7-v1");

        // Own cancelled RecoveryIntent is NOT excluded
        request_recovery_cancel(a->view());
        bool cancelled_not_excluded = false;
        w.lock([&] {
            cancelled_not_excluded = w.gate.has_foreign_recovery_intent(p, a->doc_key, own.token(), true);
        });
        a->loaded = false;
        a->loading = true;
        CHECK("S7: cancelled own RecoveryIntent is not excluded and load cancels",
              cancelled_not_excluded && w.load(a, p, own.token()) == LoadCompletion::cancelled);
    }

    // 7b. Owner preflush CANNOT exclude foreign RecoveryIntent
    auto fdoc = w.add_doc(L"doc-S7-foreign", p, true);
    RecoveryOwner foreign_ro(fdoc->view(), [&](const std::function<void()>& f) { w.lock(f); },
                             [fdoc] { return fdoc->is_live(); }, &w.gate, fdoc->doc_key, p);
    auto a2 = w.add_doc(L"", L"", false);
    {
        RecoveryOwner own2(a2->view(), [&](const std::function<void()>& f) { w.lock(f); },
                           [a2] { return a2->is_live(); }, &w.gate, a2->doc_key, p);
        a2->loading = true;
        const int reads_before = w.reads;
        CHECK("S7: owner preflush cannot exclude foreign RecoveryIntent",
              w.load(a2, p, own2.token()) == LoadCompletion::deferred && w.reads == reads_before && !a2->loaded);
    }
    foreign_ro.cancel();
    fdoc->views = 0;
    fdoc->live = false;

    // 7c. Owner preflush CANNOT bypass unretired JobTicket (including own older job deferred by own owner);
    // recover_transaction cancels (NEVER branches), RAII releases owner, then old job publishes N+1.
    auto a3 = w.add_doc(L"doc-S7-seed", p, true);
    a3->revision = 1;
    a3->payload = "S7-own-older-job";
    ++a3->content;
    auto old_slot = w.capture_slot(a3, true, true);
    const TicketId old_tid = old_slot.front().ticket_id;
    w.enqueue_slot(old_slot);
    // Suppose a3 needs preflush (unloaded state while old_tid is still queued & unretired)
    a3->loaded = false;
    a3->saved = a3->content;

    int recover_commits = 0;
    int recover_applies = 0;
    bool recover_cancelled = false;
    try {
        RecoveryOwner own3(a3->view(), [&](const std::function<void()>& f) { w.lock(f); },
                           [a3] { return a3->is_live(); }, &w.gate, a3->doc_key, p);
        RecoverSteps rs;
        rs.has_selection = true;
        rs.selection = a3->version();
        rs.observe = [&] { return a3->version(); };
        rs.decode = [] {};
        rs.flush = [&](std::wstring* problem, uint64_t* own_epoch) {
            (void)problem;
            (void)own_epoch;
            FlushOutcome out = FlushOutcome::failed_unkept;
            const bool ok = w.non_ui_flush(a3, p, own3.token(), &out);
            if (out == FlushOutcome::deferred || out == FlushOutcome::expired) {
                throw std::runtime_error("current board flush deferred; recovery cancelled");
            }
            return ok;
        };
        rs.commit = [&](bool, const std::function<bool()>&) { ++recover_commits; };
        rs.apply = [&](const std::function<bool()>&) { ++recover_applies; };
        recover_transaction(rs);
    } catch (const std::runtime_error&) {
        recover_cancelled = true;
    }
    CHECK("S7: owner preflush Deferred cancels recover_transaction (no branch commit) and RAII releases owner",
          recover_cancelled && recover_commits == 0 && recover_applies == 0 &&
          !a3->pending.owner && w.gate.active_recovery_intents_for_path(p) == 0 &&
          w.gate.is_ticket_active(old_tid));

    w.drain(nullptr, nullptr);
    const auto rec_after = w.storage.read_id(L"doc-S7-seed");
    CHECK("S7: after owner RAII release, old queued job publishes N+1 cleanly",
          w.queue.empty() && !w.gate.is_ticket_active(old_tid) &&
          rec_after.revision == 2 && rec_after.payload == "S7-own-older-job");

    // 7d. Owner preflush CANNOT cross an existing Reading lease on P
    auto reader = w.add_doc(L"", L"", false);
    auto a4 = w.add_doc(L"", L"", false);
    LoadCompletion owner_load_during_read = LoadCompletion::ready;
    bool owner_commit_threw = false;
    w.during_read_hook = [&] {
        RecoveryOwner own4(a4->view(), [&](const std::function<void()>& f) { w.lock(f); },
                           [a4] { return a4->is_live(); }, &w.gate, a4->doc_key, p);
        a4->loading = true;
        owner_load_during_read = w.load(a4, p, own4.token());
        try {
            own4.begin_commit(p);
        } catch (const std::runtime_error&) {
            owner_commit_threw = true;
        }
        own4.cancel();
    };
    reader->loading = true;
    const auto rc = w.load(reader, p);
    w.during_read_hook = {};
    CHECK("S7: owner preflush and begin_commit cannot cross existing Reading lease",
          owner_load_during_read == LoadCompletion::deferred && !a4->loaded &&
          owner_commit_threw && rc == LoadCompletion::deferred &&
          w.gate.lease_state(p) == LoadLeaseState::idle);
}

// ---------------------------------------------------------------- Scenario 8
void test_8_a_cancel_and_close(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s8.sai2");
    auto a = w.add_doc(L"doc-A8", p, true);
    a->payload = "A8-v1";
    auto s = w.capture_slot(a, false, true);
    CHECK("S8: seed A8", w.run_writer(s.front()) == WriteResult::saved);

    auto owner = std::make_unique<RecoveryOwner>(
        a->view(), [&](const std::function<void()>& f) { w.lock(f); },
        [a] { return a->is_live(); }, &w.gate, a->doc_key, p);

    // request_recovery_cancel marks cancel=true but MUST NOT release RecoveryIntent early
    w.lock([&] { request_recovery_cancel(a->view()); });
    auto b = w.add_doc(L"", L"", false);
    b->loading = true;
    CHECK("S8: request_recovery_cancel keeps RecoveryIntent active; B still defers",
          a->pending.owner == owner->token() && a->pending.cancel &&
          w.gate.active_recovery_intents_for_path(p) == 1 &&
          w.load(b, p) == LoadCompletion::deferred && w.reads == 0);

    // Pending recovery last-view close plan: independent durable recovery copy, no guessed journal generation
    CloseState cs;
    cs.pending_recovery = true;
    cs.path_ok = true;
    cs.project = true;
    cs.same_binding = true;
    cs.loaded = true;
    cs.unsaved = true;
    cs.had_path = true;
    cs.revision = a->revision;
    const auto plan = plan_ui_close(cs);
    CHECK("S8: pending last-view close plans independent durable copy (no queue_commit/journal rev)",
          plan.action == CloseAction::unbound_recovery && plan.new_id &&
          plan.metadata_required && !plan.queue_commit && plan.journal_revision == 0);

    // Independent copy written cleanly without registering any associated ticket
    Job pending_copy;
    pending_copy.capture.id = L"independent-pending-close";
    pending_copy.capture.version = a->content + 1;
    pending_copy.immutable_payload = "A8-pending-close-bytes";
    pending_copy.journal = true;
    pending_copy.journal_revision = 1;
    CHECK("S8: independent pending close copy is durable with zero associated tickets",
          w.keep_job_on_disk(pending_copy, false, false) == Kept::durable &&
          w.gate.active_ticket_count() == 0);

    // Final owner settlement releases RecoveryIntent and lets B load Ready
    a->views = 0;
    a->live = false;
    owner->cancel();
    b->loading = true;
    CHECK("S8: after owner.cancel() settlement, B loads Ready",
          !a->pending.owner && w.gate.active_recovery_intents_for_path(p) == 0 &&
          w.load(b, p) == LoadCompletion::ready && b->loaded && b->payload == "A8-v1");
}

// ---------------------------------------------------------------- Scenario 9
void test_9_b_lifecycle_multiview_stale(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s9.sai2");
    const auto p2 = w.create_project("s9-p2.sai2");
    auto seed_doc = w.add_doc(L"doc-S9", p, true);
    seed_doc->payload = "S9-v1";
    auto s = w.capture_slot(seed_doc, false, true);
    CHECK("S9: seed P", w.run_writer(s.front()) == WriteResult::saved);
    seed_doc->views = 0;
    seed_doc->live = false;

    // 9a. B closes during Reading -> no_view and lease released
    auto b_close = w.add_doc(L"", L"", false);
    b_close->loading = true;
    w.during_read_hook = [&] {
        w.lock([&] {
            b_close->views = 0;
            b_close->live = false;
        });
    };
    const auto c_noview = w.load(b_close, p);
    w.during_read_hook = {};
    CHECK("S9: B closing during Reading returns no_view and releases lease",
          c_noview == LoadCompletion::no_view && !b_close->loaded && !b_close->loading &&
          w.gate.lease_state(p) == LoadLeaseState::idle);

    // 9b. B epoch advances during Reading -> expired without touching new epoch's loading/backoff/binding/lease
    auto b_exp = w.add_doc(L"", L"", false);
    b_exp->epoch = 5;
    b_exp->loading = true;
    LoadToken new_epoch_p2_token = 0;
    w.during_read_hook = [&] {
        w.lock([&] {
            ++b_exp->epoch;  // now 6
            b_exp->loading = true;
            b_exp->backoff.tries = 3;
            b_exp->backoff.at = 7777;
            b_exp->id = L"new-epoch-binding";
            new_epoch_p2_token = w.gate.reserve_load(p2, b_exp->doc_key);
        });
    };
    const auto c_exp = w.load(b_exp, p, {}, true, 5);
    w.during_read_hook = {};
    CHECK("S9: epoch bump during Reading returns expired and preserves new epoch state and new lease",
          c_exp == LoadCompletion::expired && !b_exp->loaded &&
          b_exp->loading && b_exp->epoch == 6 &&
          b_exp->backoff.tries == 3 && b_exp->backoff.at == 7777 &&
          b_exp->id == L"new-epoch-binding" &&
          w.gate.lease_state(p) == LoadLeaseState::idle &&
          w.gate.lease_view(p2).token == new_epoch_p2_token);
    w.lock([&] { w.gate.release_load(new_epoch_p2_token); });

    // Pre-reserve expected_epoch mismatch returns expired immediately without touching state
    const int reads_before_pre_exp = w.reads;
    const auto c_pre_exp = w.load(b_exp, p, {}, true, 5);
    CHECK("S9: expected_epoch mismatch before reserve returns expired immediately",
          c_pre_exp == LoadCompletion::expired && w.reads == reads_before_pre_exp &&
          b_exp->loading && b_exp->backoff.tries == 3);

    // 9c. Multi-view on same DocRefs shares single DocKey, never self-blocks, coalesced single load
    auto b_mv = w.add_doc(L"", p, false);
    b_mv->views = 2;
    b_mv->loading = true;
    b_mv->pending_rebind = true;
    b_mv->pending_rebind_path = p;
    const int reads_before_mv = w.reads;
    w.during_read_hook = [&] {
        w.lock([&] { --b_mv->views; });  // one view closes, second view still live!
    };
    const auto c_mv = w.load(b_mv, p);
    w.during_read_hook = {};
    CHECK("S9: multi-view DocRefs shares DocKey (no self-block) and completes single coalesced load",
          c_mv == LoadCompletion::ready && b_mv->loaded && b_mv->views == 1 &&
          (w.reads - reads_before_mv) == 1 && b_mv->payload == "S9-v1");
    b_mv->views = 0;
    b_mv->live = false;

    // 9d. Stale temporary Board after last view closed cannot register new associated JobTicket;
    // pre-close ticket can still settle.
    auto a_last = w.add_doc(L"doc-S9", p, true);
    a_last->revision = 1;
    a_last->payload = "S9-preclose-job";
    ++a_last->content;
    auto preclose = w.capture_slot(a_last, true, true);
    const TicketId preclose_tid = preclose.front().ticket_id;
    w.enqueue_slot(preclose);

    // Now close last view
    a_last->views = 0;
    a_last->live = false;
    a_last->payload = "S9-stale-temp-edit";
    ++a_last->content;
    const auto stale_slot = w.capture_slot(a_last, true, true);
    FlushOutcome stale_outcome = FlushOutcome::saved;
    std::wstring stale_kept_file;
    const bool stale_ok = w.non_ui_flush(a_last, p, {}, &stale_outcome, &stale_kept_file);
    CHECK("S9: stale temporary Board after last close registers no ticket and falls back to independent copy",
          stale_slot.empty() && !stale_ok && stale_outcome == FlushOutcome::failed_kept &&
          !stale_kept_file.empty() && fs::exists(fs::path(stale_kept_file)) &&
          w.gate.active_ticket_count() == 1 && w.gate.is_ticket_active(preclose_tid));

    w.drain(nullptr, nullptr);
    CHECK("S9: pre-close registered ticket still settles and retires cleanly",
          w.queue.empty() && !w.gate.is_ticket_active(preclose_tid) &&
          w.storage.read_id(L"doc-S9").payload == "S9-preclose-job");
}

// ---------------------------------------------------------------- Scenario 10
void test_10_path_conflict_domain(const fs::path& dir) {
    World w(dir);
    const auto p1 = w.create_project("s10-p1.sai2");
    const auto p2 = w.create_project("s10-p2.sai2");

    auto a1 = w.add_doc(L"doc-P1", p1, true);
    a1->payload = "P1-data";
    auto s1 = w.capture_slot(a1, false, true);
    CHECK("S10: seed P1", w.run_writer(s1.front()) == WriteResult::saved);

    auto a2 = w.add_doc(L"doc-P2", p2, true);
    a2->payload = "P2-data";
    auto s2 = w.capture_slot(a2, false, true);
    CHECK("S10: seed P2", w.run_writer(s2.front()) == WriteResult::saved);

    // 10a. Active Reading lease + ticket + intent on P1 MUST NOT block unrelated P2
    auto b1 = w.add_doc(L"", L"", false);
    auto b2 = w.add_doc(L"", L"", false);
    LoadCompletion b2_comp = LoadCompletion::deferred;
    bool p1_was_reading = false;
    bool in_p1_hook = false;
    w.during_read_hook = [&] {
        if (in_p1_hook) return;
        in_p1_hook = true;
        w.lock([&] { p1_was_reading = w.gate.is_reading(p1); });
        // Also add a ticket and recovery intent on P1 while P1 is Reading
        TicketId t_p1 = 0;
        w.lock([&] { t_p1 = w.gate.register_ticket(a1->doc_key, p1, a1->identity, a1->id, 99, false); });
        RecoveryOwner ro_p1(a1->view(), [&](const std::function<void()>& f) { w.lock(f); },
                            [a1] { return a1->is_live(); }, &w.gate, a1->doc_key, p1);
        b2->loading = true;
        b2_comp = w.load(b2, p2);
        ro_p1.cancel();
        w.lock([&] { w.gate.retire_ticket(t_p1); });
    };
    b1->loading = true;
    (void)w.load(b1, p1);
    w.during_read_hook = {};
    CHECK("S10: unrelated P2 loads Ready even while P1 has Reading lease, ticket, and RecoveryIntent",
          p1_was_reading && b2_comp == LoadCompletion::ready && b2->loaded && b2->payload == "P2-data");

    // 10b. Case-insensitive and slash-normalized canonical path conflict domain
    CHECK("S10: normalize_path_key is case-insensitive and slash-normalized",
          normalize_path_key(L"C:\\Art\\Work\\A.SAI2") == normalize_path_key(L"c:/art/work/a.sai2") &&
          normalize_path_key(L"C:\\Art\\") == normalize_path_key(L"c:/art") &&
          normalize_path_key(L"C:\\") == L"c:\\");

    ProjectGate case_gate;
    const DocKey dk1 = next_doc_key();
    const DocKey dk2 = next_doc_key();
    const TicketId ct = case_gate.register_ticket(dk1, L"C:\\Art\\CaseDoc.SAI2", L"id-1", L"rec-1", 1, false);
    const LoadToken ltok = case_gate.reserve_load(L"c:/art/casedoc.sai2", dk2);
    CHECK("S10: mixed-case same path shares ticket conflict domain and blocks seal_load",
          case_gate.active_tickets_for_path(L"c:/art/casedoc.sai2") == 1 &&
          ltok != 0 && !case_gate.seal_load(L"c:\\art\\CASEDOC.sai2", ltok, dk2, {}, false, {}));
    case_gate.retire_ticket(ct);

    const auto owner_tok = std::make_shared<RecoveryTag>();
    const uint64_t ci = case_gate.register_recovery_intent(dk1, owner_tok, L"C:\\Art\\CaseDoc.SAI2");
    const LoadToken ltok2 = case_gate.reserve_load(L"c:/art/casedoc.sai2", dk2);
    CHECK("S10: mixed-case same path shares RecoveryIntent conflict domain",
          ltok2 != 0 && !case_gate.seal_load(L"c:/art/casedoc.sai2", ltok2, dk2, {}, false, {}));
    case_gate.release_recovery_intent(ci);

    // 10c. Different identity on the SAME canonical path NEVER bypasses the barrier
    TicketId diff_id_ticket = 0;
    w.lock([&] {
        diff_id_ticket = w.gate.register_ticket(a1->doc_key, p1, L"completely-different-dev:999999", a1->id, 10, false);
    });
    auto b3 = w.add_doc(L"", L"", false);
    b3->loading = true;
    const int reads_before_id = w.reads;
    CHECK("S10: different file identity on same canonical path cannot bypass barrier",
          w.load(b3, p1) == LoadCompletion::deferred && w.reads == reads_before_id && !b3->loaded);
    w.lock([&] { w.gate.retire_ticket(diff_id_ticket); });
}

// ---------------------------------------------------------------- Scenario 11
void test_11_cas_identity_and_edited(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s11.sai2");
    auto a = w.add_doc(L"doc-A11", p, true);
    a->payload = "A11-v1";
    auto s = w.capture_slot(a, false, true);
    CHECK("S11: seed A11", w.run_writer(s.front()) == WriteResult::saved);

    // 11a. verify_identity returning false refuses Ready
    auto b = w.add_doc(L"", L"", false);
    b->loading = true;
    w.verify_identity_hook = [] { return false; };
    const auto c_vid = w.load(b, p);
    w.verify_identity_hook = {};
    CHECK("S11: verify_identity failure refuses Ready and releases lease",
          c_vid == LoadCompletion::read_failed && !b->loaded && !b->loading &&
          b->backoff.tries == 1 && w.gate.lease_state(p) == LoadLeaseState::idle);

    // 11b. Record identity != target identity refuses Ready (exercises refcore built-in check)
    w.verify_identity_hook = [] { return true; };
    w.override_read_hook = [&](FileRecord& rec, FileRecord& tgt, LoadResult& res) {
        tgt = w.storage.resolve(p);
        rec = tgt;
        rec.identity = L"mismatched-record-identity";
        res = LoadResult::ok;
    };
    b->loading = true;
    const auto c_rec_id = w.load(b, p);
    w.override_read_hook = {};
    w.verify_identity_hook = {};
    CHECK("S11: record/target identity mismatch refuses Ready",
          c_rec_id == LoadCompletion::read_failed && !b->loaded && !b->loading &&
          w.gate.lease_state(p) == LoadLeaseState::idle);

    // 11c. External concurrent write after B loads Ready is caught by storage CAS and sets blocked=true
    b->loading = true;
    CHECK("S11: B loads Ready cleanly", w.load(b, p) == LoadCompletion::ready && b->loaded && b->revision == 1);
    w.storage.external_commit(b->id, p, "external-writer-v2");
    b->payload = "B-overwrite-attempt";
    ++b->content;
    auto bslot = w.capture_slot(b, false, true);
    const auto ext_res = w.run_writer(bslot.front());
    CHECK("S11: external concurrent write triggers real CAS failure and blocks B",
          ext_res == WriteResult::failed && b->blocked &&
          w.storage.read_id(b->id).revision == 2 && w.storage.read_id(b->id).payload == "external-writer-v2");
    w.lock([&] { w.gate.retire_ticket(bslot.front().ticket_id); });

    // 11d. User edit during Reading returns LoadCompletion::edited, blocked=true, and NEVER loaded=true
    auto b_edit = w.add_doc(L"", L"", false);
    b_edit->loading = true;
    b_edit->payload = "initial-empty";
    w.during_read_hook = [&] {
        w.lock([&] {
            ++b_edit->content;
            b_edit->payload = "user-partial-edit-during-read";
        });
    };
    const auto c_edited = w.load(b_edit, p);
    w.during_read_hook = {};
    CHECK("S11: edit during Reading returns edited, sets blocked=true, keeps loaded=false and preserves user edit",
          c_edited == LoadCompletion::edited && b_edit->blocked && !b_edit->loaded && !b_edit->loading &&
          b_edit->payload == "user-partial-edit-during-read" && w.gate.lease_state(p) == LoadLeaseState::idle);
}

// ---------------------------------------------------------------- Scenario 12
void test_12_non_ui_flush_semantics(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s12.sai2");
    auto a = w.add_doc(L"doc-A12", p, true);
    a->payload = "A12-v1";
    auto s = w.capture_slot(a, false, true);
    CHECK("S12: seed A12", w.run_writer(s.front()) == WriteResult::saved);

    // Keep A dirty so B's non-UI flush defers
    a->payload = "A12-v2-dirty";
    ++a->content;

    auto b = w.add_doc(L"", L"", false);
    b->payload = "B-unsaved-partial";
    ++b->content;
    const int writers_before = w.writer_runs;

    for (int i = 0; i < LOAD_FAST_TRIES; ++i) {
        w.clock_ms += 500;
        FlushOutcome out = FlushOutcome::saved;
        std::wstring kept;
        const bool ok = w.non_ui_flush(b, p, {}, &out, &kept);
        if (i == 0) {
            CHECK("S12: first deferred non-UI flush preserves live edit independently and never enters writer",
                  !ok && out == FlushOutcome::deferred && !kept.empty() && fs::exists(fs::path(kept)) &&
                  w.writer_runs == writers_before && w.reads == 0 && !b->loaded);
        }
    }
    const uint32_t last_at = b->backoff.at;
    CHECK("S12: 6 deferred non-UI flushes enter 10s patience window",
          b->backoff.tries == LOAD_FAST_TRIES && w.waiting_notices == 1 && !load_due(b->backoff, w.clock_ms + 5000));

    // Repeated non-UI flush before load_due expires MUST NOT re-read, MUST NOT alter backoff, MUST NOT write
    w.clock_ms += 5000;
    FlushOutcome not_due_out = FlushOutcome::saved;
    const bool not_due_ok = w.non_ui_flush(b, p, {}, &not_due_out);
    CHECK("S12: non-UI flush respects load_due (no re-read, no extra backoff mutation, no writer)",
          !not_due_ok && not_due_out == FlushOutcome::deferred &&
          w.reads == 0 && w.writer_runs == writers_before &&
          b->backoff.tries == LOAD_FAST_TRIES && b->backoff.at == last_at && w.waiting_notices == 1);

    // Save A so barrier clears, then test Expired outcome on non-UI flush
    auto a_save = w.capture_slot(a, false, true);
    CHECK("S12: A saves dirty v2", w.run_writer(a_save.front()) == WriteResult::saved);

    w.clock_ms = last_at + LOAD_PATIENCE_MS;
    b->saved = b->content;
    const int writers_before_exp = w.writer_runs;
    w.during_read_hook = [&] {
        w.lock([&] { ++b->epoch; });
    };
    FlushOutcome exp_out = FlushOutcome::saved;
    const bool exp_ok = w.non_ui_flush(b, p, {}, &exp_out);
    w.during_read_hook = {};
    CHECK("S12: non-UI flush receiving Expired does not proceed to writer",
          !exp_ok && exp_out == FlushOutcome::expired && !b->loaded && w.writer_runs == writers_before_exp);

    // Final due non-UI flush loads Ready and succeeds cleanly
    b->loading = false;
    load_retry_requested(b->backoff);
    FlushOutcome ok_out = FlushOutcome::failed_unkept;
    const bool final_ok = w.non_ui_flush(b, p, {}, &ok_out);
    CHECK("S12: cleared barrier + due non-UI flush loads N+1 and succeeds",
          final_ok && ok_out == FlushOutcome::saved && b->loaded && b->payload == "A12-v2-dirty");
}

// ---------------------------------------------------------------- Scenario 13
// Audit convergence regressions:
// (a) Unloaded blocked board RecoveryOwner commit/cancel isolation (P0-1 + P1-1)
// (b) LiveProducerView::path_ptr zero-allocation normalized matching in seal & finalize (P1-2)
void test_13_audit_convergence_regressions(const fs::path& dir) {
    World w(dir);
    const auto p = w.create_project("s13.sai2");
    auto seed_doc = w.add_doc(L"doc-S13-seed", p, true);
    seed_doc->payload = "S13-seed-v1";
    auto s = w.capture_slot(seed_doc, false, true);
    CHECK("S13: seed P", w.run_writer(s.front()) == WriteResult::saved);
    seed_doc->views = 0;
    seed_doc->live = false;

    // 13a. Unloaded blocked board: published(..., canonical_p, settle_on_cancel=false)
    //      followed by cancel() MUST NOT clear blocked or write a half-bound path.
    auto u = w.add_doc(L"", L"", false);
    u->loaded = false;
    u->blocked = true;
    u->content = 3;
    u->saved = 0;
    u->payload = "partial-blocked-edit";
    const std::wstring p_ident = w.storage.identity(p);

    {
        RecoveryOwner owner1(
            u->view(), [&](const std::function<void()>& f) { w.lock(f); },
            [u] { return u->is_live(); }, &w.gate, u->doc_key, p);
        owner1.begin_commit(p);
        WriteCapture wc1{L"doc-S13-branch-1", p, p_ident, L"doc-S13-seed", 3, 0, false};
        auto c1 = w.storage.commit(wc1, "recovered-branch-1", [] { return true; });
        owner1.published(std::move(c1), p, /*settle_on_cancel=*/false);
        owner1.cancel();
    }
    CHECK("S13: unloaded blocked board cancel with settle_on_cancel=false keeps blocked and empty path",
          u->blocked && u->path.empty() && u->id.empty() && u->revision == 0 &&
          !u->loaded && !u->force && !u->pending.owner &&
          w.gate.active_recovery_intents_for_path(p) == 0);

    // Second recovery attempt succeeds with apply(): binds canonical path, revision, clears blocked.
    {
        RecoveryOwner owner2(
            u->view(), [&](const std::function<void()>& f) { w.lock(f); },
            [u] { return u->is_live(); }, &w.gate, u->doc_key, p);
        owner2.begin_commit(p);
        WriteCapture wc2{L"doc-S13-branch-2", p, p_ident, L"doc-S13-branch-1", 3, 0, false};
        auto c2 = w.storage.commit(wc2, "recovered-branch-2", [] { return true; });
        const uint64_t c2_rev = c2.revision;
        owner2.published(std::move(c2), p, /*settle_on_cancel=*/false);
        owner2.apply([] { return true; }, [&] {
            u->payload = "recovered-branch-2";
            ++u->content;
            u->saved = u->content;
            ++u->epoch;
            u->loaded = true;
        });
        CHECK("S13: unloaded blocked board apply binds canonical path, revision and clears blocked",
              u->path == p && u->id == L"doc-S13-branch-2" && u->supersedes == L"doc-S13-branch-1" &&
              u->revision == c2_rev && !u->blocked && u->loaded && !u->pending.owner &&
              w.gate.active_recovery_intents_for_path(p) == 0);
    }
    u->views = 0;
    u->live = false;

    // 13b. LiveProducerView::path_ptr zero-alloc normalized matching across seal_load & finalize_load.
    // Build a raw mixed-case, mixed-slash, trailing-separator path equivalent to canonical `p`.
    std::wstring raw_mixed = p;
    bool flip_sep = false;
    for (wchar_t& ch : raw_mixed) {
        if (ch == L'/' || ch == L'\\') {
            ch = flip_sep ? L'\\' : L'/';
            flip_sep = !flip_sep;
        } else if (ch >= L'a' && ch <= L'z') {
            ch = static_cast<wchar_t>(ch - L'a' + L'A');
        }
    }
    raw_mixed += L"//\\";
    CHECK("S13: synthetic mixed-case slash trailing-sep path normalizes identically to canonical P",
          raw_mixed != p && normalize_path_key(raw_mixed) == normalize_path_key(p));

    const DocKey foreign_key = next_doc_key();
    bool foreign_dirty = true;
    auto run_barrier_with_path_ptr = [&](const std::shared_ptr<Doc>& b,
                                         const std::function<void()>& on_read) -> LoadCompletion {
        FileRecord rec, tgt;
        LoadResult res = LoadResult::missing;
        bool migrated = false;
        std::wstring err, hint;
        std::string prepared_payload;

        LoadTarget lt;
        lt.gate = &w.gate;
        lt.doc_key = b->doc_key;
        lt.canonical_path = p;
        lt.project = true;

        LoadStateView sv{b->view(), b->loading, b->loaded, b->held, b->observed, b->untitled, b->backoff};
        LoadDataView dv{
            {rec.id, rec.path, rec.identity, rec.supersedes, rec.revision},
            {tgt.id, tgt.path, tgt.identity, tgt.supersedes, tgt.revision},
            res, migrated, err, hint};

        BarrierLoadSteps ops;
        ops.locked = [&](const std::function<void()>& f) { w.lock(f); };
        ops.settle = [](uint64_t) {};
        ops.for_each_live_producer = [&](const LiveProducerVisitor& visit) {
            LiveProducerView v;
            v.doc_key = foreign_key;
            v.path_key.clear();       // intentionally empty: force path_ptr matching
            v.path_ptr = &raw_mixed;  // borrowed raw mixed-case/slash/trailing-sep pointer
            v.live = true;
            v.loaded = true;
            v.blocked = false;
            v.content = foreign_dirty ? 2 : 1;
            v.saved = 1;
            visit(v);
        };
        ops.read = [&](bool first_save) {
            ++w.reads;
            if (on_read) on_read();
            tgt = w.storage.resolve(p);
            if (!first_save) rec = tgt;
            res = rec.id.empty() ? LoadResult::missing : LoadResult::ok;
        };
        ops.find_recovery = [] {};
        ops.verify_identity = [] { return true; };
        ops.prepare_apply = [&](bool, LoadResult r) {
            if (r == LoadResult::ok) prepared_payload = rec.payload;
            return true;
        };
        ops.live = [&] { return b->is_live(); };
        ops.now = [&] { return w.clock_ms; };
        ops.install_prepared_locked = [&] {
            b->payload.swap(prepared_payload);
            return size_t(1);
        };
        return load_with_barrier(lt, sv, dv, ops);
    };

    auto b_ptr = w.add_doc(L"", L"", false);
    const int reads_before_seal = w.reads;
    b_ptr->loading = true;
    foreign_dirty = true;
    const auto c_seal_ptr = run_barrier_with_path_ptr(b_ptr, {});
    CHECK("S13: path_ptr-only foreign dirty producer blocks seal_load (Deferred, zero reads)",
          c_seal_ptr == LoadCompletion::deferred && w.reads == reads_before_seal &&
          !b_ptr->loaded && w.gate.lease_state(p) == LoadLeaseState::idle);

    // Clean at seal -> enters Reading -> becomes dirty via path_ptr during read -> finalize_load defers!
    foreign_dirty = false;
    bool saw_reading = false;
    b_ptr->loading = true;
    const auto c_fin_ptr = run_barrier_with_path_ptr(b_ptr, [&] {
        w.lock([&] { saw_reading = w.gate.is_reading(p); });
        foreign_dirty = true;
    });
    CHECK("S13: path_ptr-only foreign dirty producer emerging during Reading blocks finalize_load (Deferred)",
          saw_reading && c_fin_ptr == LoadCompletion::deferred && !b_ptr->loaded &&
          b_ptr->payload.empty() && w.gate.lease_state(p) == LoadLeaseState::idle);

    // Direct Windows-style mixed-case + trailing-separator check via ProjectGate seal_load & can_finalize_load
    ProjectGate pg;
    const DocKey dk_load = next_doc_key();
    const DocKey dk_prod = next_doc_key();
    const std::wstring win_canon = L"c:\\art\\sub\\doc.sai2";
    const std::wstring win_raw_mixed = L"C:/Art/Sub/DOC.SAI2\\\\/";
    const std::wstring win_other = L"C:/Art/Sub/OTHER.SAI2";
    bool win_dirty = true;
    auto enum_win = [&](const LiveProducerVisitor& visit) {
        LiveProducerView v;
        v.doc_key = dk_prod;
        v.path_ptr = &win_raw_mixed;
        v.live = true;
        v.loaded = true;
        v.blocked = false;
        v.content = win_dirty ? 5 : 1;
        v.saved = 1;
        visit(v);
    };
    auto enum_other = [&](const LiveProducerVisitor& visit) {
        LiveProducerView v;
        v.doc_key = dk_prod;
        v.path_ptr = &win_other;
        v.live = true;
        v.loaded = true;
        v.blocked = false;
        v.content = 5;
        v.saved = 1;
        visit(v);
    };
    const LoadToken t_seal = pg.reserve_load(win_canon, dk_load);
    const bool seal_rejected = (t_seal != 0) && !pg.seal_load(win_canon, t_seal, dk_load, {}, false, enum_win);

    win_dirty = false;
    const LoadToken t_fin = pg.reserve_load(win_canon, dk_load);
    const bool sealed_ok = (t_fin != 0) && pg.seal_load(win_canon, t_fin, dk_load, {}, false, enum_win);
    win_dirty = true;
    const bool fin_rejected = sealed_ok && !pg.can_finalize_load(win_canon, t_fin, dk_load, {}, false, enum_win);
    const bool fin_key_rejected = sealed_ok && !pg.can_finalize_load_key(win_canon, t_fin, dk_load, {}, false, enum_win);
    const bool other_no_false_pos = !pg.has_foreign_dirty_producer(win_canon, dk_load, enum_other);
    pg.release_load(t_fin);
    CHECK("S13: ProjectGate path_ptr zero-alloc matching covers Windows mixed-case/trailing-sep seal & finalize without false positives",
          seal_rejected && sealed_ok && fin_rejected && fin_key_rejected && other_no_false_pos);
}

}  // namespace

int main() {
    const char* scratch = std::getenv("REFBOARD_MAC_SCRATCH");
    if (!scratch || !*scratch) {
        std::fprintf(stderr, "REFBOARD_MAC_SCRATCH is required\n");
        return 80;
    }
    const fs::path base(scratch);
    try {
        test_1_cross_doc_main_chain(base / "case_01");
        test_2_live_dirty_producer(base / "case_02");
        test_3_invalidation_and_finite_cut(base / "case_03");
        test_4_spliced_and_active_writer(base / "case_04");
        test_5_reading_blocks_writers(base / "case_05");
        test_6_retirement_and_exception_raii(base / "case_06");
        test_7_owner_preflush(base / "case_07");
        test_8_a_cancel_and_close(base / "case_08");
        test_9_b_lifecycle_multiview_stale(base / "case_09");
        test_10_path_conflict_domain(base / "case_10");
        test_11_cas_identity_and_edited(base / "case_11");
        test_12_non_ui_flush_semantics(base / "case_12");
        test_13_audit_convergence_regressions(base / "case_13");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "UNEXPECTED %s\n", e.what());
        return 90;
    }
    return DONE();
}
