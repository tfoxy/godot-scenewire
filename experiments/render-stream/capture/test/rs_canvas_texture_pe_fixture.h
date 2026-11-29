// Shared synthetic PE image for derivation and attachment tests; contains no image addresses.
#pragma once
#include "rs_canvas_texture_derive.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace grc::rs::test {
using Range = CanvasTextureImageRange;
// Instruction shapes relocated into a synthetic section map, with no image addresses.
constexpr const char *create_bytes = "564883ec304889ce488b0d00000000488b01ff10";
constexpr const char *rd_channel =
    "4883ec384885d20f84c50000008b81cc00000039d00f86b700000089d04989d231d2f7b1c800000049c1ea20488b89b8"
    "000000488b04c1488d0cd248c1e1048b9408880000004439d275494801c84889c14585c074164183f802740c4183f801"
    "750d488d4808eb04488d48104c8909";
constexpr const char *gl_channel =
    "4883ec384885d20f84a30000008b819c00000039d00f869500000089d04989d231d2f7b19800000049c1ea20488b8988"
    "000000488b04c148c1e2068b4c10384439d1752e4801d04183f802741c4183f801740d4585c075034c89084883c438c3"
    "4c8948084883c438c34c8948104883c438c3";
constexpr const char *rd_filter =
    "4883ec384885d20f84840000008b81cc00000039d0767a89d04989d131d2f7b1c800000049c1e920488b89b800000048"
    "8b04c1488d0cd248c1e1048b9408880000004439ca750c4801c84489402c4883c438c3";
constexpr const char *rd_repeat =
    "4883ec384885d20f84840000008b81cc00000039d0767a89d04989d131d2f7b1c800000049c1e920488b89b800000048"
    "8b04c1488d0cd248c1e1048b9408880000004439ca750c4801c8448940304883c438c3";
constexpr const char *gl_filter =
    "4883ec384885d2747d8b819c00000039d0767389d04989d131d2f7b19800000049c1e920488b8988000000488b04c148"
    "c1e2068b4c10384439c9750c4801d04489402c4883c438c3";
constexpr const char *gl_repeat =
    "4883ec384885d2747d8b819c00000039d0767389d04989d131d2f7b19800000049c1e920488b8988000000488b04c148"
    "c1e2068b4c10384439c9750c4801d0448940304883c438c3";
constexpr const char *rd_allocation =
    "4156565755534883ec604889ce488db9e00000004889f9ff15000000008b86d00000003b86cc0000000f858800000085"
    "c00f848c00000031d2f7b6c800000089c33b9ed4000000";
constexpr const char *gl_allocation =
    "4156565755534883ec604889ce488db9b00000004889f9ff15000000008b86a00000003b869c0000000f858400000085"
    "c00f848700000031d2f7b69800000089c33b9ea4000000";

struct FakePe : CanvasTextureDeriveReader {
  std::vector<unsigned char> memory = std::vector<unsigned char>(0x10000);
  struct Region { std::uint64_t start, end; Range kind; };
  std::vector<Region> regions{{0x1000,0x2000,Range::readonly},{0x2000,0x3000,Range::code},
      {0x3000,0x4000,Range::writable}};
  std::map<std::uint64_t,std::uint64_t> sparse;
  std::uint64_t bias = 0;
  int storage_reads = 0, global_reads = 0, copies = 0;
  bool gl = false;
  explicit FakePe(bool g = false, std::uint64_t slide = 0, bool negative = false) : bias(slide), gl(g) {
    put<std::uint64_t>(0x1000,bias+0x2000);
    bytes(0x2000,create_bytes);
    put<std::int32_t>(0x200b,(negative ? 0x0800 : 0x3000)-0x200f);
    if (negative) regions.push_back({0x0800,0x0808,Range::writable});
    put<std::uint64_t>(negative ? 0x0800 : 0x3000,bias+0x4000);
    put<std::uint64_t>(0x4000,bias+0x1200);
    put<std::uint64_t>(0x11f0,0); put<std::uint64_t>(0x11f8,bias+0x1300);
    put<std::uint64_t>(0x1308,bias+0x1400);
    const char *name = gl ? "N5GLES314TextureStorageE" : "N10RendererRD14TextureStorageE";
    std::memcpy(memory.data()+0x1400,name,std::strlen(name)+1);
    for (auto [slot,code]:{std::pair{0,0x2400},std::pair{3,0x2100},
                          std::pair{5,0x2200},std::pair{6,0x2300}})
      put<std::uint64_t>(0x1200+8*slot,bias+code);
    bytes(0x2100,gl ? gl_channel : rd_channel);
    bytes(0x2200,gl ? gl_filter : rd_filter);
    bytes(0x2300,gl ? gl_repeat : rd_repeat);
    bytes(0x2400,gl ? gl_allocation : rd_allocation);
  }
  template<class T> void put(std::size_t a,T v) { std::memcpy(memory.data()+a,&v,sizeof(v)); }
  void bytes(std::size_t a,const char *h) {
    for (std::size_t i=0; h[2*i]; ++i) {
      unsigned value=0; std::sscanf(h+2*i,"%2x",&value); memory[a+i]=value;
    }
  }
  bool image(std::uint64_t a,void *p,std::size_t n,Range kind) override {
    if (kind==Range::readonly && n==8 && sparse.contains(a)) {
      ++copies; std::memcpy(p,&sparse.at(a),8); return true;
    }
    if (a<bias) return false;
    a-=bias;
    for (const auto &r:regions) if (r.kind==kind && a>=r.start && a<r.end && n<=r.end-a) {
      ++copies; if (kind==Range::writable) ++global_reads;
      std::memcpy(p,memory.data()+a,n); return true;
    }
    return false;
  }
  bool storage_vptr(std::uint64_t a,std::uint64_t *p) override {
    ++storage_reads;
    if (a!=bias+0x4000) return false;
    std::memcpy(p,memory.data()+0x4000,8); return true;
  }
  bool derive(CanvasTextureRecord *r,std::string *why,
              const char *version="Godot Engine v4.5.1.stable.official") {
    return derive_canvas_texture_record(*this,"windows-x86_64",version,bias+0x1000,r,why);
  }
};
}  // namespace grc::rs::test
