#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace grc::rs {

// Place the decimal point and spell the exponent as ECMAScript does.
inline void append_ecmascript_scientific(std::string &out, const char *start, const char *end) {
  const char *e = std::find(start, end, 'e');
  if (e == end) {
    out.append(start, end);
    return;
  }
  const int exponent = std::stoi(std::string(e + 1, end));
  if (exponent < -6 || exponent >= 21) {
    out.append(start, e + 1);
    if (exponent >= 0) out += '+';
    out += std::to_string(exponent);
    return;
  }
  std::string digits(start, e);
  if (digits.size() > 1) digits.erase(1, 1);
  const int point = exponent + 1;
  if (point <= 0) {
    out += "0.";
    out.append(static_cast<std::size_t>(-point), '0');
    out += digits;
  } else if (static_cast<std::size_t>(point) >= digits.size()) {
    out += digits;
    out.append(static_cast<std::size_t>(point) - digits.size(), '0');
  } else {
    digits.insert(static_cast<std::size_t>(point), 1, '.');
    out += digits;
  }
}

inline int roundtrip_neighbour(char *buf, int length, int precision, double value) {
  const char *e = std::find(buf, buf + length, 'e');
  const int exponent = std::atoi(e + 1);
  std::int64_t significand = 0;
  for (const char *digit = buf; digit != e; ++digit) {
    if (*digit != '.') significand = significand * 10 + (*digit - '0');
  }
  for (int step : {1, -1}) {
    const auto neighbour = significand + step;
    if (neighbour == 0) continue;
    auto candidate = std::to_string(neighbour);
    const int shift = static_cast<int>(candidate.size()) - (precision + 1);
    if (shift > 0) candidate.pop_back();  // A carry adds a trailing zero.
    if (candidate.size() > 1) candidate.insert(1, 1, '.');
    candidate += 'e';
    candidate += std::to_string(exponent + shift);
    if (std::strtod(candidate.c_str(), nullptr) == value) {
      return static_cast<int>(candidate.copy(buf, candidate.size()));
    }
  }
  return 0;
}

inline void append_ecmascript_number_portable(std::string &out, double value) {
  if (value == 0) {
    out += '0';
    return;
  }
  if (value < 0) {
    out += '-';
    value = -value;
  }
  if (!std::isfinite(value)) {
    out += std::isnan(value) ? "nan" : "inf";
    return;
  }
  // The fewest significant digits that read back as `value`. Floating-point std::to_chars
  // needs macOS 13.3, above the capture's deployment target.
  char buf[32];
  int length = 0;
  for (int precision = 0; precision <= 16; ++precision) {
    length = std::snprintf(buf, sizeof(buf), "%.*e", precision, value);
    if (std::strtod(buf, nullptr) == value) break;
    // At a power of two, unequal double spacing can put only a neighbouring decimal
    // of this precision inside the round-trip interval.
    if (const int neighbour_length = roundtrip_neighbour(buf, length, precision, value)) {
      length = neighbour_length;
      break;
    }
  }
  append_ecmascript_scientific(out, buf, buf + length);
}

}  // namespace grc::rs
