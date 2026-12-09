// Cross-DocRefs load barrier tracer (updated to the shared ProjectGate / load_with_barrier
// workflow called by Windows finish_load). The frozen pre-fix RED/characterization copy
// remains untouched under history/mechanical-load-red/.
#include "refcore.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
#include <sys/stat.h>

using namespace refcore;
namespace fs = std::filesystem;

static std::string narrow(const std::wstring& s) {
    return std::string(s.begin(), s.end());  // fixture paths/IDs are ASCII
}

static std::wstring wide(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

struct FileRecord {
    std::wstring id, path, identity, supersedes;
    uint64_t revision = 0;
    std::string payload;
};

// Only a platform storage primitive: actual files, verified fixture identity, one-shot I/O fault,
// CAS and record read/write. No owner/queue/load admission or live settlement is implemented here.
struct FileStorage {
    fs::path root, project;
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
        std::ofstream out(temp);
        out << next << '\n'
            << std::quoted(narrow(j.id)) << ' '
            << std::quoted(narrow(j.path)) << ' '
            << std::quoted(narrow(j.identity)) << ' '
            << std::quoted(narrow(j.supersedes)) << ' '
            << std::quoted(payload) << '\n';
        out.close();
        if (!out) throw std::runtime_error("fixture write failure");
        fs::rename(temp, root / (narrow(j.id) + ".record"));
        std::cout << "STORAGE_COMMIT " << old.revision << " -> " << next << " payload=" << payload << '\n';
        return {j.id, j.identity, j.supersedes, next};
    }
};

struct Doc {
    DocKey doc_key = next_doc_key();
    std::wstring id, path, identity, supersedes, error;
    uint64_t revision = 0, content = 0, saved = 0, final_version = 0, epoch = 0;
    bool blocked = false, force = false, needs = false, notified = false;
    bool live = true, loading = false, loaded = false, held = false, observed = true, untitled = false;
    bool pending_rebind = false;
    std::wstring pending_rebind_path;
    PendingRecovery pending;
    LoadBackoff backoff;
    std::string payload;

    PersistenceView view() {
        return {id, path, identity, supersedes, error, revision, content, saved, final_version, epoch,
                blocked, force, needs, notified, &pending};
    }
};

struct Job {
    std::shared_ptr<Doc> doc;
    WriteCapture capture;
    TicketId ticket_id = 0;
    uint64_t ticket_seq = 0;
    std::string immutable_payload, encoded;
};

struct Scenario {
    FileStorage storage;
    std::recursive_mutex state;  // S (mirrors boards_lock)
    std::mutex writer;           // W (mirrors write_lock)
    std::mutex queue_serial;     // R (mirrors retry_run)
    ProjectGate gate;            // protected by S
    std::list<Job> queue;        // protected by S (mirrors retries)
    std::vector<std::shared_ptr<Doc>> docs;
    uint32_t clock_ms = 1000;
    int failures = 0, reads = 0;
    WriteResult last_queue_result = WriteResult::failed;

    void lock(const std::function<void()>& fn) {
        std::lock_guard<std::recursive_mutex> g(state);
        fn();
    }

    void check(const char* text, bool ok) {
        std::cout << (ok ? "PASS " : "FAIL ") << text << '\n';
        failures += !ok;
    }

    void enumerate_live_producers_locked(const LiveProducerVisitor& visit) const {
        for (const auto& d : docs) {
            if (!d || !d->live) continue;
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

    std::list<Job> capture_slot(const std::shared_ptr<Doc>& d, bool final_save) {
        std::list<Job> slot(1);
        lock([&] {
            Job& j = slot.front();
            j.doc = d;
            j.capture = capture_writer(d->view(), [&](const std::wstring& p) { return storage.identity(p); });
            j.immutable_payload = d->payload;
            if (!j.capture.path.empty()) {
                j.ticket_id = gate.register_ticket(
                    d->doc_key, j.capture.path, j.capture.identity, j.capture.id,
                    j.capture.version, final_save, final_save ? d->final_version : 0, &j.ticket_seq);
            }
        });
        return slot;
    }

    WriteResult run(Job& j, bool final_save = true) {
        std::lock_guard<std::mutex> w(writer);
        auto v = j.doc->view();
        WriterOps ops;
        ops.locked = [&](const std::function<void()>& f) { lock(f); };
        ops.keep_obsolete = [] { return false; };
        ops.prepare = [&] { j.encoded = j.immutable_payload; };
        ops.commit = [&](const std::function<bool()>& valid) {
            return storage.commit(j.capture, j.encoded, valid);
        };
        ops.saved_platform = [] {};
        ops.failed_platform = [&](const std::exception& e) { j.doc->error = wide(e.what()); };
        const WriterGate wgate{&gate, j.doc ? j.doc->doc_key : 0, j.capture.path, j.ticket_id};
        return normal_write(&v, {j.capture.id, j.capture.expected, j.capture.version}, final_save, ops, {}, wgate);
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
                last_queue_result = run(j, true);
                return last_queue_result;
            },
            [](Job&) { return false; },
            [&](const Job& j) {
                bool b = false;
                lock([&] { b = j.doc && j.doc->blocked; });
                return b;
            },
            [&](const Job& j) {
                if (j.ticket_id != 0) lock([&] { gate.retire_ticket(j.ticket_id); });
            });
    }

