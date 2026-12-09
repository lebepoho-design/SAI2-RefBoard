#pragma once
// Worker threads for one short job (decoding refs, rendering row bands).
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#ifdef REFBOARD_TEST
inline int test_thread_fail_at = 0;  // tests: the Nth extra worker fails to start (0: never)
inline int test_thread_starts = 0;
inline int test_thread_faults = 0;
#endif
template <class F, class... A> std::thread spawn_worker(F&& f, A&&... a) {
#ifdef REFBOARD_TEST
    if (++test_thread_starts == test_thread_fail_at) {
        ++test_thread_faults;
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again), "injected thread start failure");
    }
#endif
    return std::thread(std::forward<F>(f), std::forward<A>(a)...);
}
// Every started thread is joined whatever happens: a joinable std::thread destroyed while unwinding
// calls std::terminate and takes SAI with it. start() is false when a thread (or its slot) could not
// be had; the caller then does that share of the work on the current thread.
struct Workers {
    std::vector<std::thread> pool;
    Workers() = default;
    Workers(const Workers&) = delete;
    ~Workers() { join(); }
    void join() { for (auto& t : pool) if (t.joinable()) t.join(); }
    template <class F, class... A> bool start(F&& f, A&&... a) {
        try {
            pool.reserve(pool.size() + 1);  // the slot first: storing the started thread cannot fail
            pool.push_back(spawn_worker(std::forward<F>(f), std::forward<A>(a)...));
            return true;
        } catch (const std::exception&) {  // std::system_error from the thread, bad_alloc from the vector
            return false;
        }
    }
};
