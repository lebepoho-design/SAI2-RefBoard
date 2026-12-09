// Calls actual Board/refgeom code; host reads are the only simulated boundary. No desktop/input.
#include <cstdio>
#include <cmath>
#include <cstring>
#include "board.h"
#include "management.h"
#ifndef REFBOARD_REAL_MANAGEMENT
void install_management(HWND) {}
void position_management(HWND) {}
HMENU management_menu() { return nullptr; }
bool is_management_command(int) { return false; }
void run_management_command(HWND, int) {}
void show_management(HWND) {}
#endif
RefImage::~RefImage() {}
static sai::View host_view;
static std::wstring document_path;
static int document_path_reads;
static int host_tool = 1, host_edit_mode = 0;
thread_local bool composing = false;
#ifndef REFBOARD_REAL_VIEWHOOK  // rotation_test.cpp links the real src/viewhook.cpp
void view_press() {}
#endif
void open_refs_dialog(HWND) {}
#ifndef REFBOARD_REAL_LOAD
bool flush_refs(Board&, std::wstring*, uint64_t*, const refcore::OwnerToken&, refcore::FlushOutcome*) { return true; }
#endif
void trim_ref_memory() {}
const Level& RefImage::source_for(double) { return levels.front(); }
int Blit::draw(HDC) const { return 0; }
namespace sai {
uintptr_t view_doc(uintptr_t) { return 1; }
std::wstring doc_path(uintptr_t) { ++document_path_reads;return document_path; }
int edit_mode() { return host_edit_mode; }
int current_tool() { return host_tool; }
bool View::operator==(const View& o) const { return memcmp(this,&o,sizeof o)==0; }
bool read_view(uintptr_t, HWND, View* v) { *v = host_view; return true; } }
static int failures;
static void check(const char* name, bool ok) { printf("%s %s\n",ok?"PASS":"FAIL",name); failures += !ok; }
static bool close_to(double a,double b) { return std::abs(a-b)<1e-7; }
static bool equal(const RefFrame& a,const RefFrame& b) { return close_to(a.cx,b.cx)&&close_to(a.cy,b.cy)&&close_to(a.ax,b.ax)&&close_to(a.ay,b.ay)&&close_to(a.bx,b.bx)&&close_to(a.by,b.by); }
static sai::View view(double deg,double z=2) {
    double c=cos(deg*acos(-1)/180)*z,s=sin(deg*acos(-1)/180)*z;
    sai::View v{{c,s,-s,c},{300,200},{500,400},1600,1000}; return v;
}
static HMENU observed_menu;
static int fixed_command, free_command, fixed_checked, free_checked;
static bool fixed_enabled, free_enabled;
static bool forbidden_menu;
static BOOL inspect_popup(HMENU menu, UINT, int, int, HWND, LPTPMPARAMS) {
    fixed_command=free_command=0;fixed_checked=free_checked=0;forbidden_menu=false;
    for (int i=0;i<GetMenuItemCount(menu);++i) {
        wchar_t text[200]{};GetMenuStringW(menu,i,text,200,MF_BYPOSITION);
        UINT id=GetMenuItemID(menu,i),state=GetMenuState(menu,i,MF_BYPOSITION);
        if (wcscmp(text,L"全部固定在屏幕")==0) {fixed_command=id;fixed_checked=state&MF_CHECKED;fixed_enabled=!(state&(MF_GRAYED|MF_DISABLED));}
        if (wcscmp(text,L"全部不固定在屏幕")==0) {free_command=id;free_checked=state&MF_CHECKED;free_enabled=!(state&(MF_GRAYED|MF_DISABLED));}
        forbidden_menu |= wcsstr(text,L"置于顶层") || wcsstr(text,L"置于底层");
    }
    return 0;
}
#include "../../src/board.cpp"
#include "../../src/input.cpp"
bool ref_pixels(const RefImage&,std::vector<uint32_t>*) {return false;}
std::unique_ptr<RefImage> image_from_pixels(int,int,const uint32_t*,std::string*) {return nullptr;}
#define TrackPopupMenuEx inspect_popup
#include "../../src/refmenu.cpp"
#undef TrackPopupMenuEx
static void add_image(Board& b,const double* at=nullptr) {
    std::vector<std::unique_ptr<RefImage>> items;
    auto r=std::make_unique<RefImage>();r->w=80;r->h=40;items.push_back(std::move(r));
    b.add(std::move(items),at);
}
int main(int argc,char** argv) {
    if (argc>1 && strcmp(argv[1],"--expect-fixed")==0) {
        Board child(nullptr,0,std::make_shared<DocRefs>());host_view=view(0);add_image(child);
        return child.refs[0]->fixed_size ? 0 : 7;
    }
    Board b(nullptr,0,std::make_shared<DocRefs>());
    host_view=view(0); sai::View v; b.ref_view(&v);
    RefImage r; r.w=80;r.h=40;r.set_center(400,200);r.set_rot(30);
    auto before=r.frame(v);
    host_view=view(90);b.ref_view(&v);
    auto f=r.frame(v);
    check("nonfixed center follows view rotation",close_to(f.cx,500)&&close_to(f.cy,600));
    check("own 30 plus view 90 gives 120 degrees",close_to(f.ax,-80)&&close_to(f.ay,80*sqrt(3)));
    host_view=view(-45);host_view.center[0]=120;host_view.center[1]=75;b.ref_view(&v);
    double px,py;sai::to_client_d(host_view,r.center_x(),r.center_y(),&px,&py);f=r.frame(v);
    check("rotation around changed center follows actual view",close_to(f.cx,px)&&close_to(f.cy,py));
    host_view=view(0);b.ref_view(&v);
    check("rotation reset returns exactly",equal(before,r.frame(v)));
    // Mirroring still leaves references unflipped and unmoved at the toggle.
    host_view.m[0]=-2;b.ref_view(&v);
    check("mirror remains ignored",equal(before,r.frame(v)));
    host_view.center[0]+=20;b.ref_view(&v);
    check("pan while mirrored follows screen direction",close_to(r.frame(v).cx,before.cx+40));
    host_view=view(0);b.ref_view(&v);
    check("unmirror resets without drift",equal(before,r.frame(v)));
    for (double deg : {90.,-47.,180.,0.}) {
        host_view=view(deg,1.7);b.ref_view(&v);
        r.set_rot(23);auto start=r.frame(v);
        r.set_fixed_size(true,v);
        check("pin preserves all six frame coordinates",equal(start,r.frame(v)));
        auto pinned=r.frame(v);
        check("fixed ignores rotation pan zoom",equal(pinned,r.frame(view(-125,.3))));
        r.set_fixed_size(false,v);
        check("unpin preserves all six frame coordinates",equal(start,r.frame(v)));
        for (int i=0;i<1000;++i) {r.set_fixed_size(true,v);r.set_fixed_size(false,v);}
        check("1000 mode roundtrips do not drift",equal(start,r.frame(v)));
    }
    // Review's exact mirrored pivot sequence, through the real Board/flat_view path.
    {
        Board pivot(nullptr,0,std::make_shared<DocRefs>());RefImage image;
        image.w=80;image.h=40;image.set_center(600,300);
        host_view=view(0,1);host_view.m[0]=-1;pivot.ref_view(&v);
        auto start=image.frame(v);
        check("review mirror pivot starts at known screen point",close_to(start.cx,800)&&close_to(start.cy,500));
        host_view={{0,1,1,0},{500,1000},{500,400},1600,1000};pivot.ref_view(&v);
        check("mirrored rotation retains clockwise axis",close_to(image.frame(v).ax,0)&&close_to(image.frame(v).ay,80));
        host_view={{-1,0,0,1},{300,200},{500,400},1600,1000};pivot.ref_view(&v);
        check("review mirror pivot roundtrip returns full frame",equal(start,image.frame(v)));
        check("review mirror pivot returns reference center",close_to(v.center[0],300)&&close_to(v.center[1],200));
    }
    // Generate host views about several pivots; no implementation of flat_view in the test.
    for (double angle : {33.,-71.,150.}) for (double pivot_x : {200.,800.}) {
        Board pivot(nullptr,0,std::make_shared<DocRefs>());RefImage image;
        image.w=80;image.h=40;image.set_center(600,300);image.set_rot(17);
        host_view=view(0,1.3);host_view.m[0]=-host_view.m[0];host_view.m[2]=-host_view.m[2];
        const sai::View initial=host_view;pivot.ref_view(&v);auto start=image.frame(v);
        double anchor_x,anchor_y;sai::to_client_d(initial,pivot_x,350,&anchor_x,&anchor_y);
        for (int repeat=0;repeat<50;++repeat) {
            for (double deg : {angle, -angle/2, 0.}) {
                host_view=view(deg,1.3);host_view.m[0]=-host_view.m[0];host_view.m[2]=-host_view.m[2];
                double actual_x,actual_y;sai::to_doc(host_view,anchor_x,anchor_y,&actual_x,&actual_y);
                host_view.center[0]+=pivot_x-actual_x;host_view.center[1]+=350-actual_y;
                pivot.ref_view(&v);
            }
        }
        check("mirrored multi-angle pivot loops do not drift",equal(start,image.frame(v)));
        host_view=view(angle,1.3);host_view.m[0]=-host_view.m[0];host_view.m[2]=-host_view.m[2];pivot.ref_view(&v);
        auto before_pan=image.frame(v);double raw_x0,raw_y0,raw_x1,raw_y1;
        sai::to_client_d(host_view,600,300,&raw_x0,&raw_y0);
        host_view.center[0]+=12;host_view.center[1]-=7;pivot.ref_view(&v);
        sai::to_client_d(host_view,600,300,&raw_x1,&raw_y1);auto after_pan=image.frame(v);
        check("rotated mirror pan retains host screen direction",close_to(after_pan.cx-before_pan.cx,raw_x1-raw_x0)&&close_to(after_pan.cy-before_pan.cy,raw_y1-raw_y0));
        double image_x,image_y,host_x,host_y;
        sai::to_doc(v,650,300,&image_x,&image_y);sai::to_doc(host_view,650,300,&host_x,&host_y);
        for(double& m:host_view.m)m*=1.7;
        double now_x,now_y;sai::to_doc(host_view,650,300,&now_x,&now_y);
        host_view.center[0]+=host_x-now_x;host_view.center[1]+=host_y-now_y;pivot.ref_view(&v);
        double shown_x,shown_y;sai::to_client_d(v,image_x,image_y,&shown_x,&shown_y);
        check("rotated mirror zoom keeps pointer anchor",close_to(shown_x,650)&&close_to(shown_y,300));
    }
    // The actual popup is inspected without ever displaying it or sending input.
    HWND test_window=CreateWindowExW(0,L"STATIC",L"SAI2 unit hidden",WS_POPUP,0,0,1000,800,nullptr,nullptr,nullptr,nullptr);
    auto owned=std::make_unique<Board>(test_window,0,std::make_shared<DocRefs>());
    Board& modes=*owned;boards[test_window]=std::move(owned);host_view=view(37);
    add_image(modes);add_image(modes);modes.refs[0]->locked=true;
    show_ref_menu(test_window,modes.refs[0]->id);
    check("top/bottom visible menu removed",!forbidden_menu);
    check("two explicit board mode commands",fixed_command&&free_command);
    auto* first=modes.refs.front().get();auto* last=modes.refs.back().get();
    modes.selected={first->id};auto version=modes.content_version;
    run_ref_command(modes,13);run_ref_command(modes,14);
    check("legacy top/bottom commands are inert",modes.refs.front().get()==first&&modes.refs.back().get()==last&&modes.content_version==version&&!first->keep_low);
    check("upgrade new image default is ordinary",!first->fixed_size&&!last->fixed_size);
    if (fixed_command&&free_command) {
        sai::View mv;modes.ref_view(&mv);auto frame=first->frame(mv);
        run_ref_command(modes,fixed_command);
        check("whole board includes locked and unselected",first->fixed_size&&last->fixed_size);
        check("whole board switch preserves geometry",equal(frame,first->frame(mv)));
        add_image(modes);check("file import default fixed",modes.refs.back()->fixed_size);
        double at[2]={-200,100};add_image(modes,at);check("paste/drop positioned add default fixed",modes.refs.back()->fixed_size);
        // A new process has no cached preference, using the same isolated LOCALAPPDATA.
        wchar_t exe[MAX_PATH]{};GetModuleFileNameW(nullptr,exe,MAX_PATH);
        std::wstring command=L"\""+std::wstring(exe)+L"\" --expect-fixed";
        STARTUPINFOW si{sizeof si};PROCESS_INFORMATION pi{};
        bool launched=CreateProcessW(nullptr,command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi);
        DWORD code=9;if(launched){WaitForSingleObject(pi.hProcess,10000);GetExitCodeProcess(pi.hProcess,&code);CloseHandle(pi.hThread);CloseHandle(pi.hProcess);}
        check("global preference survives fresh process",launched&&code==0);
        last->set_fixed_size(false,mv);show_ref_menu(test_window,first->id);
        check("single image override yields no false all-board check",!fixed_checked&&!free_checked);
        run_ref_command(modes,free_command);
        check("ordinary command reunifies every ref",std::all_of(modes.refs.begin(),modes.refs.end(),[](auto& r){return !r->fixed_size;}));
        add_image(modes,at);check("new positioned image follows ordinary preference",!modes.refs.back()->fixed_size);
    }
    // Actual mixed-group drag and resize helpers, no OS input or capture.
    host_view=view(90);modes.ref_view(&v);
    first->set_fixed_size(false,v);last->set_fixed_size(true,v);
    auto moving=first->frame(v),staying=last->frame(v);
    drag={};drag.group={{first->id,first->x,first->y,true},{last->id,last->x,last->y,true}};
    move_group(modes,v,10,20,true);
    auto moved_free=first->frame(v),moved_pin=last->frame(v);
    check("mixed drag ordinary follows pointer screen delta",close_to(moved_free.cx-moving.cx,-40)&&close_to(moved_free.cy-moving.cy,20));
    check("mixed drag pinned follows same screen delta",close_to(moved_pin.cx-staying.cx,-40)&&close_to(moved_pin.cy-staying.cy,20));
    for (auto* ref : {first,last}) {
        auto f=ref->frame(v);drag.s0=ref->scale;drag.center_x=f.cx;drag.center_y=f.cy;
        handle_pos(f,1,&drag.anchor_x,&drag.anchor_y);handle_pos(f,3,&drag.handle_x,&drag.handle_y);
        double target=scale_for(*ref,drag.anchor_x+1.5*(drag.handle_x-drag.anchor_x),drag.anchor_y+1.5*(drag.handle_y-drag.anchor_y));
        place_scaled(*ref,v,target);double ax,ay;handle_pos(ref->frame(v),1,&ax,&ay);
        check("resize retains opposite rotated handle",close_to(ax,drag.anchor_x)&&close_to(ay,drag.anchor_y)&&close_to(target/drag.s0,1.5));
    }
    drag={};
    // Real raster inverse/row renderer, hit/pick and crop use the same rotated frame.
    modes.refs.clear();add_image(modes);
    RefImage& sample=*modes.refs[0];sample.set_center(300,200);sample.set_rot(0);
    Level pixels;pixels.w=sample.w;pixels.h=sample.h;pixels.bits=std::make_unique<uint32_t[]>(sample.w*sample.h);
    sample.argb.resize(sample.w*sample.h);
    for(int y=0;y<sample.h;++y)for(int x=0;x<sample.w;++x)
        pixels.bits[y*sample.w+x]=sample.argb[y*sample.w+x]=x<40?0xffff0000:0xff00ff00;
    sample.levels.push_back(std::move(pixels));
    host_view=view(90);modes.ref_view(&v);
    const double sx=520.5,sy=360.5; // source (20.25,9.75): red left half, after clockwise 90.
    check("rotated hit finds the expected image",modes.hit(v,sx,sy)==&sample);
    double dx,dy;sai::to_doc(v,sx,sy,&dx,&dy);uint32_t color=0;
    check("rotated eyedropper returns expected original pixel",modes.pick_doc(v,dx,dy,&color)&&color==0xffff0000);
    Raster raster{};check("actual raster inverse exists",raster_for(sample,sample.levels[0],v,&raster));
    std::vector<uint32_t> rendered(1000*800);std::vector<int> lo(800,1000),hi(800,0);
    raster.box={520,360,521,361};raster_rows(raster,rendered.data(),1000,raster.box,360,361,true,lo.data(),hi.data());
    check("actual raster row agrees with eyedropper",rendered[360*1000+520]==color);
    for (bool pinned:{false,true}) {
        sample.set_fixed_size(pinned,v);sample.set_rot(33);sample.flip_h=true;
        auto f=sample.frame(v);double u0,v0;crop_point(sample,v,int(f.cx),int(f.cy),&u0,&v0);
        check("crop pointer inverse uses combined rotation",close_to(u0,40)&&close_to(v0,20));
        double u=15,w=12,s,t;sample.local_of(u,w,&s,&t);
        double px=f.cx+s*f.ax+t*f.bx,py=f.cy+s*f.ay+t*f.by;
        sample.set_crop(8,4,70,36,v);auto cropped=sample.frame(v);sample.local_of(u,w,&s,&t);
        check("crop commit leaves visible pixel stationary",close_to(px,cropped.cx+s*cropped.ax+t*cropped.bx)&&close_to(py,cropped.cy+s*cropped.ay+t*cropped.by));
        double box[4]={8,4,60,30};auto handles=sample.frame_of(v,box);double hx,hy;handle_pos(handles,3,&hx,&hy);
        check("rotated crop handle hit agrees with frame",handle_hit(handles,hx,hy,2)==3);
        sample.set_crop(0,0,80,40,v);
    }
    // A crop in another view shares these refs; mode changes must settle that preview first.
    HWND sibling_window=CreateWindowExW(0,L"STATIC",L"SAI2 unit sibling",WS_POPUP,0,0,1000,800,nullptr,nullptr,nullptr,nullptr);
    auto sibling=std::make_unique<Board>(sibling_window,0,modes.doc);Board& other=*sibling;
    boards[sibling_window]=std::move(sibling);
    sample.set_fixed_size(false,v);sample.set_crop(8,4,70,36,v);auto committed=sample.frame(v);
    check("real sibling crop preview starts",start_crop(other,sample.id));
    run_ref_command(modes,fixed_command);
    check("whole-board mode cancels shared-document crop preview",!other.crop_id&&!modes.doc->previewing&&!crop_active());
    check("shared-view mode uses committed geometry",equal(committed,sample.frame(v))&&sample.crop_l()==8);
    cancel_crop(other);DestroyWindow(sibling_window);
    boards.clear();DestroyWindow(test_window);
    printf("failures=%d\n",failures);return failures?1:0;
}