    LoadCompletion load(const std::shared_ptr<Doc>& b, const std::wstring& path) {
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

        LoadStateView view{b->view(), b->loading, b->loaded, b->held, b->observed, b->untitled, b->backoff};
        LoadDataView data{
            {record.id, record.path, record.identity, record.supersedes, record.revision},
            {target_rec.id, target_rec.path, target_rec.identity, target_rec.supersedes, target_rec.revision},
            result, migrated, error, hint};

        BarrierLoadSteps ops;
        ops.locked = [&](const std::function<void()>& f) { lock(f); };
        ops.settle = [&](uint64_t cutoff_seq) { drain(&canon, b.get(), cutoff_seq); };
        ops.for_each_live_producer = [&](const LiveProducerVisitor& visit) {
            enumerate_live_producers_locked(visit);
        };
        ops.read = [&](bool first_save) {
            ++reads;
            target_rec = storage.resolve(canon);
            if (!first_save) record = target_rec;
            result = record.id.empty() ? LoadResult::missing : LoadResult::ok;
            std::cout << "STORAGE_READ revision=" << record.revision << " payload=" << record.payload << '\n';
        };
        ops.find_recovery = [] {};
        ops.verify_identity = [&] {
            if (!record.id.empty() && !record.identity.empty()) {
                return storage.identity(canon) == record.identity;
            }
            return true;
        };
        ops.prepare_apply = [&](bool /*first_save*/, LoadResult r) {
            if (r == LoadResult::ok) prepared_payload = record.payload;
            return true;
        };
        ops.live = [&] { return b->live; };
        ops.now = [&] { return clock_ms; };
        ops.new_id = [] {
            throw std::runtime_error("unexpected missing-binding branch");
            return std::wstring();
        };
        ops.install_missing_binding_locked = [] {
            throw std::runtime_error("unexpected unbound fixture load");
        };
        ops.install_prepared_locked = [&] {
            b->payload.swap(prepared_payload);
            return size_t(1);
        };
        ops.damaged = [] {};
        ops.notify_waiting = [] {};
        ops.saved_platform = [] {};
        ops.migrated_platform = [](uint32_t) {};
        ops.notify_recovery = [] {};
        ops.changed = [] {};
        ops.post_init = [] {};

        return load_with_barrier(lt, view, data, ops);  // EXACT same production workflow called by Windows finish_load
    }

