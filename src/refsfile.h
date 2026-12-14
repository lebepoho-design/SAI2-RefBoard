#pragma once
#include <cstdint>
#include <string>
#include "refcore.h"

// Load each document's "<path>.refs" when it opens and keep it up to date afterwards.
void start_persistence();
#include <memory>
#include <vector>
struct RefImage;
void decode_refs_snapshot(const std::vector<unsigned char>&,std::vector<std::unique_ptr<RefImage>>*,int*,int*);
void validate_refs_snapshot(const std::vector<unsigned char>&);
struct Board;
// The document's last view is going away, its objects still valid: write what is not on disk yet,
// on this thread, now. Takes boards_lock itself: the caller must not hold it. False if it could not
// be written: the background loop keeps trying, and *problem names the recovery copy, or "-" if
// even that failed. A document that is an image now (see is_project_path) gets no sidecar: false
// with the recovery copy that holds refs edited since the last project sidecar, true if none were.
bool flush_refs(Board& b, std::wstring* problem = nullptr, uint64_t* close_epoch = nullptr,
                const refcore::OwnerToken& authority = {}, refcore::FlushOutcome* outcome = nullptr);
bool flush_all_refs(std::wstring* problem = nullptr);
// In-process project coordination gate; all calls MUST hold boards_lock (S).
refcore::ProjectGate& refs_project_gate();
#include <functional>
// Serialize a recovery commit and its live generation settlement with persistence writers.
// The callback must not dispatch/wait on UI work or call flush_refs.
void with_refs_writer(const std::function<void()>& work);
// SAI's document/view objects belong to its UI thread. A worker that has to read one (management tasks)
// sets this to a function running the read on that thread and waiting for it; unset, the calling thread
// reads. flush_refs() reads the live path through it, never while holding boards_lock.
extern thread_local std::function<void(const std::function<void()>&)> host_reads_on;
// The user asked to try loading this document's references again now (资料库状态): ends the
// resource back-off and the hold on a damaged source. The next background pass reads once more.
void retry_refs_load(Board& b);
enum { NOTICE_DAMAGED, NOTICE_RECOVERY, NOTICE_WAITING, NOTICE_DEFERRED_MOVE, NOTICE_IMAGE_FAILED };  // WM_RB_NOTICE's wParam

// Does a document at this path keep a "<path>.refs"? Only documents SAI2 saves as editable,
// layered files do (0.5.2). Up to 0.5.1 any path did, so saving or exporting the picture as
// PNG, JPEG ... left a "<image>.refs" beside it. Case does not matter.
//   .sai2  SAI2's own format: the one the docs and every test use ("picture.sai2.refs").
//   .sai   SAI Ver.1 documents, which SAI2 opens and keeps editing.
//   .psd   Photoshop documents, which SAI2 opens and saves with their layers; up to 0.5.1 they
//   .psb   got sidecars like any path, so existing "<name>.psd.refs" must keep loading.
// Everything else is not a project: PNG, JPEG, BMP, TGA, TIFF, WebP and formats we do not know,
// as well as no extension at all. Their refs stay in memory (see refsfile.cpp).
#define REFBOARD_PROJECT_FORMATS 1
inline bool is_project_path(const std::wstring& path) {
    const size_t name = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (name != std::wstring::npos && dot < name)) return false;
    std::wstring ext = path.substr(dot + 1);
    for (wchar_t& c : ext)
        if (c >= L'A' && c <= L'Z') c = wchar_t(c - L'A' + L'a');
    return ext == L"sai2" || ext == L"sai" || ext == L"psd" || ext == L"psb";
}
