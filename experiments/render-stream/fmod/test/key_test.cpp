#include "key.hpp"
#include <cmath>
#include <iostream>
#include <limits>

int main() {
  try {
    for (const auto value : {0.0f, -0.0f, -3.25f, 0.125f, 42.0f, 1e10f,
                             std::numeric_limits<float>::min(),
                             std::numeric_limits<float>::denorm_min(),
                             std::numeric_limits<float>::max()}) {
      const auto key = grc::audio::canonical_key("event:/test", {{"p", value}});
      const auto parsed = grc::fmod::parse_key(key);
      if (parsed.path != "event:/test" || parsed.parameters.size() != 1 ||
          parsed.parameters[0].first != "p" || parsed.parameters[0].second != value ||
          std::signbit(parsed.parameters[0].second) != std::signbit(value))
        throw std::runtime_error("canonical float did not round-trip");
    }
    for (const auto *token : {"", "42junk", "0.125junk", "1.0", "-0.0", " 1", "+1",
                              "nan", "inf", "1E+99", "1E-99"}) {
      bool rejected = false;
      try { grc::fmod::parse_key(std::string("event:/test|p=") + token); }
      catch (const std::exception &) { rejected = true; }
      if (!rejected) throw std::runtime_error("invalid or noncanonical float accepted");
    }
    std::cout << "PASS canonical key floats and trailing junk rejection\n";
  } catch (const std::exception &error) {
    std::cerr << "FAIL " << error.what() << '\n';
    return 1;
  }
}
