#include "rs_canvas_texture_pe_fixture.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <vector>
using namespace grc::rs;
using namespace grc::rs::test;
namespace {
int checks = 0;
void check(bool ok, const char *name) {
  ++checks;
  if (!ok) { std::fprintf(stderr,"FAIL: %s\n",name); std::exit(1); }
}
bool zero(const CanvasTextureLayout &l) {
  return !l.vptr && !l.owner && !l.stride && !l.validator && !l.diffuse && !l.normal &&
         !l.specular && !l.filter && !l.repeat;
}
bool zero(const CanvasTextureRecord &r) { return !r.global && zero(r.rd) && zero(r.gles3); }
}
int windows_derive_tests() {
  CanvasTextureRecord r; std::string why;
  for (bool gl:{false,true}) for (auto bias:{0ULL,0x700000000000ULL}) for (bool negative:{false,true}) {
    FakePe f(gl,bias,negative);
    why="stale";
    check(f.derive(&r,&why) && why.empty(),"PE accepts RD/GLES3 with signed RIP and ASLR");
    const auto &l=gl ? r.gles3 : r.rd;
    check(r.global==bias+(negative?0x800:0x3000) && l.vptr==bias+0x1200 &&
          l.owner==(gl?128:176) && l.stride==(gl?64:144) && l.validator==(gl?56:136) &&
          l.diffuse==0 && l.normal==8 && l.specular==16 && l.filter==44 && l.repeat==48,
          "PE derives complete layout");
    check(zero(gl?r.rd:r.gles3) && f.storage_reads==1 && f.global_reads==1,
          "PE fills only proven backend with one global and one heap read");
  }
  std::set<std::string> reasons;
  auto refuses=[&](const char *name,const std::function<void(FakePe &)> &mutate,
                   const char *reason,bool early=false) {
    FakePe f; mutate(f);
    r.global=1; r.rd.vptr=2; r.gles3.vptr=3;
    check(!f.derive(&r,&why) && why==reason && zero(r) &&
          (!early || (!f.global_reads && !f.storage_reads)),name);
    reasons.insert(why);
    std::printf("PE refusal %s: %s\n",reason,name);
  };
  { FakePe f;
    check(!f.derive(&r,&why,"Godot Engine v4.5.2.stable") && why=="derive-engine-version" &&
          !f.copies && !f.storage_reads && zero(r),"PE engine version zero reads");
    reasons.insert(why);
    std::printf("PE refusal %s: engine version zero reads\n",why.c_str()); }
  { FakePe f;
    check(f.derive(&r,&why,"custom MegaDot v4.5.1.mono"),"PE accepts MegaDot version"); }

  refuses("slot outside readonly image",[](FakePe &f){f.regions[0].start=0x1008;},"derive-create-slot",true);
  refuses("create points into data",[](FakePe &f){f.put<std::uint64_t>(0x1000,0x3000);},"derive-create-code",true);
  refuses("truncated create",[](FakePe &f){f.regions[1].end=0x2013;},"derive-create-code",true);
  refuses("create opcode",[](FakePe &f){f.memory[0x2000]^=1;},"derive-create-pattern",true);
  refuses("negative RIP underflow",[](FakePe &f){f.put<std::int32_t>(0x200b,INT32_MIN);},"derive-global-overflow",true);
  { FakePe f(false,UINT64_MAX-0x2fff);
    check(!f.derive(&r,&why) && why=="derive-global-overflow" && zero(r) &&
          !f.global_reads && !f.storage_reads,"PE positive RIP overflow"); }
  refuses("unaligned global",[](FakePe &f){f.put<std::int32_t>(0x200b,0x3001-0x200f);},"derive-global-range",true);
  refuses("global points into code",[](FakePe &f){f.put<std::int32_t>(0x200b,0x2100-0x200f);},"derive-global-range",true);
  refuses("global outside image",[](FakePe &f){f.put<std::int32_t>(0x200b,0x6000-0x200f);},"derive-global-range",true);
  refuses("zero storage",[](FakePe &f){f.put<std::uint64_t>(0x3000,0);},"derive-storage-unreadable");
  refuses("unaligned storage",[](FakePe &f){f.put<std::uint64_t>(0x3000,0x4001);},"derive-storage-unreadable");
  refuses("storage extent overflow",[](FakePe &f){f.put<std::uint64_t>(0x3000,UINT64_MAX-7);},"derive-storage-unreadable");
  refuses("heap read refused",[](FakePe &f){f.put<std::uint64_t>(0x3000,0x6000);},"derive-storage-unreadable");
  refuses("zero vptr",[](FakePe &f){f.put<std::uint64_t>(0x4000,0);},"derive-storage-rtti");
  refuses("vptr outside readonly image",[](FakePe &f){f.put<std::uint64_t>(0x4000,0x4000);},"derive-storage-rtti");
  refuses("secondary vtable",[](FakePe &f){f.put<std::uint64_t>(0x11f0,8);},"derive-storage-rtti");
  refuses("typeinfo overflow",[](FakePe &f){f.put<std::uint64_t>(0x11f8,UINT64_MAX-7);},"derive-storage-rtti");
  refuses("wrong backend",[](FakePe &f){f.memory[0x1400]='X';},"derive-storage-type");
  refuses("unterminated name",[](FakePe &f){f.memory[0x141d]='X';},"derive-storage-type");
  refuses("name outside readonly image",[](FakePe &f){f.put<std::uint64_t>(0x1308,0x2000);},"derive-storage-type");
  refuses("truncated vtable",[](FakePe &f){f.regions[0].end=0x1237; f.regions.push_back({0x1300,0x2000,Range::readonly});},"derive-storage-table");
  refuses("vtable addition overflow",[](FakePe &f){
    const auto vptr=UINT64_MAX-31;
    f.put<std::uint64_t>(0x4000,vptr);
    f.sparse[vptr-16]=0; f.sparse[vptr-8]=0x1300;
  },"derive-storage-table");
  refuses("allocation not executable",[](FakePe &f){f.put<std::uint64_t>(0x1200,0x3000);},"derive-allocation-pattern");
  refuses("allocation span crosses section boundary",[](FakePe &f){
    f.regions[1].end=0x2419; f.regions.push_back({0x241d,0x3000,Range::code});
  },"derive-allocation-pattern");
  refuses("allocation extent overflow",[](FakePe &f){f.put<std::uint64_t>(0x1200,UINT64_MAX-32);},"derive-allocation-pattern");
  refuses("chunk limit changed",[](FakePe &f){f.memory[0x2443]^=1;},"derive-allocation-pattern");
  refuses("setter not executable",[](FakePe &f){f.put<std::uint64_t>(0x1228,0x4000);},"derive-layout-pattern");
  check(reasons.size()==12,"every Windows derive refusal has a reachable test");
  for (std::size_t i=0;i<20;++i) {
    if (i>=11 && i<15) continue;
    FakePe f; f.memory[0x2000+i]^=1;
    check(!f.derive(&r,&why) && why=="derive-create-pattern" && zero(r) &&
          !f.global_reads && !f.storage_reads,"PE every create opcode fails before pointer reads");
  }
  for (bool gl:{false,true}) for (auto [a,n]:{std::pair{0x2100,gl?114:111},
           std::pair{0x2200,gl?72:83},std::pair{0x2300,gl?72:83},std::pair{0x2400,71}})
    for (int i=0;i<n;++i) {
      if (a==0x2400 && i>=25 && i<29) continue;
      FakePe f(gl); f.memory[a+i]^=1;
      check(!f.derive(&r,&why) && why==(a==0x2400?"derive-allocation-pattern":"derive-layout-pattern") && zero(r),
            "PE every allocation/setter opcode and layout mutation refuses");
    }
  for (bool gl:{false,true}) {
    FakePe f(gl); f.put<std::int32_t>(0x2419,INT32_MIN);
    check(f.derive(&r,&why),"PE allocation import address operand does not constrain layout");
  }
  std::printf("Windows: %d passed, 0 failed, 0 skipped\n",checks);
  return checks;
}
