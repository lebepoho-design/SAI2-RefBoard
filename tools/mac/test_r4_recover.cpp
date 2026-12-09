// R4: the recover transaction of the shared production core (refcore::recover_transaction, called
// by management.cpp recover_board). FakeDoc stands in for DocRefs under boards_lock; the steps
// simulate user edits arriving during each I/O window.
#include <stdexcept>
#include <string>
#include "mac_check.h"
#include "refcore.h"

struct FakeDoc {
    bool live = true, previewing = false;
    uint64_t content = 5, saved = 5, epoch = 2;
    int decodes = 0, flushes = 0, commits = 0, applies = 0;
    bool applied_board = false;
};

struct Hooks {
    std::function<void(FakeDoc&)> during_decode, during_flush, during_commit;
    bool flush_result = true;
    bool own_epoch = false;
    std::wstring flush_problem;
};

static refcore::RecoverSteps steps(FakeDoc& d, Hooks& h) {
    refcore::RecoverSteps s;
    s.observe = [&d] {
        refcore::DocVersion v;
        v.live = d.live; v.previewing = d.previewing; v.content = d.content; v.saved = d.saved; v.epoch = d.epoch;
        return v;
    };
    s.decode = [&d, &h] { ++d.decodes; if (h.during_decode) h.during_decode(d); };
    s.flush = [&d, &h](std::wstring* problem, uint64_t* own_epoch) {
        ++d.flushes;
        if (h.during_flush) h.during_flush(d);
        if (h.own_epoch && d.epoch==*own_epoch) *own_epoch=++d.epoch;
        *problem = h.flush_problem;
        return h.flush_result;
    };
    s.commit = [&d, &h](bool, const std::function<bool()>& unchanged) {
        if (!unchanged()) throw std::runtime_error("changed before commit");
        if (h.during_commit) h.during_commit(d);
        ++d.commits;
    };
    s.apply = [&d](const std::function<bool()>& unchanged) {
        if (!unchanged()) throw std::runtime_error("changed after commit");
        ++d.applies;
        d.applied_board = true;
        ++d.content; d.saved = d.content; ++d.epoch;
    };
    return s;
}

static bool run(FakeDoc& d, Hooks& h, std::string* error = nullptr) {
    try {
        refcore::recover_transaction(steps(d, h));
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
}

static void characterization() {
    {
        FakeDoc d; Hooks h;
        CHECK("char: unchanged document: recovered and applied", run(d, h) && d.commits == 1 && d.applies == 1 && d.applied_board);
    }
    {
        FakeDoc d; Hooks h;
        h.during_decode = [](FakeDoc& x) { ++x.content; };
        CHECK("char: edit during decode cancels before saving", !run(d, h) && d.flushes == 0 && d.commits == 0 && d.applies == 0 && d.content == 6);
    }
    {
        FakeDoc d; Hooks h;
        d.previewing = true;
        CHECK("char: crop preview refuses", !run(d, h) && d.decodes == 0);
    }
    {
        FakeDoc d; Hooks h;
        h.flush_result = false; h.flush_problem = L"-";
        CHECK("char: current board not kept: cancelled before commit", !run(d, h) && d.commits == 0 && d.applies == 0);
    }
    {
        FakeDoc d; Hooks h;
        h.flush_result = false; h.flush_problem = L"recovery.refs";
        CHECK("char: current board in a recovery copy: recovery proceeds", run(d, h) && d.commits == 1 && d.applies == 1);
    }
    {
        FakeDoc d; Hooks h;
        h.during_commit = [](FakeDoc& x) { ++x.content; };
        CHECK("char: edit during commit: not applied, edit kept", !run(d, h) && d.applies == 0 && !d.applied_board && d.content == 6);
    }
    {
        FakeDoc d; Hooks h;
        h.during_flush = [](FakeDoc& x) { x.live = false; };
        CHECK("char: closed during flush: cancelled", !run(d, h) && d.commits == 0);
    }
}

int main() {
    characterization();
    {
        FakeDoc d;Hooks h;h.during_flush=[](FakeDoc& x){++x.content;};
        CHECK("R4 edits during flush cancel without replacing live board", !run(d,h) && d.commits==0 && d.applies==0 && d.content==6);
    }
    {
        FakeDoc d;Hooks h;h.during_flush=[](FakeDoc& x){++x.epoch;};
        CHECK("R4 external epoch change during flush cancels", !run(d,h) && d.commits==0 && d.applies==0);
    }
    {
        FakeDoc d;Hooks h;d.saved=4;
        CHECK("R4 successful flush must actually save chosen content", !run(d,h) && d.commits==0 && d.applies==0);
    }
    {
        FakeDoc d;Hooks h;h.own_epoch=true;
        CHECK("R4 flush own epoch advance is authorized explicitly", run(d,h) && d.applies==1);
    }
    {
        FakeDoc d;Hooks h;auto s=steps(d,h);s.has_selection=true;s.selection=s.observe();++d.content;
        bool cancelled=false;try{refcore::recover_transaction(s);}catch(const std::exception&){cancelled=true;}
        CHECK("R4 edit after selection before decode cannot be recaptured", cancelled && d.flushes==0 && d.applies==0);
    }
    return DONE();
}
