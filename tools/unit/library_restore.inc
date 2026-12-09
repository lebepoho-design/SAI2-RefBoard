// CC 2026-11-11: baseline 0.5.3 refs_test steps that library_regress.inc dropped or shortened,
// restored against the library target. Every name is prefixed "restored"; REFS-TEST-MAPPING.md maps
// each to its 0.5.3 assertion. Same real refsfile.cpp/library.cpp paths, no test-only shortcuts.
    { // 0.5.3 F1 "reload": reopened BEFORE any background pass ran; the earlier close's queued job must
      // be written first and then loaded (0.5.3 finish_load ran work_queue for the file first).
      auto a=fresh(L"reload-q.sai2");auto& first=open_board(a,false);add(first,-500);test_sync();test_sync();add(first,-600);
      HANDLE lock=lock_library();std::wstring where;flush_refs(first,&where);CloseHandle(lock);boards.clear();
      auto& second=open_board(a,false);test_sync();
      yes("restored reload: reopening before any pass writes queued edits first, then loads them",second.loaded&&second.refs.size()==2);
      yes("restored reload: earlier close's queued job finished",test_retries()==0);
      add(second,-700);yes("restored reload: next edit commits on top without conflict",flush_refs(second)&&lib_count(a)==3&&!second.doc->library_blocked);}
    { // 0.5.3 F1 "reopen": the earlier close is still failing when the project is opened again. The old
      // job ends at reopen with its edits in a recovery copy; it never overwrites the new board later.
      auto a=fresh(L"reopen-q.sai2");auto& first=open_board(a,false);add(first,-500);test_sync();test_sync();
      first.refs[0]->x=-600;++first.content_version;HANDLE lock=lock_library();std::wstring where;
      yes("restored reopen: first close fails and its job is queued",!flush_refs(first,&where)&&test_retries()==1);boards.clear();
      test_last_notice=-1;auto& second=open_board(a,false);test_sync();
      yes("restored reopen: old job ended at reopen, its edits kept in the recovery copy",test_retries()==0&&count_in(where)==1);
      yes("restored reopen: reopened board loads the committed board and is told about the copy",second.loaded&&second.refs.size()==1&&test_last_notice==NOTICE_RECOVERY);
      CloseHandle(lock);add(second,-700);add(second,-800);
      yes("restored reopen: new document saves",flush_refs(second)&&lib_count(a)==3);
      test_sync();yes("restored reopen: old retry does not overwrite it",lib_count(a)==3&&test_retries()==0);}
    { // 0.5.3 "export, closed at once"
      auto a=fresh(L"quick.sai2",1),png=fresh(L"quick.png");auto old=load(a+L".refs");auto& b=open_board(a,false);test_sync();
      host_path=png;std::wstring where;
      yes("restored export, closed at once: close succeeds, nothing to warn about",b.loaded&&flush_refs(b,&where)&&where.empty());
      yes("restored export, closed at once: no .png.refs",!exists(png+L".refs"));
      yes("restored export, closed at once: the project's .refs keeps its bytes",load(a+L".refs")==old);
      yes("restored export, closed at once: migrated board is durable in the project's library",lib_count(a)==1);}
    { // 0.5.3 "project again": exported, edited meanwhile, saved as the same project again
      auto a=fresh(L"back.sai2",1),png=fresh(L"back.png");auto old=load(a+L".refs");auto& b=open_board(a,false);test_sync();
      host_path=png;add(b,-500);test_sync();test_sync();host_path=a;test_sync();
      yes("restored project again: the edit made meanwhile is in the project's library",lib_count(a)==2&&b.content_version==b.saved_version);
      yes("restored project again: no .png.refs",!exists(png+L".refs"));
      yes("restored project again: the project's .refs keeps its bytes",load(a+L".refs")==old);}
    { // 0.5.3 "export, then edit / then close / opening the project again"
      auto a=fresh(L"art2.sai2",1),png=fresh(L"art2.png");auto old=load(a+L".refs");auto& b=open_board(a,false);test_sync();add(b,-500);test_sync();
      host_path=png;test_sync();add(b,-600);test_sync();
      yes("restored export, then edit: the project's .refs is not written either",load(a+L".refs")==old);
      std::wstring where;const bool closed=flush_refs(b,&where);
      yes("restored export, then close: durable, no .png.refs",closed&&!exists(png+L".refs"));
      yes("restored export, then close: the project's .refs keeps its bytes",load(a+L".refs")==old);
      yes("restored export, then close: nothing queued to write later",test_retries()==0);
      boards.clear();auto& again=open_board(a,false);test_sync();
      yes("restored export: opening the project again loads every ref from the library",again.loaded&&again.refs.size()==3);}
    { // 0.5.3 "back on the protected path: still not overwritten"
      auto a=fresh(L"prot4.sai2"),to=fresh(L"prot5.sai2");auto junk=Bytes{'n','o','t','r','e','f','s'};save(L"prot4.sai2.refs",junk);
      auto& b=open_board(a,true);b.doc->path=a;b.doc->protected_file=a+L".refs";add(b,-500);test_no_aside=true;test_sync();
      host_path=to;test_sync();add(b,-600);host_path=a;test_sync();test_sync();
      yes("restored back on the protected path: legacy still byte-exact",load(a+L".refs")==junk);test_no_aside=false;}
    { // 0.5.3 "untitled export, then saved as a project: counted saved"
      auto png=fresh(L"sketch2.png"),later=fresh(L"sketch2.sai2");auto& b=open_board(L"",false);add(b,-500);add(b,-600);host_path=png;test_sync();test_sync();
      host_path=later;test_sync();test_sync();
      yes("restored untitled export, then saved as a project: counted saved at the project path",b.loaded&&b.content_version==b.saved_version&&b.saved_path==later&&lib_count(later)==2);}
    test_forget_retries();
    // 0.5.3 project-path assertions verbatim (library_regress.inc shortened the extension lists)
    yes("restored project path: .sai2", is_project_path(L"C:\\a\\b.sai2"));
    yes("restored project path: case does not matter", is_project_path(L"C:\\a\\B.SAI2") && is_project_path(L"C:\\a\\b.Sai") && is_project_path(L"C:\\a\\b.PSD") && is_project_path(L"C:\\a\\b.psb"));
    yes("restored project path: images and unknown formats are not", !is_project_path(L"C:\\a\\b.png") && !is_project_path(L"C:\\a\\b.JPG") && !is_project_path(L"C:\\a\\b.jpeg") &&
        !is_project_path(L"C:\\a\\b.bmp") && !is_project_path(L"C:\\a\\b.tga") && !is_project_path(L"C:\\a\\b.tif") && !is_project_path(L"C:\\a\\b.tiff") &&
        !is_project_path(L"C:\\a\\b.webp") && !is_project_path(L"C:\\a\\b.xyz"));
    yes("restored project path: only the last extension counts", !is_project_path(L"C:\\a\\b.sai2.png") && is_project_path(L"C:\\a\\b.png.sai2"));
    yes("restored project path: a dot in a folder name is no extension", !is_project_path(L"C:\\work.sai2\\picture") && !is_project_path(L"C:/work.sai2/picture"));
    yes("restored project path: none, trailing dot, untitled", !is_project_path(L"C:\\a\\b") && !is_project_path(L"C:\\a\\b.sai2.") && !is_project_path(L""));
