#define _FILE_OFFSET_BITS 64
#include "rs_canvas_texture_derive.h"
#include "pe_image.h"
#include "rs_json_lite.h"
#include "rs_platform.h"

#include <algorithm>
#include <charconv>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#if defined(_WIN32)
#include <direct.h>
#endif

using namespace grc::rs;
namespace {
using Range = CanvasTextureImageRange;
using Json = json_lite::JValue;
struct Close { void operator()(FILE *file) const { std::fclose(file); } };
using File = std::unique_ptr<FILE, Close>;
int checks = 0;
void check(bool ok, const std::string &name) {
  ++checks;
  if (!ok) { std::fprintf(stderr, "FAIL: %s\n", name.c_str()); std::exit(1); }
}

// Map preferred virtual addresses to file bytes without loading an entire executable.
// Only the simulated live storage pointer and vptr differ from the file-backed image.
class FilePe final : public CanvasTextureDeriveReader {
 public:
  FilePe(FILE *file, std::uint64_t bytes, const grc::PeHeaders &headers,
         std::uint64_t backend_vptr) : file_(file), bytes_(bytes), h_(headers), vptr_(backend_vptr) {}
  int global_reads = 0, storage_reads = 0;
  static constexpr std::uint64_t fake_storage = 0x10000000;
  bool image(std::uint64_t address, void *out, std::size_t n, Range kind) override {
    if (!n || address < h_.image_base || n > UINT64_MAX-address) return false;
    const auto rva = address-h_.image_base;
    if (rva >= h_.size_of_image || n > h_.size_of_image-rva) return false;
    for (const auto &s : h_.sections) {
      if (!(s.characteristics & 0x40000000)) continue;
      const auto section_kind = (s.characteristics & 0x20000000) ? Range::code :
                                (s.characteristics & 0x80000000) ? Range::writable : Range::readonly;
      if (section_kind != kind || rva < s.va) continue;
      const auto delta = rva-s.va;
      if (delta >= s.vsize || n > s.vsize-delta) continue;
      if (kind == Range::writable) {
        if (n != sizeof(fake_storage)) return false;
        ++global_reads;
        std::memcpy(out, &fake_storage, n);
        return true;
      }
      if (delta >= s.raw_size || n > s.raw_size-delta) return false;
      const auto offset = std::uint64_t(s.raw_off)+delta;
      if (offset > bytes_ || n > bytes_-offset) return false;
      return offset <= INT64_MAX && !::fseeko(file_,static_cast<std::int64_t>(offset),SEEK_SET) &&
             std::fread(out,1,n,file_)==n;
    }
    return false;
  }
  bool storage_vptr(std::uint64_t address, std::uint64_t *out) override {
    ++storage_reads;
    if (address != fake_storage) return false;
    *out = vptr_;
    return true;
  }
 private:
  FILE *file_;
  std::uint64_t bytes_;
  const grc::PeHeaders &h_;
  std::uint64_t vptr_;
};

void reader_tests() {
  grc::PeHeaders h;
  h.image_base = 0x140000000;
  h.size_of_image = 0x6000;
  h.sections = {{".text",0x1000,0x100,0,0x80,0x60000020},
                {".rdata",0x2000,0x100,0x100,0x80,0x40000040},
                {".bss",0x3000,0x100,0,0,0xc0000080},
                {".hidden",0x4000,0x100,0x200,0x80,0x20000020},
                {".truncated",0x5000,0x100,0x300,0x80,0x40000040}};
  std::string data(0x300, '\x5a');
  data[0x100] = '\x3c';
#if defined(_WIN32)
  const int made=::_mkdir(".local");
#else
  const int made=::mkdir(".local",0700);
#endif
  check(made==0 || errno==EEXIST,"PE file reader creates scratch directory");
  const char *path=".local/rs_canvas_texture_derive_pe_test.tmp";
  File file(open_file(path,"w+b"));
  check(file && std::fwrite(data.data(),1,data.size(),file.get())==data.size(),
        "PE file reader writes synthetic bytes");
  FilePe reader(file.get(), data.size(), h, 0x140002010);
  std::uint64_t value = 0;
  const auto base = h.image_base;
  check(reader.image(base+0x1000,&value,8,Range::code) && value==0x5a5a5a5a5a5a5a5a,
        "PE file reader maps code by raw offset at preferred base");
  check(reader.image(base+0x2000,&value,8,Range::readonly) && value==0x5a5a5a5a5a5a5a3c,
        "PE file reader maps readonly data separately");
  check(reader.image(base+0x30f8,&value,8,Range::writable) && value==FilePe::fake_storage &&
        reader.global_reads==1,"PE file reader supplies storage in BSS virtual tail");
  check(reader.storage_vptr(value,&value) && value==0x140002010,
        "PE file reader supplies selected backend vptr");
  check(!reader.storage_vptr(0x10000008,&value),"PE file reader refuses any other heap address");
  check(!reader.image(base+0x1000,&value,8,Range::readonly),"PE file reader refuses code as readonly");
  check(!reader.image(base+0x2000,&value,8,Range::code),"PE file reader refuses data as code");
  check(!reader.image(base+0x2000,&value,8,Range::writable),"PE file reader refuses readonly global");
  check(!reader.image(base+0x1000,&value,8,Range::writable),"PE file reader refuses executable global");
  check(!reader.image(base+0x30fc,&value,8,Range::writable),"PE file reader bounds whole global extent");
  check(!reader.image(base+0x3000,&value,4,Range::writable),"PE file reader only simulates pointer reads");
  check(!reader.image(base+0x107c,&value,8,Range::code),"PE file reader refuses raw boundary crossing");
  check(!reader.image(base+0x2080,&value,8,Range::readonly),"PE file reader refuses unbacked readonly tail");
  check(!reader.image(base+0x4000,&value,8,Range::code),"PE file reader refuses unreadable section");
  check(!reader.image(base+0x5000,&value,8,Range::readonly),"PE file reader refuses raw extent past EOF");
  check(!reader.image(base-8,&value,8,Range::readonly),"PE file reader refuses address below base");
  check(!reader.image(UINT64_MAX-3,&value,8,Range::readonly),"PE file reader refuses address overflow");
  h.sections[0].vsize=4;
  check(!reader.image(base+0x1000,&value,8,Range::code),"PE file reader refuses virtual boundary crossing");
  h.size_of_image=0x2004;
  check(!reader.image(base+0x2000,&value,8,Range::readonly),"PE file reader bounds SizeOfImage");
  file.reset();
  check(std::remove(path)==0,"PE file reader removes synthetic scratch file");
  std::printf("PE file reader: %d passed, 0 failed, 0 skipped\n",checks);
}

const Json &field(const Json &object, const char *name, Json::Kind kind) {
  const Json *found = nullptr;
  for (const auto &[key,value] : object.fields) if (key == name) {
    check(!found,std::string("PE record duplicate field: ")+name);
    found=&value;
  }
  check(object.kind==Json::Object && found && found->kind==kind,
        std::string("PE record field: ")+name);
  return *found;
}
std::uint64_t integer(const Json &object, const char *name, bool hex = false) {
  const auto &value=field(object,name,hex?Json::String:Json::Number);
  const auto &text=value.text;
  std::uint64_t out=0;
  const auto prefix=hex?2u:0u;
  check(text.size()>prefix && (!hex || text.starts_with("0x")),
        std::string("PE record integer spelling: ")+name);
  const auto result=std::from_chars(text.data()+prefix,text.data()+text.size(),out,hex?16:10);
  check(result.ec==std::errc{} && result.ptr==text.data()+text.size(),
        std::string("PE record unsigned integer: ")+name);
  return out;
}
using Member = std::uint64_t CanvasTextureLayout::*;
const std::pair<const char *,Member> members[] = {
  {"vptr",&CanvasTextureLayout::vptr},{"owner",&CanvasTextureLayout::owner},
  {"stride",&CanvasTextureLayout::stride},{"validator",&CanvasTextureLayout::validator},
  {"diffuse",&CanvasTextureLayout::diffuse},{"normal",&CanvasTextureLayout::normal},
  {"specular",&CanvasTextureLayout::specular},{"filter",&CanvasTextureLayout::filter},
  {"repeat",&CanvasTextureLayout::repeat}
};
void parity(const char *exe_path, const char *record_path) {
  File record_file(open_file(std::string(record_path),"rb"));
  check(bool(record_file),"PE parity opens supplied record");
  std::string text;
  char buffer[8192];
  while (const auto n=std::fread(buffer,1,sizeof(buffer),record_file.get())) text.append(buffer,n);
  check(!std::ferror(record_file.get()),"PE parity reads supplied record");
  Json root;
  check(json_lite::Reader(text).parse(&root),"PE parity parses supplied record JSON");
  const auto &engine=field(root,"engine",Json::Object);
  const auto &platform=field(engine,"platform",Json::String).text;
  check(platform=="windows-x86_64","PE parity requires Windows record");
  const auto &version=field(engine,"version_string",Json::String).text;
  const auto &storage=field(root,"canvas_texture_storage",Json::Object);
  check(integer(storage,"version")==1,"PE parity storage version 1");
  const auto global=integer(storage,"global");
  const auto &server=field(root,"rendering_server",Json::Object);
  const auto table=integer(server,"concrete_vtable_vaddr",true);
  const auto slot=integer(field(root,"slots",Json::Object),"canvas_texture_create");
  check(table<=UINT64_MAX-16 && slot<=(UINT64_MAX-table-16)/8,"PE parity create slot arithmetic");
  const auto create_slot=table+16+8*slot;

  File file(open_file(std::string(exe_path),"rb"));
  check(file && !::fseeko(file.get(),0,SEEK_END),"PE parity opens supplied executable");
  const auto end=::ftello(file.get());
  check(end>0,"PE parity executable has bytes");
  const auto size=static_cast<std::uint64_t>(end);
  // Bound the header allocation independently of potentially large executable overlays.
  std::vector<std::uint8_t> header(std::min<std::uint64_t>(size,16u<<20));
  check(!::fseeko(file.get(),0,SEEK_SET) &&
        std::fread(header.data(),1,header.size(),file.get())==header.size(),"PE parity reads headers");
  grc::PeHeaders h;
  std::string why;
  const bool parsed=grc::pe_parse_headers(header.data(),header.size(),&h,&why);
  check(parsed,"PE parity parses headers: "+why);
  for (const auto &s : h.sections)
    check(s.raw_off<=size && s.raw_size<=size-s.raw_off,"PE parity section raw extent in file");

  for (const auto *backend : {"rd","gles3"}) {
    CanvasTextureLayout expected;
    for (const auto &[name,member] : members) {
      const auto key=std::string(backend)+"_"+name;
      expected.*member=integer(storage,key.c_str());
    }
    FilePe reader(file.get(),size,h,expected.vptr);
    CanvasTextureRecord actual;
    const bool ok=derive_canvas_texture_record(reader,platform,version,create_slot,&actual,&why);
    check(ok,std::string("PE parity ")+backend+" derivation: "+why);
    check(why.empty(),"PE parity successful derivation clears reason");
    check(actual.global==global,std::string("PE parity ")+backend+" global matches record");
    const bool rd=std::strcmp(backend,"rd")==0;
    const auto &layout=rd?actual.rd:actual.gles3;
    const auto &other=rd?actual.gles3:actual.rd;
    for (const auto &[name,member] : members) {
      check(layout.*member==expected.*member,std::string("PE parity ")+backend+"."+name+
            ": record="+std::to_string(expected.*member)+" derived="+std::to_string(layout.*member));
      check(other.*member==0,std::string("PE parity ")+backend+" leaves other backend zero: "+name);
    }
    check(reader.global_reads==1 && reader.storage_reads==1,"PE parity exactly one global and heap read");
    std::printf("PE parity %s: global + 9 layout fields matched\n",backend);
  }
}
}  // namespace

int windows_pe_parity_tests(int *skipped) {
  reader_tests();
  const char *exe=std::getenv("GRC_CTRES_PE_EXE");
  const char *record=std::getenv("GRC_CTRES_PE_RECORD");
  const bool have_exe=exe && *exe, have_record=record && *record;
  if (!have_exe && !have_record) {
    ++*skipped;
    std::puts("PE parity: 0 passed, 0 failed, 1 skipped (set GRC_CTRES_PE_EXE and GRC_CTRES_PE_RECORD)");
  } else {
    check(have_exe && have_record,"PE parity requires both GRC_CTRES_PE_EXE and GRC_CTRES_PE_RECORD");
    parity(exe,record);
    std::puts("PE parity: 2 backends passed, 0 failed, 0 skipped");
  }
  return checks;
}
