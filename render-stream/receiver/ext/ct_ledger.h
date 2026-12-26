// Opt-in executor diagnostics. Kept independent of Godot so missing frees can be tested directly.
#pragma once

#include <cstdint>
#include <map>
#include <sstream>
#include <string>
#include <string_view>

struct CtLedger {
  struct Creation {
    uint32_t handle;
    uint64_t apply;
  };
  std::map<uint64_t, Creation> live;
  uint64_t apply = 0;
  uint64_t created = 0;
  uint64_t freed = 0;
  uint64_t overwritten = 0;
  uint64_t replaced = 0;

  void write(uint64_t previous, uint64_t rid, uint32_t handle, bool canvas) {
    if (live.contains(previous)) ++overwritten;
    if (canvas && rid != 0) {
      live.emplace(rid, Creation{handle, apply});
      ++created;
    }
  }
  void free(uint64_t rid) { freed += live.erase(rid); }
  void replace(uint64_t rid) {
    if (live.contains(rid)) ++replaced;
  }
  std::string summary() const {
    std::ostringstream out;
    out << "[receiver] ct-ledger: created=" << created << " freed=" << freed
        << " live=" << live.size() << " overwritten=" << overwritten << " replaced=" << replaced
        << " [";
    size_t count = 0;
    for (const auto &[rid, creation] : live) {
      if (count == 32) {
        out << " ...";
        break;
      }
      if (count++) out << ' ';
      out << 'h' << creation.handle << "@apply" << creation.apply << ":rid" << rid;
    }
    out << ']';
    return out.str();
  }
};

// The code of the live shaders, to catch a global shader parameter removed while one of them still
// names it. Godot reports nothing then, headless or not.
struct ShaderCodeLedger {
  std::map<uint64_t, std::string> code;

  void set(uint64_t shader, std::string_view text) { code[shader] = text; }
  void free(uint64_t rid) { code.erase(rid); }
  bool names(std::string_view identifier) const {
    auto part = [](char c) {
      return c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    };
    for (const auto &[rid, text] : code) {
      for (size_t at = text.find(identifier); at != std::string::npos; at = text.find(identifier, at + 1)) {
        size_t end = at + identifier.size();
        if ((at == 0 || !part(text[at - 1])) && (end == text.size() || !part(text[end]))) return true;
      }
    }
    return false;
  }
};
