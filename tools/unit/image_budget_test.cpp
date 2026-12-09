#define REFBOARD_REAL_REFMEM
#define decode_image fixture_decode_image
#define wmain previous_refs_suite
#include "refs_test.cpp"
#undef wmain
#undef decode_image
#include "../../src/image.cpp"
#include "image_budget.h"
int wmain(int argc,wchar_t** argv){if(argc!=2)return 80;dir=argv[1];library::test_root=dir+L"\\lib";std::string error;
 std::vector<uint32_t> px(1024*1024,0x00112233);auto generated=image_from_pixels(1024,1024,px.data(),&error);if(!generated)return 81;auto png=*generated->encoded;generated.reset();px.clear();
 yes("real highly compressed transparent PNG fixture",png.size()<65536);
 image_memory::single_limit_override=12u<<20;image_memory::total_limit_override=64u<<20;
 auto over=decode_image(png,L"transparent.png",&error);yes("single-image budget rejects before full pixel allocation",!over&&error.find("memory")!=std::string::npos);over.reset();
 image_memory::single_limit_override=64u<<20;image_memory::total_limit_override=28u<<20;
 auto one=decode_image(png,L"one.png",&error),two=decode_image(png,L"two.png",&error),three=decode_image(png,L"three.png",&error);
 yes("normal transparent references remain usable within budget",one&&two&&!one->argb.empty()&&!two->levels.empty());
 yes("resident plus new decode cannot exceed aggregate budget",!three&&error.find("memory")!=std::string::npos);one.reset();two.reset();three.reset();
 image_memory::total_limit_override=0;image_memory::single_limit_override=0;
 std::vector<std::unique_ptr<RefImage>> refs;for(int i=0;i<4;++i)refs.push_back(decode_image(png,L"shared.png",&error));DocRefs::StoredFile st;
 auto project=fresh(L"budget.sai2");yes("actual v4 repeated-image fixture writes",test_write(project+L".refs",refs,1600,1000,&st));auto original=load(project+L".refs");refs.clear();
 auto& b=open_board(project,false);auto keep=decode_image(png,L"keep.png",&error);keep->x=-77;b.refs.push_back(std::move(keep));++b.content_version;
 image_memory::total_limit_override=28u<<20;image_memory::single_limit_override=64u<<20;test_sync();
 yes("cumulative/concurrent decode failure preserves existing board",!b.loaded&&b.refs.size()==1&&b.refs[0]->x==-77);
 yes("budget resource refusal never changes legacy bytes or commits an empty board",load(project+L".refs")==original&&library::resolve(project).id.empty()&&count_damaged(project)==0);
 boards.clear();image_memory::total_limit_override=0;image_memory::single_limit_override=0;
 yes("decoded reservations release when references close",image_memory::used()==0);return failed?1:0;
}
