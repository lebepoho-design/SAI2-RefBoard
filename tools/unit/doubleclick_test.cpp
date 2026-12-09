// Actual canvas_proc, input/Board and geometry. Only host/OS time/key reads are test boundaries.
// Own hidden window only; no desktop input, target SAI process, image deletion or clipboard.
#include "board.h"
static DWORD click_time = 10000, processing_delay = 0;
static SHORT click_keys[256]{};
static DWORD WINAPI click_tick() { return click_time + processing_delay; }
static LONG WINAPI click_message_time() { return LONG(click_time); }
static SHORT WINAPI click_key(int key) { return click_keys[key]; }
#define GetTickCount click_tick
#define GetMessageTime click_message_time
#define GetKeyState click_key
#define main interaction_suite_main
#include "interaction_test.cpp"
#undef main
#undef GetTickCount
#undef GetMessageTime
#undef GetKeyState
static HWND canvas;
static Board& fresh_board() {
    processing_delay=0;boards.clear();drag={};set_sim_keys(0);memset(click_keys,0,sizeof click_keys);
    host_tool=1;host_edit_mode=0;click_time+=GetDoubleClickTime()*3+100;
    host_view={{1,0,0,1},{500,400},{500,400},1600,1000};
    auto p=std::make_unique<Board>(canvas,1,std::make_shared<DocRefs>());auto& b=*p;
    b.doc_w=1600;b.doc_h=1000;boards[canvas]=std::move(p);return b;
}
static int image(Board& b,double x=100,double y=100,bool pin=false) {
    double at[]={x+100,y+60};add_image(b,at);auto& r=*b.refs.back();
    r.w=200;r.h=120;r.x=x;r.y=y;r.scale=1;r.fixed_size=pin;r.keep_low=true;
    return r.id;
}
static void message(UINT m,int x=190,int y=155,WPARAM keys=0) {
    SendMessageW(canvas,m,keys,MAKELPARAM(x,y));
}
static void click(int x=190,int y=155) {message(WM_LBUTTONDOWN,x,y);++click_time;message(WM_LBUTTONUP,x,y);++click_time;}
#ifndef REFBOARD_DOUBLECLICK_FIXTURE_ONLY
int main(int,char**) {
    WNDCLASSW klass{};klass.lpfnWndProc=DefWindowProcW;klass.lpszClassName=L"RefBoardNoDoubleClickUnit";klass.hInstance=GetModuleHandleW(nullptr);RegisterClassW(&klass);
    canvas=CreateWindowExW(0,klass.lpszClassName,L"RefBoard doubleclick unit hidden",WS_POPUP,0,0,1000,800,nullptr,nullptr,nullptr,nullptr);
    check("own hidden canvas exists",canvas!=nullptr);if(!canvas)return 1;
    check("own canvas class does not request native doubleclicks",!(GetClassLongPtrW(canvas,GCL_STYLE)&CS_DBLCLKS));
    install_input(canvas);
    auto& b=fresh_board();int a=image(b),other=image(b,500,100);b.selected={a,other};
    click();b.selected={a,other};const auto version=b.content_version;
    message(WM_LBUTTONDBLCLK);
    check("native doubleclick removes exactly the hit reference",!b.find(a)&&b.refs.size()==1&&b.find(other));
    check("doubleclick deletion marks persistence dirty",b.content_version>version);
    message(WM_LBUTTONUP);
    {
        auto& fallback=fresh_board();int id=image(fallback),under=image(fallback,100,100);
        // Topmost image must be deleted even when the host never emits WM_LBUTTONDBLCLK.
        click();message(WM_LBUTTONDOWN);
        check("ordinary down/up fallback deletes only topmost hit",!fallback.find(under)&&fallback.find(id)&&fallback.refs.size()==1);
        message(WM_LBUTTONDBLCLK); // promoted/duplicate native notification before the same mouse-up
        message(WM_LBUTTONUP);
        check("delete consumes mouse-up and leaves no drag or capture",drag.mode==Mode::none&&drag.id==0&&drag.group.empty()&&GetCapture()!=canvas);
        click();
        check("native duplicate and third click never delete exposed lower image",fallback.find(id)&&fallback.refs.size()==1);
    }
    printf("system doubleclick=%u ms rect=%dx%d hidden_class_style=%llx\n",GetDoubleClickTime(),GetSystemMetrics(SM_CXDOUBLECLK),GetSystemMetrics(SM_CYDOUBLECLK),(unsigned long long)GetClassLongPtrW(canvas,GCL_STYLE));
    {
        auto& q=fresh_board();image(q);click();processing_delay=GetDoubleClickTime()+50;
        message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);processing_delay=0;
        check("queued fast event uses message time despite late processing",q.refs.empty());
    }
    {
        auto& q=fresh_board();image(q);DWORD at=click_time;processing_delay=GetDoubleClickTime()+1000;click();
        click_time=at+GetDoubleClickTime()+100;processing_delay=900;
        message(WM_LBUTTONDOWN);message(WM_LBUTTONUP);processing_delay=0;
        check("queued slow clicks cannot become a fast processing-time pair",q.refs.size()==1);
    }
    for(bool pin:{false,true}) {
        auto& q=fresh_board();int id=image(q,100,100,pin);q.refs[0]->set_rot(31);
        host_view=view(37,1.3);sai::View shown;q.ref_view(&shown);
        q.refs[0]->set_crop(20,10,180,110,shown);
        auto f=q.refs[0]->frame(shown);int x=int(f.cx),y=int(f.cy);
        click(x,y);message(WM_LBUTTONDBLCLK,x,y);message(WM_LBUTTONUP,x,y);
        check(pin?"fixed rotated/cropped body doubleclick deletes":"nonfixed transformed body doubleclick deletes",!q.find(id));
    }
    for(int mod:{VK_CONTROL,VK_SHIFT,VK_MENU,VK_SPACE}) {
        auto& q=fresh_board();image(q);click_keys[mod]=SHORT(0x8000);
        click();message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("held Ctrl/Shift/Alt/Space doubleclick does not remove",q.refs.size()==1);
    }
    for(WPARAM mod:{WPARAM(MK_CONTROL),WPARAM(MK_SHIFT),WPARAM(MK_RBUTTON),WPARAM(MK_MBUTTON)}) {
        auto& q=fresh_board();image(q);click();message(WM_LBUTTONDBLCLK,190,155,mod);message(WM_LBUTTONUP);
        check("modified second native message cannot delete prior plain click",q.refs.size()==1);
    }
    for(int tool:{7,8,9,10}) {
        auto& q=fresh_board();image(q);host_tool=tool;
        click();message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("zoom/rotate/hand/eyedropper input retained",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();image(q);host_edit_mode=1;
        click();message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("host modal edit retained",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();int id=image(q);q.find(id)->locked=true;
        click();message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("locked body never removed",q.find(id)!=nullptr);
        q.find(id)->locked=false;message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("locked first click cannot arm later deletion",q.find(id)!=nullptr);
    }
    {
        auto& q=fresh_board();image(q);click();click_time+=GetDoubleClickTime()+1;
        message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("expired first click does not delete",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();image(q);DWORD at=click_time;click();click_time=at+GetDoubleClickTime();
        message(WM_LBUTTONDOWN);message(WM_LBUTTONUP);
        check("system doubleclick time boundary accepted",q.refs.empty());
    }
    {
        auto& q=fresh_board();image(q);click_time=0xfffffff0;click();click_time=16;
        message(WM_LBUTTONDOWN);message(WM_LBUTTONUP);
        check("tick counter wrap does not lose legitimate doubleclick",q.refs.empty());
    }
    {
        auto& q=fresh_board();image(q);click();int x=190+(GetSystemMetrics(SM_CXDOUBLECLK)+1)/2;
        message(WM_LBUTTONDBLCLK,x,155);message(WM_LBUTTONUP,x,155);
        check("outside system doubleclick rectangle is not a doubleclick",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();int first=image(q);click();int next=image(q);
        message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("different top reference within same pixel is not deleted",q.find(first)&&q.find(next)&&q.refs.size()==2);
    }
    {
        auto& q=fresh_board();image(q);message(WM_LBUTTONDOWN);
        message(WM_MOUSEMOVE,220,175,MK_LBUTTON);message(WM_MOUSEMOVE,190,155,MK_LBUTTON);message(WM_LBUTTONUP);
        message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("drag out and back cannot arm a doubleclick",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();image(q);message(WM_LBUTTONDOWN);message(WM_LBUTTONUP);
        check("single body click retains ref",q.refs.size()==1);
        click_time+=GetDoubleClickTime()+1;
        message(WM_LBUTTONDOWN);message(WM_MOUSEMOVE,210,165,MK_LBUTTON);message(WM_LBUTTONUP,210,165);
        check("ordinary body drag still moves ref",q.refs.size()==1&&close_to(q.refs[0]->x,120)&&close_to(q.refs[0]->y,110));
    }
    {
        auto& q=fresh_board();image(q);message(WM_LBUTTONDOWN);message(WM_LBUTTONUP,600,600);
        message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("release away without a move message is not a body click",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();image(q);message(WM_LBUTTONDOWN);click_time+=GetDoubleClickTime()+10;message(WM_LBUTTONUP);
        message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("long held first press is not a quick doubleclick",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();image(q);click();message(WM_RBUTTONDOWN);message(WM_RBUTTONUP);
        message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("intervening right button cancels mouse click history",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();image(q);message(WM_LBUTTONDOWN);message(WM_CAPTURECHANGED);ReleaseCapture();
        message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("capture loss invalidates the unfinished first click",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();image(q);click(900,700);message(WM_LBUTTONDBLCLK,900,700);message(WM_LBUTTONUP,900,700);
        check("blank canvas doubleclick never removes references",q.refs.size()==1);
    }
    for(POINT at:{POINT{100,100},POINT{85,90}}) {
        auto& q=fresh_board();image(q);message(WM_LBUTTONDOWN,at.x,at.y);
        check("handle/rotation zone keeps its existing drag mode",drag.mode==Mode::resize||drag.mode==Mode::rotate);
        message(WM_LBUTTONUP,at.x,at.y);message(WM_LBUTTONDBLCLK,at.x,at.y);message(WM_LBUTTONUP,at.x,at.y);
        check("handle/rotation doubleclick never deletes",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();image(q);RECT btn{};q.button_rect(*q.refs[0],host_view,&btn);
        int x=(btn.left+btn.right)/2,y=(btn.top+btn.bottom)/2;message(WM_LBUTTONDOWN,x,y);
        check("menu button still uses button mode",drag.mode==Mode::button);
        message(WM_LBUTTONUP,x,y);message(WM_LBUTTONDBLCLK,x,y);message(WM_LBUTTONUP,x,y);
        check("menu button doubleclick never deletes",q.refs.size()==1);
    }
    {
        auto& q=fresh_board();int id=image(q);check("real crop edit starts",start_crop(q,id));
        click();message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("active crop retains image and existing editing behavior",q.find(id)&&q.crop_id==id);cancel_crop(q);
    }
    {
        auto& q=fresh_board();int id=image(q);HWND h=CreateWindowExW(0,L"STATIC",L"RefBoard sibling hidden",WS_POPUP,0,0,1000,800,nullptr,nullptr,nullptr,nullptr);
        install_input(h);auto sibling=std::make_unique<Board>(h,2,q.doc);auto& other=*sibling;boards[h]=std::move(sibling);
        check("shared-view real crop starts",start_crop(other,id));
        click();message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("sibling crop preview also prevents deletion",q.find(id)&&other.crop_id==id);cancel_crop(other);
        q.hover_id=other.hover_id=id;click_time+=GetDoubleClickTime()+1;click();
        SendMessageW(h,WM_LBUTTONDBLCLK,0,MAKELPARAM(190,155));SendMessageW(h,WM_LBUTTONUP,0,MAKELPARAM(190,155));
        check("click history cannot cross canvas windows",q.find(id)!=nullptr);
        click_time+=GetDoubleClickTime()+1;click();message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("shared views and shared selection see one deletion",q.refs.empty()&&other.refs.empty()&&other.selected.empty());
        check("shared view hover IDs cannot dangle after deletion",!q.hover_id&&!other.hover_id);
        boards.erase(h);DestroyWindow(h);
    }
    {
        auto& q=fresh_board();int lower=image(q);image(q);click();message(WM_LBUTTONDBLCLK);
        check("deletion captures only the matching release even outside the canvas",GetCapture()==canvas&&drag.mode==Mode::none&&drag.id==0);
        ReleaseCapture(); // actual own-thread capture loss; no mouse-up delivered to this canvas
        message(WM_LBUTTONDOWN);
        check("capture loss after deletion cannot poison the next press",drag.mode==Mode::move&&drag.id==lower&&q.refs.size()==1);
        message(WM_LBUTTONUP);
    }
    {
        auto& q=fresh_board();image(q);click();message(WM_CANCELMODE);
        message(WM_LBUTTONDBLCLK);message(WM_LBUTTONUP);
        check("cancelled input mode invalidates a completed first click",q.refs.size()==1);
    }
    boards.clear();DestroyWindow(canvas);
    printf("failures=%d\n",failures);return failures?1:0;
}
#endif