    int execute(bool characterization) {
        std::ofstream(storage.project) << "synthetic project file\n";
        const auto p = storage.canonical(storage.project.wstring());

        auto a = std::make_shared<Doc>();
        a->id = L"doc-A";
        a->path = p;
        a->identity = storage.identity(p);
        a->loaded = true;
        a->payload = "A-initial";
        lock([&] { docs.push_back(a); });

        auto seed = capture_slot(a, true);
        check("setup: initial real shared writer commits", run(seed.front()) == WriteResult::saved);
        const auto n = storage.read_id(a->id).revision;

        // A real edit event: version advances, never a hand-assigned generation.
        a->payload = "A-latest-unsaved";
        ++a->content;
        auto job_slot = capture_slot(a, true);
        const TicketId a_tid = job_slot.front().ticket_id;
        storage.fail_next = true;
        check("setup: I/O-failed immutable A job is not CAS-blocked",
              run(job_slot.front()) == WriteResult::failed && !a->blocked &&
              a->content != a->saved && gate.is_ticket_active(a_tid));
        lock([&] { queue.splice(queue.end(), job_slot); });

        auto owner = std::make_unique<RecoveryOwner>(
            a->view(), [&](const std::function<void()>& f) { lock(f); },
            [a] { return a->live; }, &gate, a->doc_key, p);

        auto b = std::make_shared<Doc>();
        b->loading = true;  // worker starts a distinct DocRefs' load, no binding/generation assigned
        lock([&] { docs.push_back(b); });

        const auto completion = load(b, p);
        const auto b_at_load = b->revision;
        const auto pending_count = queue.size();
        const bool wrongly_ready =
            completion == LoadCompletion::ready && b->loaded && reads == 1 &&
            b_at_load == n && pending_count == 1 && last_queue_result == WriteResult::deferred;
        const bool properly_deferred =
            completion == LoadCompletion::deferred && !b->loaded && !b->loading &&
            reads == 0 && pending_count == 1 && b->backoff.tries == 1 &&
            gate.active_tickets_for_path(p) == 1;
        std::cout << "TRACE B_READY=" << (completion == LoadCompletion::ready)
                  << " B_DEFERRED=" << (completion == LoadCompletion::deferred)
                  << " B_loaded=" << b->loaded
                  << " B_revision=" << b_at_load
                  << " A_pending_jobs=" << pending_count
                  << " read_calls=" << reads << '\n';
        // Note: on fixed work/, both --red and --characterization reflect the post-fix barrier behavior;
        // the frozen pre-fix RED/characterization baseline lives untouched in history/mechanical-load-red/.
        check(characterization ? "post-fix fact: B defers with zero reads while old A publication remains"
                               : "barrier: B must not read/Ready while old A publication remains",
              !wrongly_ready && properly_deferred);

        owner->cancel();
        check("setup: A cancels before any recovery commit",
              !a->pending.owner && a->revision == n && gate.active_recovery_intents_for_path(p) == 0);

        drain(nullptr, nullptr);
        const auto later = storage.read_id(a->id);
        check("setup: same parked A job actually publishes N+1",
              queue.empty() && last_queue_result == WriteResult::saved &&
              later.revision == n + 1 && later.payload == "A-latest-unsaved" &&
              gate.active_tickets_for_path(p) == 0);

        // Controlled clock reaches next load_due; B retries via the exact same load_with_barrier entry.
        clock_ms += 500;
        const bool due_now = load_due(b->backoff, clock_ms);
        b->loading = true;
        const auto retry_completion = load(b, p);
        check("barrier: after A settles, B retries at load_due and loads N+1",
              due_now && retry_completion == LoadCompletion::ready && b->loaded &&
              reads == 1 && b->revision == n + 1 && b->payload == "A-latest-unsaved" &&
              b->backoff.tries == 0);

        b->payload = "B-edit-based-on-" + b->payload;
        ++b->content;
        auto bj = capture_slot(b, true);
        const auto saved = run(bj.front());
        const auto final_disk = storage.read_id(a->id);
        std::cout << "TRACE B_SAVE=" << (saved == WriteResult::saved)
                  << " B_blocked=" << b->blocked
                  << " B_revision=" << b->revision
                  << " disk_revision=" << final_disk.revision << '\n';
        const bool cas_failed =
            saved == WriteResult::failed && b->blocked && b->revision == n && final_disk.revision == n + 1;
        check(characterization ? "post-fix fact: loaded B next save commits N+2 without CAS failure"
                               : "barrier: loaded B next save must not be CAS-blocked by old A job",
              !cas_failed && saved == WriteResult::saved && !b->blocked &&
              b->revision == n + 2 && final_disk.revision == n + 2);
        check("barrier: committed N+2 preserves latest A bytes inside B's edit",
              final_disk.payload == "B-edit-based-on-A-latest-unsaved");
        return failures ? 1 : 0;
    }
};

int main(int argc, char** argv) {
    try {
        if (argc != 2) return 80;
        const std::string mode = argv[1];
        if (mode != "--characterization" && mode != "--red") return 81;
        const char* scratch = std::getenv("REFBOARD_MAC_SCRATCH");
        if (!scratch || !*scratch) return 82;
        Scenario s;
        s.storage.root = scratch;
        s.storage.project = s.storage.root / "synthetic.sai2";
        return s.execute(mode == "--characterization");
    } catch (const std::exception& e) {
        std::cerr << "UNEXPECTED " << e.what() << '\n';
        return 90;
    }
}
