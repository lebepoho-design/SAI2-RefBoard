#pragma once
#include <cstdint>
#include <mutex>
#include <new>
// Admission includes resident images and concurrent decoder working sets. Reservations live with
// RefImage, including images in history/snapshots, rather than with a board or a decode job.
namespace image_memory {
inline std::mutex lock;
inline uint64_t total=0;
#ifdef REFBOARD_TEST
inline uint64_t single_limit_override=0,total_limit_override=0;
#endif
inline uint64_t single_limit(){
#ifdef REFBOARD_TEST
    if(single_limit_override)return single_limit_override;
#endif
    return 1536ull<<20;
}
inline uint64_t total_limit(){
#ifdef REFBOARD_TEST
    if(total_limit_override)return total_limit_override;
#endif
    return 2ull<<30;
}
struct Lease {
    uint64_t bytes=0;
    ~Lease(){std::lock_guard<std::mutex> g(lock);total-=bytes;}
    bool resize(uint64_t n){std::lock_guard<std::mutex> g(lock);
        if(n>bytes&&(n>single_limit()||n-bytes>total_limit()||total>total_limit()-(n-bytes)))return false;
        total=total-bytes+n;bytes=n;return true;}
    void transfer_to(Lease& to,uint64_t n){std::lock_guard<std::mutex> g(lock);bytes-=n;to.bytes+=n;}
};
inline uint64_t used(){std::lock_guard<std::mutex> g(lock);return total;}
}
