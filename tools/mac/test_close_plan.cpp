// R1 R3 R6: what closing the last view on the UI thread writes (refcore::plan_ui_close, called by
// refsfile.cpp flush_refs) and how a close journal is replayed (refcore::journal_replay_base,
// called by refsfile.cpp finish_load).
#include "mac_check.h"
#include "refcore.h"
#include <stdexcept>

using refcore::CloseAction;

static refcore::CloseState loaded_project(uint64_t revision) {
    refcore::CloseState s;
    s.path_ok = true; s.project = true; s.same_binding = true; s.loaded = true; s.had_path = true; s.revision = revision;
    return s;
}

static void characterization() {
    refcore::CloseState s = loaded_project(4);
    CHECK("char: saved, same binding: nothing to write", refcore::plan_ui_close(s).action == CloseAction::nothing);
    s.unsaved = true;
    auto p = refcore::plan_ui_close(s);
    CHECK("char: edited bound project: journal from N", p.action == CloseAction::journal && !p.new_id && p.commit_expected == 4 &&
                                                           p.journal_revision == 5 && p.queue_commit && !p.resolve_supersede);
    s = loaded_project(7);
    s.same_binding = false;  // live host save-as to another project
    p = refcore::plan_ui_close(s);
    CHECK("char: named save-as: new branch from 0", p.action == CloseAction::journal && p.new_id && p.commit_expected == 0 && p.journal_revision == 1 &&
                                                       p.resolve_supersede && p.clear_supersedes && p.rebind_path);
    s = loaded_project(0);
    s.same_binding = false; s.had_path = false;  // untitled, never committed, first save
    p = refcore::plan_ui_close(s);
    CHECK("char: untitled first save at 0 keeps ID, journal 1", p.action == CloseAction::journal && !p.new_id && p.commit_expected == 0 &&
                                                                   p.journal_revision == 1 && p.resolve_supersede && p.rebind_path);
    s = loaded_project(3);
    s.project = false; s.same_binding = true; s.unsaved = true;  // exported PNG: keeps its binding
    p = refcore::plan_ui_close(s);
    CHECK("char: exported image keeps binding, journal from N", p.action == CloseAction::journal && !p.rebind_path && !p.new_id &&
                                                                   p.commit_expected == 3 && p.journal_revision == 4);
    refcore::JournalCandidate c;
    c.journal_revision = 1;
    uint64_t base = 99;
    CHECK("char: new-branch journal replays from 0", refcore::journal_replay_base(c, &base) && base == 0);
}

int main() {
    characterization();
    auto s=loaded_project(7);s.same_binding=false;s.had_path=false;
    const auto p=refcore::plan_ui_close(s);
    CHECK("R6 untitled first save preserves N in journal and commit", !p.new_id && p.commit_expected==7 && p.journal_revision==8);
    refcore::JournalCandidate c; c.journal_revision=8;c.library_has_id=true;c.library_revision=7;c.library_untitled=true;
    uint64_t base=99;
    CHECK("R6 first save journal replays from verified untitled N", refcore::journal_replay_base(c,&base) && base==7);
    c.library_untitled=false;
    CHECK("R6 named ID cannot masquerade as first save", !refcore::journal_replay_base(c,&base));
    c.library_untitled=true;c.library_revision=6;
    CHECK("R6 stale generation cannot replay", !refcore::journal_replay_base(c,&base));
    c.journal_revision=1;c.library_revision=7;
    CHECK("R6 generation one cannot reset existing ID", !refcore::journal_replay_base(c,&base));
    s=loaded_project(4);s.path_ok=false;s.unsaved=true;
    const auto bad_path=refcore::plan_ui_close(s);
    CHECK("R1 failed identity preserves path independent snapshot", bad_path.action==CloseAction::unbound_recovery && !bad_path.queue_commit && !bad_path.resolve_supersede);
    int captures=0,queries=0;refcore::CloseState state;
    auto captured=refcore::prepare_ui_close(state,[&]{++captures;state.loaded=true;state.unsaved=true;},[&]{
        CHECK("R1 capture precedes throwing path query", captures==1);++queries;throw std::runtime_error("identity unavailable");
    });
    CHECK("R1 thrown path query reaches recovery plan", queries==1 && captured.action==CloseAction::unbound_recovery);
    s=loaded_project(9);s.loaded=false;s.unsaved=false;s.same_binding=false;
    auto partial=refcore::plan_ui_close(s);
    CHECK("R3 loading without edits preserves binding", partial.action==CloseAction::nothing && !partial.queue_commit && !partial.rebind_path);
    s.unsaved=true;partial=refcore::plan_ui_close(s);
    CHECK("R3 loading edits are independent recovery only", partial.action==CloseAction::incremental_recovery && !partial.queue_commit &&
          !partial.resolve_supersede && !partial.rebind_path && !partial.new_id);
    return DONE();
}
