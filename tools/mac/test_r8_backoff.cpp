// R8: load retry back-off and NOTICE_WAITING decisions of the shared production core, with a
// controlled clock (milliseconds, wrapping like GetTickCount). The production constants
// refcore::LOAD_FAST_TRIES / LOAD_PATIENCE_MS are used as they are (10 s), never overridden.
#include "mac_check.h"
#include "refcore.h"

using refcore::LoadResult;

static void characterization() {
    refcore::LoadBackoff b;
    uint32_t t = 1000;
    CHECK("char: a fresh document is due", refcore::load_due(b, t));
    CHECK("char: patience is the production 10 s", refcore::LOAD_PATIENCE_MS == 10000 && refcore::LOAD_FAST_TRIES == 6);
    int notices = 0;
    for (int i = 0; i < 5; ++i) notices += refcore::load_failed(b, LoadResult::low_memory, t += 500);
    CHECK("char: five low_memory reads: no notice, still due", notices == 0 && refcore::load_due(b, t + 1));
    notices += refcore::load_failed(b, LoadResult::low_memory, t += 500);
    CHECK("char: sixth low_memory read announces once", notices == 1);
    CHECK("char: then waits the 10 s", !refcore::load_due(b, t + 9999) && refcore::load_due(b, t + 10000));
    refcore::load_succeeded(b);
    CHECK("char: success resets the count", b.tries == 0 && refcore::load_due(b, t + 1));
    refcore::LoadBackoff m;
    for (int i = 0; i < 6; ++i) refcore::load_failed(m, LoadResult::low_memory, 5000);
    refcore::load_retry_requested(m);
    CHECK("char: manual retry is due at once", refcore::load_due(m, 5001));
    refcore::LoadBackoff d;
    CHECK("char: damaged source announces", refcore::load_failed(d, LoadResult::damaged, 100));
    refcore::LoadBackoff w;
    w.tries = 6; w.at = 0xFFFFF000u;  // clock wraps during the wait
    CHECK("char: the wait survives the tick counter wrapping", !refcore::load_due(w, 0x00000100u) && refcore::load_due(w, 0xFFFFF000u + 10000u));
}

int main() {
    characterization();
    refcore::LoadBackoff b; uint32_t t=100;
    for(int i=0;i<6;++i) refcore::load_failed(b,LoadResult::low_memory,t+=500);
    t+=10000;
    CHECK("R8 memory to I/O transition notifies once", refcore::load_failed(b,LoadResult::retry,t));
    CHECK("R8 I/O after memory restarts ten second wait", !refcore::load_due(b,t+9999) && refcore::load_due(b,t+10000));
    CHECK("R8 repeated I/O deduplicates notice", !refcore::load_failed(b,LoadResult::retry,t+=10000));
    CHECK("R8 every I/O failure updates time", !refcore::load_due(b,t+9999));
    refcore::load_succeeded(b);
    for(int i=0;i<5;++i) CHECK("R8 I/O uses bounded fast retries", !refcore::load_failed(b,LoadResult::retry,t+=500));
    CHECK("R8 sixth I/O failure announces after success reset", refcore::load_failed(b,LoadResult::retry,t+=500));
    refcore::load_retry_requested(b);
    CHECK("R8 manual retry resets notice state", !refcore::load_failed(b,LoadResult::retry,t+1));
    refcore::LoadBackoff a;
    for(int i=0;i<6;++i) refcore::load_aborted(a,t+=500);
    CHECK("R8 exceptional attempts also back off", !refcore::load_due(a,t+9999));
    return DONE();
}
