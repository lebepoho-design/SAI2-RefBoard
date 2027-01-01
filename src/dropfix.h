#pragma once
// Fix mismatched image extensions (e.g. QQ NT saving JPEGs as .png, or .jfif/.webp/GIF) when
// files are dropped onto SAI2 to open a new canvas. Matching files and non-image formats are
// passed through untouched.
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace dropfix {

// Read every path from an HDROP (including .sai2, .psd, etc.) in original order.
std::vector<std::wstring> hdrop_all_files(HDROP drop);

// Build a Unicode DROPFILES HGLOBAL suitable for WM_DROPFILES or OLE CF_HDROP.
HDROP build_hdrop(const std::vector<std::wstring>& files, POINT pt, BOOL nc);

// Inspect dropped files destined for SAI2. Returns true iff at least one path was rewritten to
// a format-matched temporary copy/conversion; non-mismatched paths remain untouched in *out.
bool prepare_sai_drop_files(const std::vector<std::wstring>& in, std::vector<std::wstring>* out);

// If any path in `drop` needs fixing for SAI2, returns a new HDROP preserving pt/fNC and all
// other paths; caller owns the returned handle. Returns nullptr when nothing needed fixing.
HDROP rewrite_hdrop_for_sai(HDROP drop);

// COM IDataObject wrapper serving CF_HDROP from `fixed_files` and delegating other formats to `inner`.
IDataObject* create_fixed_drop_data_object(IDataObject* inner, std::vector<std::wstring> fixed_files);

// Forward a non-RefBoard OLE Drop to SAI2's IDropTarget. Unmodified drops go straight to
// inner->Drop; fixed drops cleanly refresh inner's cached DragEnter STGMEDIUM first.
HRESULT forward_sai_drop(IDropTarget* inner, IDataObject* d, DWORD keys, POINTL pt, DWORD* effect, DWORD offered_effect);

// Test hooks: isolate temp output directory and pruning age.
void set_temp_dir_for_test(const std::wstring& dir);
void set_prune_age_seconds_for_test(uint64_t secs);

}  // namespace dropfix
