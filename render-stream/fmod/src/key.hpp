#ifndef GRC_FMOD_KEY_HPP
#define GRC_FMOD_KEY_HPP
#include "rs_audio_wire.h"
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <locale.h>
#include <stdexcept>
#if defined(__APPLE__)
#include <xlocale.h>
#endif
namespace grc::fmod {
struct ParsedKey {
  std::string path;
  std::vector<std::pair<std::string, float>> parameters;
};
// Both the seat boundary and renderer require the exact wire canonical spelling.
inline ParsedKey parse_key(const std::string &key) {
  const auto bar = key.find('|');
  const auto path = key.substr(0, bar);
  std::vector<std::pair<std::string, float>> parameters;
  if (bar != std::string::npos) {
    for (auto pos = bar + 1; pos < key.size();) {
      const auto end = key.find(',', pos), equal = key.find('=', pos);
      const auto stop = end == std::string::npos ? key.size() : end;
      if (equal == std::string::npos || equal >= stop) throw std::runtime_error("audio-protocol");
      // Match canonical_key's C-locale, float-precision conversion, including
      // finite subnormals. Older Apple libc++ has no floating from_chars.
#if defined(_WIN32)
      static _locale_t locale = _create_locale(LC_NUMERIC, "C");
#else
      static locale_t locale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
#endif
      if (!locale) throw std::runtime_error("audio-protocol");
      const std::string token(key.data() + equal + 1, key.data() + stop);
      char *parsed = nullptr;
      errno = 0;
#if defined(_WIN32)
      const float value = _strtof_l(token.c_str(), &parsed, locale);
#else
      const float value = strtof_l(token.c_str(), &parsed, locale);
#endif
      if (parsed == token.c_str() || parsed != token.c_str() + token.size() ||
          !std::isfinite(value) || (errno != 0 && !(errno == ERANGE && value != 0)))
        throw std::runtime_error("audio-protocol");
      parameters.emplace_back(key.substr(pos, equal - pos), value); pos = stop + 1;
    }
  }
  if (grc::audio::canonical_key(path, parameters) != key) throw std::runtime_error("audio-protocol");
  return {path, std::move(parameters)};
}
}
#endif
