// See refcore.h. Standard C++17 only: compiled into the Windows DLL and into the Mac native tests.
#include "refcore.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwctype>
#include <stdexcept>
#include <utility>

namespace refcore {

// ---------------------------------------------------------------- R2
bool sane(const Entry& e) {
    return std::isfinite(e.x) && std::isfinite(e.y) && std::isfinite(e.scale) && std::isfinite(e.e.rot) && std::abs(e.x) < 1e8 && std::abs(e.y) < 1e8 &&
           e.scale < 1e5 && (e.scale <= 0 || e.scale > 1e-5);
}

Rows read_record(uint64_t at, Entry& e, ParseBudget& budget, const RecordSource& source, uint64_t* next) {
    uint64_t n = 0, data = 0;
    if (!source.header(at, &e.name, &n, &data)) return Rows::invalid;
    if (budget.total > budget.limit || n > budget.limit - budget.total) return Rows::invalid;
    if (n > SIZE_MAX || (budget.admit && !budget.admit(budget.total + n))) return Rows::resource;
    // Mutable only while filled. The immutable encoding and its admission live through decode
    // and RefImage/history; duplicate rows copy only this shared owner.
    auto bytes = std::shared_ptr<Bytes>(new Bytes(size_t(n)), [hold=budget.reservation](Bytes* p){ delete p; });
    budget.total += n;
    *next = data + n;
    if (!source.fill(data, bytes->data(), size_t(n))) return Rows::invalid;
    e.bytes = std::move(bytes);
    return Rows::ok;
}

Rows read_rows(const Bytes& tb, uint32_t row_size, uint32_t version, ParseBudget& budget, std::vector<Entry>* entries,
               const RecordSource& source) {
    uint32_t count;
    memcpy(&count, &tb[8], 4);
    for (uint32_t i = 0; i < count; ++i) {
        Entry e;
        const uint8_t* row = &tb[12 + size_t(i) * row_size];
        memcpy(&e.x, row, 8); memcpy(&e.y, row + 8, 8); memcpy(&e.scale, row + 16, 8); memcpy(&e.record, row + 24, 8);
        if (version >= 4) {
            memcpy(&e.e.rot, row + 32, 8); memcpy(e.e.crop, row + 40, 16);
            memcpy(&e.e.flags, row + 56, 4); memcpy(&e.e.opacity, row + 60, 4);
        }
        if (!sane(e) || e.record < HEADER) return Rows::invalid;
        // Refs sharing one image (pasted twice) read it once.
        auto same = std::find_if(entries->begin(), entries->end(), [&](const Entry& o) { return o.record == e.record; });
        uint64_t next;
        if (same != entries->end()) {
            e.name = same->name;
            e.bytes = same->bytes;
        } else {
            const Rows r = read_record(e.record, e, budget, source, &next);
            if (r != Rows::ok) return r;
        }
        entries->push_back(std::move(e));
    }
    return Rows::ok;
}

// ---------------------------------------------------------------- R8
bool load_due(const LoadBackoff& b, uint32_t now) {
    return b.tries < LOAD_FAST_TRIES || uint32_t(now - b.at) >= LOAD_PATIENCE_MS;
}
bool load_failed(LoadBackoff& b, LoadResult r, uint32_t now) {
    if (b.tries < LOAD_FAST_TRIES) ++b.tries;
    b.at = now;  // every failed read, including I/O and exceptions, owns its wait
    if (b.error != r) { b.error = r; b.notified = false; }
    const bool tell = !b.notified && (b.tries >= LOAD_FAST_TRIES || r == LoadResult::damaged);
    if (tell) b.notified = true;
    return tell;
}
bool load_aborted(LoadBackoff& b, uint32_t now) { return load_failed(b, LoadResult::retry, now); }
void load_succeeded(LoadBackoff& b) { b = LoadBackoff{}; }
void load_retry_requested(LoadBackoff& b) { b = LoadBackoff{}; }

// ---------------------------------------------------------------- R1 R3 R6
ClosePlan plan_ui_close(const CloseState& s) {
    ClosePlan p;
    if(s.pending_recovery){p.action=CloseAction::unbound_recovery;p.new_id=true;p.metadata_required=true;return p;}
    if (!s.loaded) {
        if (s.unsaved) p.action = CloseAction::incremental_recovery;
        return p;  // a partial/empty board never authorizes binding, branching or superseding
    }
    if (!s.path_ok) { p.action = CloseAction::unbound_recovery; return p; }
    if (s.loaded && s.same_binding && !s.unsaved) return p;
    p.action = CloseAction::journal;
    p.queue_commit = true;
    p.metadata_required = true;
    p.commit_expected = s.revision;
    uint64_t journal_base = s.revision;
    if (s.project && !s.same_binding) {
        // A live host save-as is an explicit branch. It never reuses the prior ID. An untitled
        // document's first save keeps its ID and generation (as bind_live does).
        if (s.had_path) { p.new_id = true; p.commit_expected = 0; journal_base = 0; }
        p.resolve_supersede = true;
        p.clear_supersedes = true;
        p.rebind_path = true;
    }
    p.journal_revision = journal_base + 1;
    return p;
}
ClosePlan prepare_ui_close(CloseState& s, const std::function<void()>& capture, const std::function<void()>& identify) {
    capture();
    try { identify(); } catch (const std::exception&) { s.path_ok = false; }
    return plan_ui_close(s);
}
bool journal_replay_base(const JournalCandidate& c, uint64_t* base) {
    if (!c.library_has_id) {
        if (c.journal_revision != 1) return false;
        *base = 0;
    } else {
        if (!c.library_untitled || c.library_revision == UINT64_MAX || c.journal_revision != c.library_revision + 1) return false;
        *base = c.library_revision;
    }
    return true;
}

// ---------------------------------------------------------------- R4
void recover_transaction(const RecoverSteps& s) {
    const DocVersion chosen = s.has_selection ? s.selection : s.observe();
    if (!chosen.live) throw std::runtime_error("document closed; recovery cancelled");
    if (chosen.previewing) throw std::runtime_error("finish crop preview before recovering references");
    s.decode();
    DocVersion now = s.observe();
    if (!now.live || now.content != chosen.content || now.epoch != chosen.epoch)
        throw std::runtime_error("document changed during decode; recovery cancelled");
    std::wstring problem;
    uint64_t allowed_epoch = chosen.epoch;
    const bool current_saved = s.flush(&problem, &allowed_epoch);
    if (!current_saved && (problem.empty() || problem == L"-"))
        throw std::runtime_error("current board and recovery could not be saved; recovery cancelled");
    now = s.observe();
    if (!now.live || now.previewing || now.content != chosen.content || now.epoch != allowed_epoch ||
        (current_saved && now.saved != chosen.content))
        throw std::runtime_error("document changed while saving; recovery cancelled, live edits kept");
    auto unchanged = [&] {
        const DocVersion v = s.observe();
        return v.live && !v.previewing && v.content == chosen.content && v.epoch == allowed_epoch && (!current_saved || v.saved == chosen.content);
    };
    s.commit(current_saved, unchanged);
    s.apply(unchanged);
}

BindingAnchor binding_anchor(const PersistenceView& d) { return {d.id,d.path,d.identity,d.supersedes,d.revision,d.epoch}; }
bool binding_matches(const PersistenceView& d,const BindingAnchor& a) {
    return d.id==a.id&&d.path==a.path&&d.identity==a.identity&&d.supersedes==a.supersedes&&d.revision==a.revision&&d.epoch==a.epoch;
}
namespace {
void install_commit(PersistenceView d,CommitInfo& c) noexcept {
    d.id.swap(c.id);d.identity.swap(c.identity);d.supersedes.swap(c.supersedes);d.revision=c.revision;
    d.blocked=false;d.needs_supersede=false;d.error.clear();d.failure_notified=false;
}
}
DocKey next_doc_key() noexcept {
    static std::atomic<uint64_t> seq{0};
    return ++seq;
}

namespace {
wchar_t norm_path_char(wchar_t c) noexcept {
    if (c == L'/') return L'\\';
    return static_cast<wchar_t>(std::towlower(static_cast<std::wint_t>(c)));
}
bool normalized_path_equals_key(const std::wstring& raw, const std::wstring& normalized_key) noexcept {
    size_t len = raw.size();
    while (len > 1 && (raw[len - 1] == L'\\' || raw[len - 1] == L'/') && !(len == 3 && raw[1] == L':')) {
        --len;
    }
    if (len != normalized_key.size()) return false;
    for (size_t i = 0; i < len; ++i) {
        if (norm_path_char(raw[i]) != normalized_key[i]) return false;
    }
    return true;
}
}  // namespace

std::wstring normalize_path_key(const std::wstring& canonical_path) {
    if (canonical_path.empty()) return {};
    std::wstring key = canonical_path;
    for (wchar_t& c : key) {
        c = norm_path_char(c);
    }
    while (key.size() > 1 && key.back() == L'\\' && !(key.size() == 3 && key[1] == L':')) {
        key.pop_back();
    }
    return key;
}

bool is_dirty_publish_capable_producer(const LiveProducerView& v) noexcept {
    return v.live && v.loaded && !v.blocked &&
           (v.content != v.saved || v.force_snapshot || v.pending_rebind);
}

// ---------------------------------------------------------------- ProjectGate
ProjectGate::ProjectGate(std::function<std::wstring(const std::wstring&)> normalizer)
    : normalizer_(std::move(normalizer)) {}

std::wstring ProjectGate::normalize(const std::wstring& path) const {
    return normalizer_ ? normalizer_(path) : normalize_path_key(path);
}

uint64_t ProjectGate::path_event_seq(const std::wstring& path) const {
    const std::wstring key = normalize(path);
    auto it = path_seq_.find(key);
    return it != path_seq_.end() ? it->second : 0;
}

void ProjectGate::invalidate_active_lease_locked(const std::wstring& key, DocKey foreign_doc_key,
                                                 const OwnerToken& foreign_token, bool check_owner) {
    auto it = leases_.find(key);
    if (it == leases_.end()) return;
    if (it->second.state != LoadLeaseState::settling && it->second.state != LoadLeaseState::reading) return;
    if (check_owner && it->second.doc_key == foreign_doc_key && it->second.authority && foreign_token &&
        it->second.authority == foreign_token) {
        return;
    }
    it->second.invalidated = true;
}

bool ProjectGate::barrier_clear_for_key(const std::wstring& key, DocKey doc_key, const OwnerToken& authority,
                                        bool own_cancelled, const LiveProducerEnumerator& enumerate) const {
    for (const auto& kv : tickets_) {
        if (kv.second.path_key == key) return false;
    }
    for (const auto& kv : active_writers_) {
        if (kv.second.path_key == key) return false;
    }
    for (const auto& kv : intents_) {
        const auto& intent = kv.second;
        if (intent.path_key != key) continue;
        const bool is_own_valid = (intent.doc_key == doc_key && authority && intent.token == authority && !own_cancelled);
        if (!is_own_valid) return false;
    }
    if (enumerate) {
        bool blocked_by_producer = false;
        enumerate([&](const LiveProducerView& v) {
            if (blocked_by_producer) return;
            if (v.doc_key == doc_key) return;
            if (!is_dirty_publish_capable_producer(v)) return;
            const std::wstring& raw = v.path_ptr ? *v.path_ptr : v.path_key;
            if (normalizer_ ? (normalizer_(raw) == key) : normalized_path_equals_key(raw, key))
                blocked_by_producer = true;
        });
        if (blocked_by_producer) return false;
    }
    return true;
}

TicketId ProjectGate::register_ticket(DocKey doc_key, const std::wstring& path, const std::wstring& identity,
                                      const std::wstring& id, uint64_t version, bool final_save,
                                      uint64_t final_version, uint64_t* seq_out) {
    const std::wstring key = normalize(path);
    if (key.empty()) {
        if (seq_out) *seq_out = 0;
        return 0;
    }
    const TicketId tid = ++next_ticket_id_;
    const uint64_t seq = ++event_seq_;
    ++path_seq_[key];
    JobTicket t;
    t.ticket_id = tid;
    t.doc_key = doc_key;
    t.path_key = key;
    t.identity = identity;
    t.id = id;
    t.version = version;
    t.final_save = final_save;
    t.final_version = final_version;
    t.seq = seq;
    t.active_writer = false;
    t.retired = false;
    tickets_.emplace(tid, std::move(t));
    invalidate_active_lease_locked(key, doc_key, {}, false);
    if (seq_out) *seq_out = seq;
    return tid;
}

bool ProjectGate::retire_ticket(TicketId ticket_id) noexcept {
    auto it = tickets_.find(ticket_id);
    if (it == tickets_.end()) return false;
    tickets_.erase(it);
    return true;
}

bool ProjectGate::is_ticket_active(TicketId ticket_id) const noexcept {
    return tickets_.find(ticket_id) != tickets_.end();
}

const JobTicket* ProjectGate::find_ticket(TicketId ticket_id) const noexcept {
    auto it = tickets_.find(ticket_id);
    return it != tickets_.end() ? &it->second : nullptr;
}

size_t ProjectGate::active_tickets_for_path(const std::wstring& path) const {
    const std::wstring key = normalize(path);
    if (key.empty()) return 0;
    size_t count = 0;
    for (const auto& kv : tickets_) {
        if (kv.second.path_key == key) ++count;
    }
    return count;
}

uint64_t ProjectGate::try_begin_writer(DocKey doc_key, const std::wstring& path, TicketId ticket_id) {
    std::wstring key = normalize(path);
    if (key.empty() && ticket_id != 0) {
        if (auto tit = tickets_.find(ticket_id); tit != tickets_.end()) key = tit->second.path_key;
    }
    if (!key.empty()) {
        auto lit = leases_.find(key);
        if (lit != leases_.end() && lit->second.state == LoadLeaseState::reading) return 0;
    }
    const uint64_t wid = ++next_writer_id_;
    active_writers_.emplace(wid, ActiveWriterEntry{wid, doc_key, key, ticket_id});
    if (ticket_id != 0) {
        if (auto tit = tickets_.find(ticket_id); tit != tickets_.end()) tit->second.active_writer = true;
    }
    return wid;
}

void ProjectGate::end_writer(uint64_t writer_id) noexcept {
    auto it = active_writers_.find(writer_id);
    if (it == active_writers_.end()) return;
    const TicketId tid = it->second.ticket_id;
    active_writers_.erase(it);
    if (tid != 0) {
        bool still_active = false;
        for (const auto& kv : active_writers_) {
            if (kv.second.ticket_id == tid) {
                still_active = true;
                break;
            }
        }
        if (auto tit = tickets_.find(tid); tit != tickets_.end()) tit->second.active_writer = still_active;
    }
}

size_t ProjectGate::active_writers_for_path(const std::wstring& path) const {
    const std::wstring key = normalize(path);
    if (key.empty()) return 0;
    size_t count = 0;
    for (const auto& kv : active_writers_) {
        if (kv.second.path_key == key) ++count;
    }
    return count;
}

uint64_t ProjectGate::register_recovery_intent(DocKey doc_key, const OwnerToken& token, const std::wstring& path) {
    const std::wstring key = normalize(path);
    const uint64_t iid = ++next_intent_id_;
    const uint64_t seq = ++event_seq_;
    intents_.emplace(iid, RecoveryIntent{iid, doc_key, token, key, seq});
    if (!key.empty()) {
        ++path_seq_[key];
        invalidate_active_lease_locked(key, doc_key, token, true);
    }
    return iid;
}

void ProjectGate::update_recovery_intent_path(uint64_t intent_id, const std::wstring& path) {
    auto it = intents_.find(intent_id);
    if (it == intents_.end()) return;
    const std::wstring key = normalize(path);
    if (key == it->second.path_key) return;
    it->second.path_key = key;
    it->second.seq = ++event_seq_;
    if (!key.empty()) {
        ++path_seq_[key];
        invalidate_active_lease_locked(key, it->second.doc_key, it->second.token, true);
    }
}

void ProjectGate::release_recovery_intent(uint64_t intent_id) noexcept {
    auto it = intents_.find(intent_id);
    if (it != intents_.end()) intents_.erase(it);
}

std::wstring ProjectGate::recovery_intent_path_key(uint64_t intent_id) const {
    auto it = intents_.find(intent_id);
    return it != intents_.end() ? it->second.path_key : std::wstring();
}

size_t ProjectGate::active_recovery_intents_for_path(const std::wstring& path) const {
    const std::wstring key = normalize(path);
    if (key.empty()) return 0;
    size_t count = 0;
    for (const auto& kv : intents_) {
        if (kv.second.path_key == key) ++count;
    }
    return count;
}

bool ProjectGate::has_foreign_recovery_intent(const std::wstring& path, DocKey doc_key, const OwnerToken& authority,
                                              bool own_cancelled) const {
    const std::wstring key = normalize(path);
    if (key.empty()) return false;
    for (const auto& kv : intents_) {
        const auto& intent = kv.second;
        if (intent.path_key != key) continue;
        const bool is_own_valid = (intent.doc_key == doc_key && authority && intent.token == authority && !own_cancelled);
        if (!is_own_valid) return true;
    }
    return false;
}

bool ProjectGate::has_foreign_dirty_producer(const std::wstring& path, DocKey loading_doc_key,
                                             const LiveProducerEnumerator& enumerate) const {
    const std::wstring key = normalize(path);
    if (key.empty() || !enumerate) return false;
    bool found = false;
    enumerate([&](const LiveProducerView& v) {
        if (found) return;
        if (v.doc_key == loading_doc_key) return;
        if (!is_dirty_publish_capable_producer(v)) return;
        const std::wstring& raw = v.path_ptr ? *v.path_ptr : v.path_key;
        if (normalizer_ ? (normalizer_(raw) == key) : normalized_path_equals_key(raw, key))
            found = true;
    });
    return found;
}

LoadLeaseState ProjectGate::lease_state(const std::wstring& path) const {
    const std::wstring key = normalize(path);
    auto it = leases_.find(key);
    return it != leases_.end() ? it->second.state : LoadLeaseState::idle;
}

LoadLeaseView ProjectGate::lease_view(const std::wstring& path) const {
    const std::wstring key = normalize(path);
    auto it = leases_.find(key);
    if (it == leases_.end()) return {};
    return {it->second.state, it->second.token, it->second.doc_key,
            it->second.cutoff_seq, it->second.seal_seq, it->second.invalidated};
}

bool ProjectGate::is_reading(const std::wstring& path) const {
    const std::wstring key = normalize(path);
    if (key.empty()) return false;
    auto it = leases_.find(key);
    return it != leases_.end() && it->second.state == LoadLeaseState::reading;
}

LoadToken ProjectGate::reserve_load(const std::wstring& path, DocKey doc_key, const OwnerToken& authority,
                                    uint64_t* cutoff_seq_out) {
    const std::wstring key = normalize(path);
    if (key.empty()) {
        if (cutoff_seq_out) *cutoff_seq_out = event_seq_;
        return 0;
    }
    auto it = leases_.find(key);
    if (it != leases_.end() && it->second.state != LoadLeaseState::idle) return 0;
    const LoadToken token = ++next_load_token_;
    const uint64_t cutoff = event_seq_;
    LeaseEntry entry;
    entry.state = LoadLeaseState::settling;
    entry.token = token;
    entry.doc_key = doc_key;
    entry.authority = authority;
    entry.cutoff_seq = cutoff;
    entry.seal_seq = 0;
    entry.invalidated = false;
    leases_[key] = std::move(entry);
    if (cutoff_seq_out) *cutoff_seq_out = cutoff;
    return token;
}

bool ProjectGate::seal_load_key(const std::wstring& normalized_key, LoadToken token, DocKey doc_key,
                                const OwnerToken& authority, bool own_cancelled,
                                const LiveProducerEnumerator& enumerate) {
    auto it = leases_.find(normalized_key);
    if (it == leases_.end() || it->second.token != token || it->second.state != LoadLeaseState::settling)
        return false;
    if (it->second.invalidated || !barrier_clear_for_key(normalized_key, doc_key, authority, own_cancelled, enumerate)) {
        leases_.erase(it);
        return false;
    }
    it->second.state = LoadLeaseState::reading;
    auto pit = path_seq_.find(normalized_key);
    it->second.seal_seq = pit != path_seq_.end() ? pit->second : 0;
    return true;
}

bool ProjectGate::seal_load(const std::wstring& path, LoadToken token, DocKey doc_key, const OwnerToken& authority,
                            bool own_cancelled, const LiveProducerEnumerator& enumerate) {
    return seal_load_key(normalize(path), token, doc_key, authority, own_cancelled, enumerate);
}

bool ProjectGate::can_finalize_load_key(const std::wstring& normalized_key, LoadToken token, DocKey doc_key,
                                        const OwnerToken& authority, bool own_cancelled,
                                        const LiveProducerEnumerator& enumerate) const {
    auto it = leases_.find(normalized_key);
    if (it == leases_.end() || it->second.token != token || it->second.state != LoadLeaseState::reading)
        return false;
    if (it->second.invalidated) return false;
    auto pit = path_seq_.find(normalized_key);
    const uint64_t current_seq = pit != path_seq_.end() ? pit->second : 0;
    if (current_seq != it->second.seal_seq) return false;
    return barrier_clear_for_key(normalized_key, doc_key, authority, own_cancelled, enumerate);
}

bool ProjectGate::can_finalize_load(const std::wstring& path, LoadToken token, DocKey doc_key,
                                    const OwnerToken& authority, bool own_cancelled,
                                    const LiveProducerEnumerator& enumerate) const {
    return can_finalize_load_key(normalize(path), token, doc_key, authority, own_cancelled, enumerate);
}

bool ProjectGate::release_load(LoadToken token) noexcept {
    if (token == 0) return false;
    for (auto it = leases_.begin(); it != leases_.end(); ++it) {
        if (it->second.token == token) {
            leases_.erase(it);
            return true;
        }
    }
    return false;
}

void ProjectGate::reset() noexcept {
    path_seq_.clear();
    tickets_.clear();
    active_writers_.clear();
    intents_.clear();
    leases_.clear();
}

// ---------------------------------------------------------------- ActiveWriter
ActiveWriter::ActiveWriter(ProjectGate* gate, uint64_t writer_id,
                           std::function<void(const std::function<void()>&)> locked)
    : gate_(gate), writer_id_(writer_id), locked_(std::move(locked)) {}

ActiveWriter::~ActiveWriter() { release(); }

ActiveWriter::ActiveWriter(ActiveWriter&& other) noexcept
    : gate_(other.gate_), writer_id_(other.writer_id_), locked_(std::move(other.locked_)) {
    other.gate_ = nullptr;
    other.writer_id_ = 0;
}

ActiveWriter& ActiveWriter::operator=(ActiveWriter&& other) noexcept {
    if (this != &other) {
        release();
        gate_ = other.gate_;
        writer_id_ = other.writer_id_;
        locked_ = std::move(other.locked_);
        other.gate_ = nullptr;
        other.writer_id_ = 0;
    }
    return *this;
}

void ActiveWriter::release_locked() noexcept {
    if (gate_ && writer_id_ != 0) gate_->end_writer(writer_id_);
    gate_ = nullptr;
    writer_id_ = 0;
}

void ActiveWriter::release() noexcept {
    if (!gate_ || writer_id_ == 0) return;
    ProjectGate* g = gate_;
    const uint64_t id = writer_id_;
    gate_ = nullptr;
    writer_id_ = 0;
    try {
        if (locked_) locked_([&] { g->end_writer(id); });
        else g->end_writer(id);
    } catch (...) {}
}

// ---------------------------------------------------------------- RecoveryOwner & normal_write
bool recovery_pending(const PersistenceView& d, const OwnerToken& authority) {
    return d.pending && d.pending->owner && (d.pending->owner != authority || d.pending->cancel);
}
void request_recovery_cancel(PersistenceView d) {
    if (d.pending && d.pending->owner) d.pending->cancel = true;
}
bool RecoveryOwner::owns() const { return doc_.pending && doc_.pending->owner == token_; }

RecoveryOwner::RecoveryOwner(PersistenceView d, const std::function<void(const std::function<void()>&)>& locked,
                             std::function<bool()> live, ProjectGate* gate, DocKey doc_key,
                             std::wstring initial_path)
    : doc_(d), token_(std::make_shared<RecoveryTag>()), locked_(locked), live_(std::move(live)),
      gate_(gate), doc_key_(doc_key) {
    locked_([&] {
        if (!doc_.pending || doc_.pending->owner || !live_())
            throw std::runtime_error("recovery already pending or document closed");
        doc_.pending->owner = token_;
        doc_.pending->cancel = false;
        if (gate_) {
            try {
                const std::wstring effective = !initial_path.empty() ? initial_path : doc_.path;
                intent_id_ = gate_->register_recovery_intent(doc_key_, token_, effective);
            } catch (...) {
                doc_.pending->owner.reset();
                throw;
            }
        }
    });
}

RecoveryOwner::~RecoveryOwner() { cancel(); }

void RecoveryOwner::set_target_path(const std::wstring& path) {
    locked_([&] {
        if (done_ || !owns() || !gate_ || intent_id_ == 0) return;
        gate_->update_recovery_intent_path(intent_id_, path);
    });
}

void RecoveryOwner::begin_commit(const std::wstring& target_path) {
    locked_([&] {
        if (!owns() || doc_.pending->cancel || !live_()) throw std::runtime_error("recovery cancelled");
        if (gate_ && intent_id_ != 0) {
            const std::wstring effective = !target_path.empty() ? target_path : doc_.path;
            if (!effective.empty()) gate_->update_recovery_intent_path(intent_id_, effective);
            const std::wstring key = gate_->recovery_intent_path_key(intent_id_);
            if (!key.empty() && gate_->is_reading(key))
                throw std::runtime_error("project load in progress; recovery deferred");
        }
        anchor_ = binding_anchor(doc_);
    });
}

void RecoveryOwner::published(CommitInfo&& c, std::wstring committed_path, bool settle_on_cancel) noexcept {
    committed_ = std::move(c);
    has_committed_path_ = !committed_path.empty();
    committed_path_ = std::move(committed_path);
    settle_on_cancel_ = settle_on_cancel;
    published_ = true;
}

void RecoveryOwner::lose_binding() {
    locked_([&] {
        binding_lost_ = true;
        if (owns()) doc_.pending->cancel = true;
    });
}

void RecoveryOwner::apply(const std::function<bool()>& unchanged, const std::function<void()>& payload) {
    locked_([&] {
        if (!owns() || doc_.pending->cancel || binding_lost_ || !published_ || !live_() ||
            !binding_matches(doc_, anchor_) || !unchanged())
            throw std::runtime_error("document changed after commit; copied history retained, live edits kept");
        payload();
        install_commit(doc_, committed_);
        if (has_committed_path_) {
            doc_.path.swap(committed_path_);
            has_committed_path_ = false;
        }
        doc_.force_snapshot = false;
        doc_.pending->owner.reset();
        if (gate_ && intent_id_ != 0) {
            gate_->release_recovery_intent(intent_id_);
            intent_id_ = 0;
        }
        done_ = true;
    });
}

void RecoveryOwner::cancel() noexcept {
    if (done_) return;
    // No I/O, UI dispatch or writer wait. Existing writers drained before begin_commit;
    // ordinary writers cannot enter until this token is released.
    try {
        locked_([&] {
            if (owns()) {
                if (settle_on_cancel_ && published_ && !binding_lost_ && live_() && binding_matches(doc_, anchor_)) {
                    install_commit(doc_, committed_);
                    if (has_committed_path_) {
                        doc_.path.swap(committed_path_);
                        has_committed_path_ = false;
                    }
                    doc_.force_snapshot = true;
                }
                doc_.pending->owner.reset();
            }
            if (gate_ && intent_id_ != 0) {
                gate_->release_recovery_intent(intent_id_);
                intent_id_ = 0;
            }
            done_ = true;
        });
    } catch (...) {}
}

WriteResult normal_write(PersistenceView* d, WriterJobView j, bool final_save, const WriterOps& ops,
                         const OwnerToken& authority, const WriterGate& wgate) {
    std::wstring key = wgate.gate ? wgate.gate->normalize(wgate.path_key) : std::wstring();
    bool obsolete = false, blocked = false, deferred = false;
    ActiveWriter active_writer;
    ops.locked([&] {
        if (wgate.gate && key.empty() && wgate.ticket_id != 0) {
            if (const JobTicket* t = wgate.gate->find_ticket(wgate.ticket_id)) key = t->path_key;
        }
        if (d && recovery_pending(*d, authority)) { deferred = true; return; }
        if (wgate.gate && !key.empty() && wgate.gate->is_reading(key)) { deferred = true; return; }
        if (d && (j.id != d->id || j.version < d->final_version)) obsolete = true;
        if (d && j.expected != d->revision) {
            if (j.version <= d->saved) obsolete = true;
            j.expected = d->revision;
        }
        blocked = d && d->blocked;
        if (!blocked && !obsolete && wgate.gate && (!key.empty() || wgate.ticket_id != 0)) {
            const uint64_t wid = wgate.gate->try_begin_writer(wgate.doc_key, key, wgate.ticket_id);
            if (!wid) { deferred = true; return; }
            active_writer = ActiveWriter(wgate.gate, wid, ops.locked);
        }
    });
    if (deferred) return WriteResult::deferred;
    if (blocked) return WriteResult::failed;
    if (obsolete) {
        const bool kept = ops.keep_obsolete();
        if (kept && wgate.gate && wgate.ticket_id != 0) {
            ops.locked([&] { wgate.gate->retire_ticket(wgate.ticket_id); });
        }
        return kept ? WriteResult::obsolete_kept : WriteResult::failed;
    }
    try {
        ops.prepare();
        auto committed = ops.commit([&] {
            bool ok = false;
            ops.locked([&] { ok = !d || (j.id == d->id && j.version >= d->final_version); });
            return ok;
        });
        ops.locked([&] {
            if (d && d->id == committed.id) {
                d->revision = committed.revision;
                d->saved = j.version;
                d->supersedes.swap(committed.supersedes);
                d->needs_supersede = false;
                d->identity.swap(committed.identity);
                d->error.clear();
                d->failure_notified = false;
                d->force_snapshot = false;
                if (ops.saved_platform) ops.saved_platform();
                if (final_save) d->final_version = j.version;
            }
            active_writer.release_locked();
            if (wgate.gate && wgate.ticket_id != 0) wgate.gate->retire_ticket(wgate.ticket_id);
        });
        return WriteResult::saved;
    } catch (const std::exception& e) {
        ops.locked([&] {
            if (ops.failed_platform) ops.failed_platform(e);
            if (d && std::string(e.what()).find("revision conflict") != std::string::npos) d->blocked = true;
            active_writer.release_locked();
        });
        return WriteResult::failed;
    }
}

bool queue_targets(const QueueTarget& target, const std::wstring& path, const void* doc,
                   const std::function<bool(const std::wstring&, const std::wstring&)>& equal) {
    return !target.by_path || (doc != target.loading_doc && equal(path, target.canonical));
}

WriteCapture capture_writer(PersistenceView d, const std::function<std::wstring(const std::wstring&)>& identity) {
    WriteCapture j;
    j.version = d.content;
    j.id = d.id;
    j.path = d.path;
    j.supersedes = d.supersedes;
    if (!j.path.empty()) j.identity = identity(j.path);
    j.expected = d.revision;
    j.resolve_supersede = d.needs_supersede;
    return j;
}

LoadCompletion load_current(LoadStateView state, LoadDataView data, bool project, const LoadSteps& ops,
                            const OwnerToken& authority) {
    ops.settle();  // Legacy behavior retained for compatibility.
    uint64_t epoch = 0, version = 0;
    bool first_save = false;
    auto d = state.persistence;
    ops.locked([&] {
        epoch = d.epoch;
        version = d.content;
        first_save = state.origin_observed && state.origin_untitled && !d.revision && project;
    });
    ops.read(first_save);
    ops.find_recovery();
    LoadCompletion completion = LoadCompletion::expired;
    ops.locked([&] {
        if (d.epoch != epoch) return;
        if (recovery_pending(d, authority)) {
            request_recovery_cancel(d);
            state.loading = false;
            completion = LoadCompletion::cancelled;
            return;
        }
        state.loading = false;
        if (!ops.live()) {
            completion = LoadCompletion::no_view;
            return;
        }
        if (data.result == LoadResult::retry || data.result == LoadResult::low_memory || data.result == LoadResult::damaged) {
            d.error = data.error.empty() ? L"参考资料无法完整载入；原数据保留，请使用找回参考。" : data.error;
            const bool tell = load_failed(state.backoff, data.result, ops.now());
            if (data.result == LoadResult::damaged) {
                state.held = true;
                ops.damaged();
                d.error = L"参考资料已损坏，原数据保留未改动；已暂停自动重读。请使用“找回参考”，或在“资料库状态”中重试载入。";
            }
            if (tell) ops.notify_waiting();
            completion = LoadCompletion::read_failed;
            return;
        }
        state.held = false;
        if (d.content != version) {
            d.blocked = true;
            d.error = L"载入期间参考已编辑；旧板保留，请用找回参考选择。";
            state.loaded = true;
            completion = LoadCompletion::edited;
            return;
        }
        if (!data.record.id.empty()) {
            d.id = data.record.id;
            d.revision = data.record.revision;
            d.path = data.record.path;
            d.supersedes = data.record.supersedes;
            d.identity = data.record.identity;
        } else {
            if (first_save) {
                if (d.id.empty()) d.id = ops.new_id();
                d.supersedes = data.target.id;
            }
            ops.bind_missing();
        }
        const size_t n = ops.install_items();
        ops.fit(n);
        state.loaded = true;
        ops.saved_platform();
        load_succeeded(state.backoff);
        d.error.clear();
        if (data.migrated) {
            ++d.content;
            ops.migrated_platform(ops.now() - 5000);
        }
        if (!data.recovery_hint.empty()) {
            d.error = L"有未提交的恢复副本，请使用找回参考。";
            ops.notify_recovery();
        }
        if (n) ops.changed();
        ops.post_init();
        completion = LoadCompletion::ready;
    });
    return completion;
}

LoadCompletion load_with_barrier(const LoadTarget& target, LoadStateView state, LoadDataView data,
                                 const BarrierLoadSteps& ops) {
    auto d = state.persistence;
    const std::wstring path_key =
        (target.gate && target.project && !target.canonical_path.empty())
            ? target.gate->normalize(target.canonical_path)
            : std::wstring();
    const bool use_gate = target.gate != nullptr && !path_key.empty();

    // Pre-allocate constant error strings outside S so finalize_load performs zero throwing allocations.
    std::wstring err_default = L"参考资料无法完整载入；原数据保留，请使用找回参考。";
    std::wstring err_damaged = L"参考资料已损坏，原数据保留未改动；已暂停自动重读。请使用“找回参考”，或在“资料库状态”中重试载入。";
    std::wstring err_edited = L"载入期间参考已编辑；旧板保留，请用找回参考选择。";
    std::wstring err_recovery = L"有未提交的恢复副本，请使用找回参考。";
    std::wstring err_identity = L"项目文件身份校验不一致，已拒绝载入；原数据保留，请使用找回参考。";

    struct LeaseGuard {
        ProjectGate* gate = nullptr;
        LoadToken token = 0;
        uint64_t start_epoch = 0;
        bool epoch_known = false;
        bool settled = false;
        LoadStateView& state;
        const BarrierLoadSteps& ops;
        ~LeaseGuard() {
            if (settled) return;
            bool tell_waiting = false;
            uint32_t tick = 0;
            try {
                if (ops.now) tick = ops.now();
            } catch (...) {}
            try {
                if (ops.locked) {
                    ops.locked([&] {
                        if (gate && token != 0) {
                            gate->release_load(token);
                            token = 0;
                        }
                        if (epoch_known && state.persistence.epoch == start_epoch) {
                            state.loading = false;
                            tell_waiting = load_aborted(state.backoff, tick);
                        }
                    });
                }
            } catch (...) {}
            if (tell_waiting && ops.notify_waiting) {
                try { ops.notify_waiting(); } catch (...) {}
            }
        }
    } guard{use_gate ? target.gate : nullptr, 0, 0, false, false, state, ops};

    // Phase 1: reserve_load (under S)
    uint64_t start_epoch = 0;
    uint64_t start_version = 0;
    uint64_t cutoff_seq = 0;
    bool first_save = false;
    bool start_id_empty = false;
    bool proceed = false;
    bool reserve_tell_waiting = false;
    LoadCompletion completion = LoadCompletion::expired;
    const uint32_t reserve_tick = ops.now ? ops.now() : 0;

    ops.locked([&] {
        if (target.has_expected_epoch && d.epoch != target.expected_epoch) {
            guard.settled = true;
            completion = LoadCompletion::expired;
            return;
        }
        start_epoch = d.epoch;
        start_version = d.content;
        start_id_empty = d.id.empty();
        guard.start_epoch = start_epoch;
        guard.epoch_known = true;

        if (recovery_pending(d, target.authority)) {
            state.loading = false;
            guard.settled = true;
            completion = LoadCompletion::cancelled;
            return;
        }
        if (!ops.live || !ops.live()) {
            state.loading = false;
            guard.settled = true;
            completion = LoadCompletion::no_view;
            return;
        }
        first_save = state.origin_observed && state.origin_untitled && !d.revision && target.project;
        if (use_gate) {
            const LoadToken tok = target.gate->reserve_load(path_key, target.doc_key, target.authority, &cutoff_seq);
            if (tok == 0) {
                state.loading = false;
                reserve_tell_waiting = load_failed(state.backoff, LoadResult::retry, reserve_tick);
                guard.settled = true;
                completion = LoadCompletion::deferred;
                return;
            }
            guard.token = tok;
        }
        proceed = true;
    });

    if (!proceed) {
        if (reserve_tell_waiting && ops.notify_waiting) ops.notify_waiting();
        return completion;
    }

    // Phase 2: finite-cut settle (strictly outside S)
    if (ops.settle) {
        if (use_gate) ops.settle(cutoff_seq);
        else if (target.project) ops.settle(UINT64_MAX);
    }

    // Phase 3: seal_load (single atomic check under S: Settling -> Reading)
    bool sealed = false;
    bool seal_tell_waiting = false;
    const uint32_t seal_tick = ops.now ? ops.now() : 0;

    ops.locked([&] {
        if (d.epoch != start_epoch) {
            if (use_gate && guard.token != 0) {
                target.gate->release_load(guard.token);
                guard.token = 0;
            }
            guard.settled = true;
            completion = LoadCompletion::expired;
            return;
        }
        if (recovery_pending(d, target.authority)) {
            if (use_gate && guard.token != 0) {
                target.gate->release_load(guard.token);
                guard.token = 0;
            }
            state.loading = false;
            guard.settled = true;
            completion = LoadCompletion::cancelled;
            return;
        }
        if (!ops.live || !ops.live()) {
            if (use_gate && guard.token != 0) {
                target.gate->release_load(guard.token);
                guard.token = 0;
            }
            state.loading = false;
            guard.settled = true;
            completion = LoadCompletion::no_view;
            return;
        }
        if (use_gate) {
            const bool own_cancelled =
                d.pending && d.pending->owner && d.pending->owner == target.authority && d.pending->cancel;
            if (!target.gate->seal_load_key(path_key, guard.token, target.doc_key, target.authority, own_cancelled,
                                            ops.for_each_live_producer)) {
                guard.token = 0;
                state.loading = false;
                seal_tell_waiting = load_failed(state.backoff, LoadResult::retry, seal_tick);
                guard.settled = true;
                completion = LoadCompletion::deferred;
                return;
            }
        }
        sealed = true;
    });

    if (!sealed) {
        if (seal_tell_waiting && ops.notify_waiting) ops.notify_waiting();
        return completion;
    }

    // Phase 4: Reading & lock-free preparation (strictly outside S)
    if (ops.read) ops.read(first_save);
    if (data.result == LoadResult::ok || data.result == LoadResult::missing) {
        if (ops.find_recovery) ops.find_recovery();
        bool identity_ok = true;
        if (ops.verify_identity) identity_ok = ops.verify_identity();
        if (identity_ok && target.project && !data.record.id.empty() && !data.target.id.empty() &&
            !data.record.identity.empty() && !data.target.identity.empty() &&
            data.record.identity != data.target.identity) {
            identity_ok = false;
        }
        if (!identity_ok) {
            data.result = LoadResult::retry;
            if (data.error.empty()) data.error = err_identity;
        }
    }
    if (ops.prepare_apply) {
        if (!ops.prepare_apply(first_save, data.result)) {
            if (data.result == LoadResult::ok || data.result == LoadResult::missing) {
                data.result = LoadResult::retry;
                if (data.error.empty()) data.error = err_identity;
            }
        }
    }

    // Pre-copy strings & pre-generate IDs outside S so finalize_load does zero throwing allocations.
    std::wstring prepared_error = data.error.empty() ? err_default : data.error;
    std::wstring prepared_rec_id = data.record.id;
    std::wstring prepared_rec_path = data.record.path;
    std::wstring prepared_rec_identity = data.record.identity;
    std::wstring prepared_rec_supersedes = data.record.supersedes;
    std::wstring prepared_target_id = data.target.id;
    std::wstring prepared_first_save_id;
    if ((data.result == LoadResult::ok || data.result == LoadResult::missing) &&
        prepared_rec_id.empty() && first_save && start_id_empty && ops.new_id) {
        prepared_first_save_id = ops.new_id();
    }
    const uint32_t finalize_tick = ops.now ? ops.now() : 0;

    // Phase 5: finalize_load (single short S critical section, no I/O, no UI dispatch, no throwing allocations)
    bool post_notify_waiting = false;
    bool post_damaged = false;
    bool post_ready = false;
    bool post_migrated = false;
    bool post_notify_recovery = false;
    bool post_changed = false;

    ops.locked([&] {
        // 1) epoch check
        if (d.epoch != start_epoch) {
            if (use_gate && guard.token != 0) {
                target.gate->release_load(guard.token);
                guard.token = 0;
            }
            guard.settled = true;
            completion = LoadCompletion::expired;
            return;
        }
        // 2) recovery_pending check
        if (recovery_pending(d, target.authority)) {
            if (use_gate && guard.token != 0) {
                target.gate->release_load(guard.token);
                guard.token = 0;
            }
            state.loading = false;
            guard.settled = true;
            completion = LoadCompletion::cancelled;
            return;
        }
        // 3) liveness check
        if (!ops.live || !ops.live()) {
            if (use_gate && guard.token != 0) {
                target.gate->release_load(guard.token);
                guard.token = 0;
            }
            state.loading = false;
            guard.settled = true;
            completion = LoadCompletion::no_view;
            return;
        }
        // 4) read / identity failure check
        if (data.result == LoadResult::retry || data.result == LoadResult::low_memory || data.result == LoadResult::damaged) {
            if (use_gate && guard.token != 0) {
                target.gate->release_load(guard.token);
                guard.token = 0;
            }
            state.loading = false;
            d.error.swap(prepared_error);
            post_notify_waiting = load_failed(state.backoff, data.result, finalize_tick);
            if (data.result == LoadResult::damaged) {
                state.held = true;
                d.error.swap(err_damaged);
                if (ops.install_damaged_locked) ops.install_damaged_locked();
                post_damaged = true;
            }
            guard.settled = true;
            completion = LoadCompletion::read_failed;
            return;
        }
        // 5-6) re-verify own LoadToken not invalidated and all 4 same-path barrier conditions hold
        if (use_gate) {
            const bool own_cancelled =
                d.pending && d.pending->owner && d.pending->owner == target.authority && d.pending->cancel;
            if (!target.gate->can_finalize_load_key(path_key, guard.token, target.doc_key, target.authority, own_cancelled,
                                                    ops.for_each_live_producer)) {
                target.gate->release_load(guard.token);
                guard.token = 0;
                state.loading = false;
                post_notify_waiting = load_failed(state.backoff, LoadResult::retry, finalize_tick);
                guard.settled = true;
                completion = LoadCompletion::deferred;
                return;
            }
        }
        // 7) edited during load check (never mark loaded = true)
        if (d.content != start_version) {
            if (use_gate && guard.token != 0) {
                target.gate->release_load(guard.token);
                guard.token = 0;
            }
            state.loading = false;
            d.blocked = true;
            d.error.swap(err_edited);
            guard.settled = true;
            completion = LoadCompletion::edited;
            return;
        }
        // 8) linearization point: no-throw install prepared state + release Reading -> Idle
        state.held = false;
        if (!prepared_rec_id.empty()) {
            d.id.swap(prepared_rec_id);
            d.revision = data.record.revision;
            d.path.swap(prepared_rec_path);
            d.supersedes.swap(prepared_rec_supersedes);
            d.identity.swap(prepared_rec_identity);
        } else {
            if (first_save) {
                if (d.id.empty()) d.id.swap(prepared_first_save_id);
                d.supersedes.swap(prepared_target_id);
            }
            if (ops.install_missing_binding_locked) ops.install_missing_binding_locked();
        }
        const size_t installed_count = ops.install_prepared_locked ? ops.install_prepared_locked() : 0;
        state.loaded = true;
        state.loading = false;
        load_succeeded(state.backoff);
        d.error.clear();
        if (data.migrated) {
            ++d.content;
            post_migrated = true;
        }
        if (!data.recovery_hint.empty()) {
            d.error.swap(err_recovery);
            post_notify_recovery = true;
        }
        if (installed_count > 0) post_changed = true;
        if (use_gate && guard.token != 0) {
            target.gate->release_load(guard.token);
            guard.token = 0;
        }
        guard.settled = true;
        post_ready = true;
        completion = LoadCompletion::ready;
    });

    // Phase 6: post-S notifications and hooks (strictly after releasing S)
    if (post_damaged && ops.damaged) ops.damaged();
    if (post_notify_waiting && ops.notify_waiting) ops.notify_waiting();
    if (post_ready) {
        if (ops.saved_platform) ops.saved_platform();
        if (post_migrated && ops.migrated_platform) ops.migrated_platform(finalize_tick - 5000);
        if (post_notify_recovery && ops.notify_recovery) ops.notify_recovery();
        if (post_changed && ops.changed) ops.changed();
        if (ops.post_init) ops.post_init();
    }
    return completion;
}

// ---------------------------------------------------------------- R5 R7
namespace {
constexpr uint8_t RECOVERY_MAGIC[8] = {'R','B','C','L','O','S','E','1'};
}
Bytes recovery_metadata(const Bytes& payload, const std::function<Bytes(const Bytes&)>& encode, const Hasher& hash) {
    // Exactly one durable .refs payload; the atomically published manifest binds its size/SHA
    // to a sealed metadata-only record. A failed manifest leaves a manual raw recovery copy.
    Bytes out(RECOVERY_MAGIC, RECOVERY_MAGIC+8);
    const uint64_t size=payload.size();
    for (unsigned i=0;i<8;++i) out.push_back(uint8_t(size>>(i*8)));
    const auto digest=hash(payload);out.insert(out.end(),digest.begin(),digest.end());
    const auto record=encode(Bytes{});out.insert(out.end(),record.begin(),record.end());
    return out;
}
bool compact_recovery_metadata(const Bytes& metadata) {
    return metadata.size()>=8 && !memcmp(metadata.data(),RECOVERY_MAGIC,8);
}
Bytes recovery_metadata_record(const Bytes& metadata, const Bytes& payload, const Hasher& hash) {
    if (!compact_recovery_metadata(metadata) || metadata.size()<48) throw std::runtime_error("invalid recovery manifest");
    uint64_t size=0;for(unsigned i=0;i<8;++i) size|=uint64_t(metadata[8+i])<<(i*8);
    const auto digest=hash(payload);
    if(size!=payload.size() || memcmp(metadata.data()+16,digest.data(),digest.size()))
        throw std::runtime_error("recovery payload mismatch");
    return Bytes(metadata.begin()+48,metadata.end());
}
Kept keep_recovery(const RecoveryRequest& r, RecoveryMark& job, const RecoveryOps& ops) {
    auto reuse = [&](RecoveryMark& m) {
        if (m.id != r.id || m.version != r.version || m.journal_revision != r.journal_revision ||
            m.path != r.path || m.identity != r.identity || m.file.empty() || !ops.exists(m.file)) return Kept::none;
        if (m.described) return ops.verify && ops.verify(m) ? Kept::durable : Kept::none;
        if (!ops.verify_payload || !ops.verify_payload(m)) return Kept::none;
        // Keep a verified raw payload singular across retries. Retrying its small manifest must
        // not turn a metadata failure into a durable/replayable result.
        try { ops.describe(m.file); m.described = true; } catch (const std::exception&) {}
        ops.store_mark(m);
        return m.described ? Kept::durable : Kept::raw;
    };
    try {
        if (const auto kept = reuse(job); kept != Kept::none) return kept;
        RecoveryMark mark;
        if (ops.load_mark(&mark)) {
            if (const auto kept = reuse(mark); kept != Kept::none) { job = mark; return kept; }
        }
        const std::wstring p = ops.new_file();
        if (ops.write_payload(p)) {
            job = RecoveryMark{p, r.id, r.version, false, r.journal_revision, r.path, r.identity};
            try { ops.describe(p); job.described = true; } catch (const std::exception&) {}
            ops.store_mark(job);
            return job.described ? Kept::durable : Kept::raw;
        }
    } catch (const std::exception&) {}
    return Kept::none;
}
}  // namespace refcore
