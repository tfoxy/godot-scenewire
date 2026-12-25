#include "rs_canvas_texture_pe_fixture.h"
#include "calib.h"
#include "iface.h"
#include "rs_platform.h"
#include "rs_registry.h"

#include <cstdlib>
#include <string>

using namespace grc;
using namespace grc::rs;
namespace {
int checks = 0, binds = 0, globals = 0, heaps = 0, copies = 0;
test::FakePe *image = nullptr;
void check(bool ok, const char *name) {
  ++checks;
  if (!ok) { std::fprintf(stderr,"FAIL: %s\n",name); std::exit(1); }
}
void environment(const char *key, const char *value) {
#if defined(_WIN32)
  _putenv_s(key,value ? value : "");
#else
  if (value) setenv(key,value,1); else unsetenv(key);
#endif
}
std::uint64_t number(const std::string &json, const char *key) {
  const auto start = json.find(std::string("\"")+key+"\":");
  check(start != std::string::npos,"evidence contains numeric field");
  return std::strtoull(json.c_str()+start+std::strlen(key)+3,nullptr,10);
}
struct Attachment {
  test::FakePe memory;
  Calibration calibration;
  ProcessFingerprint fingerprint;
  explicit Attachment(bool gl = false) : memory(gl) {
    canvas_texture_resolver_detach();
    image = &memory;
    binds = globals = heaps = copies = 0;
    environment("GRC_CANVAS_TEXTURE_RESOLVE","1");
    environment("GRC_CTRES_SABOTAGE",nullptr);
    calibration.concrete_vtable_vaddr = 0xff0;
    calibration.slot_count = 1;
    calibration.slots = {{"canvas_texture_create",0}};
    fingerprint.platform = "windows-x86_64";
    fingerprint.version_string = "Godot Engine v4.5.1.stable.official";
    for (const auto &r : memory.regions) {
      const auto kind = r.kind == CanvasTextureImageRange::code ? MainImageKind::code :
                        r.kind == CanvasTextureImageRange::readonly ? MainImageKind::readonly :
                                                                    MainImageKind::writable;
      fingerprint.main_image_ranges.push_back({r.start,r.end,kind});
    }
  }
  ~Attachment() { canvas_texture_resolver_detach(); image = nullptr; }
  std::string attach() {
    check(canvas_texture_resolver_attach(calibration,fingerprint),"first attach runs");
    return canvas_texture_resolver_json();
  }
};
}
// Engine bindings are deliberately unavailable: a proven derivation must reach the ordinary
// sentinel binding gate, while a failed proof must make no engine calls at all.
namespace grc {
Iface g_iface;
GDExtensionMethodBindPtr method_bind(const char *, const char *, std::int64_t) { ++binds; return nullptr; }
void *singleton_object(const char *) { ++binds; return nullptr; }
bool call_int_getter(GDExtensionMethodBindPtr, void *, std::int64_t *) { return false; }
bool call_object_getter(GDExtensionMethodBindPtr, void *, void **) { return false; }
RefHolder::~RefHolder() = default;
bool RefHolder::call_args(GDExtensionMethodBindPtr, void *, const void *const *) { return false; }
void *RefHolder::object() const { return nullptr; }
namespace rs {
#if defined(_WIN32)
const char *env(const char *name) { return std::getenv(name); }
#endif
#if defined(_WIN32) || defined(__APPLE__)
std::FILE *open_file(const std::string &, const char *) { return nullptr; }
#endif
bool make_directories(const std::string &) { return false; }
bool registry_canvas_texture(std::uint64_t, RegistryCanvasTexture *) { return false; }
bool safe_read_self(std::uint64_t address, void *out, std::size_t bytes) {
  ++copies;
  if (!image || address >= image->memory.size() || bytes > image->memory.size()-address) return false;
  if (address == 0x3000) ++globals;
  if (address == 0x4000) ++heaps;
  std::memcpy(out,image->memory.data()+address,bytes);
  return true;
}
}  // namespace rs
}  // namespace grc
int main() {
  // The forked build's lookup is refused by name, with a record or without one, before any
  // word of the image, the record or the engine is read or called.
  for (bool recorded : {false,true}) {
    Attachment a;
    a.fingerprint.platform = "linux-x86_64";
    a.fingerprint.version_string = "Godot Engine v4.7.2.stable.custom_build";
    a.fingerprint.build_id = "e8990dcbf06af83ac5afcfef1d5a0bc494eed6c1";
    if (recorded) a.calibration.canvas_texture_storage = {{"version",1},{"global",0x3000}};
    const auto json = a.attach();
    check(json.find("canvas-create-unproven") != std::string::npos, "forked build refuses the lookup by name");
    check(binds == 0 && copies == 0 && globals == 0 && heaps == 0, "refused lookup reads and calls nothing");
  }
  for (bool gl : {false,true}) {
    Attachment a(gl);
    const auto json = a.attach();
    check(json.find("\"storage_source\":\"derived\"") != std::string::npos &&
          json.find("selfcheck-bind-unavailable") != std::string::npos && binds > 0,
          "Windows empty record derives live backend before sentinel binding gate");
    check(globals == 1 && heaps == 1 && number(json,"derivation_storage_reads") == 1,
          "Windows derivation reads one bounded global and heap vptr");
    check(number(json,"derivation_ns") > 0,"derived proof records wall time in nanoseconds");
    const int before = copies;
    check(!canvas_texture_resolver_attach(a.calibration,a.fingerprint) && copies == before &&
          canvas_texture_resolver_json() == json,"repeat attachment preserves proof timing and reads");
  }
  {
    Attachment a;
    environment("GRC_CTRES_SABOTAGE","derive-create-opcode");
    const auto json = a.attach();
    check(json.find("\"storage_source\":\"derived\"") != std::string::npos &&
          json.find("derive-create-pattern") != std::string::npos,
          "Windows create sabotage reaches ordinary derive-create-pattern refusal");
    check(globals == 0 && heaps == 0 && binds == 0 && copies == 2 &&
          number(json,"derivation_image_reads") == 2 && number(json,"derivation_storage_reads") == 0,
          "create sabotage refuses before global, heap or engine calls");
    check(a.memory.memory[0x2000] == 0x56,"sabotage changes local copy only");
    CanvasTextureChannels out;
    const int before = copies;
    check(!canvas_texture_resolve(1,&out) && !canvas_texture_resolve(1,&out) && copies == before,
          "sabotaged resolver stays closed without further reads");
  }
  {
    Attachment a;
    a.calibration.canvas_texture_storage = {{"version",1},{"global",0x3000}};
    for (const auto &prefix : {std::string("rd_"),std::string("gles3_")})
      for (const auto &[key,value] : std::vector<std::pair<std::string,std::int64_t>>{
          {"vptr",prefix=="rd_" ? 0x1200 : 0x1600},{"owner",176},{"stride",144},
          {"validator",136},{"diffuse",0},{"normal",8},{"specular",16},{"filter",44},{"repeat",48}})
        a.calibration.canvas_texture_storage.emplace_back(prefix+key,value);
    environment("GRC_CTRES_SABOTAGE","derive-create-opcode");
    const auto json = a.attach();
    check(json.find("\"storage_source\":\"record\"") != std::string::npos &&
          json.find("selfcheck-bind-unavailable") != std::string::npos && binds > 0,
          "shipped Windows record path keeps validation and ignores derive sabotage");
    check(number(json,"derivation_ns") == 0 && globals == 1 && heaps == 1,
          "record path has zero derivation time");
  }
  {
    Attachment a;
    a.fingerprint.platform = "linux-x86_64";
    a.fingerprint.exec_ranges = {{0x2000,0x3000}};
    a.fingerprint.exe_maps = {"1000-2000 r--p 00000000 00:00 0"};
    a.memory.bytes(0x2000,"415741564155415455534889fb4883ec18488b3d00000000488b07ff10");
    a.memory.put<std::int32_t>(0x2014,0x3000-0x2018);
    environment("GRC_CTRES_SABOTAGE","derive-create-opcode");
    const auto json = a.attach();
    check(json.find("derive-create-pattern") != std::string::npos &&
          globals == 0 && heaps == 0 && binds == 0 && copies == 2,
          "Linux 29-byte create sabotage still refuses before pointer reads");
    check(number(json,"derivation_ns") > 0,"failed Linux proof also records derivation time");
  }
  for (const char *platform : {"macos-x86_64","macos-arm64"}) {
    Attachment a; a.fingerprint.platform = platform;
    const auto json = a.attach();
    check(json.find("platform-unrecorded") != std::string::npos && copies == 0 && binds == 0 &&
          number(json,"derivation_ns") == 0,"macOS still refuses without reads or derivation");
  }
  {
    Attachment a; environment("GRC_CANVAS_TEXTURE_RESOLVE","0");
    const auto json = a.attach();
    check(copies == 0 && binds == 0 && number(json,"derivation_ns") == 0,
          "flag-off never reads or binds");
  }
  check(number(canvas_texture_resolver_json(),"derivation_ns") == 0,
        "detach clears previous derivation time");
  environment("GRC_CANVAS_TEXTURE_RESOLVE",nullptr);
  environment("GRC_CTRES_SABOTAGE",nullptr);
  std::printf("%d passed, 0 failed, 0 skipped\n",checks);
}
