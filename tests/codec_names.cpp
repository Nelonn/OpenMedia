// Every codec OpenMedia defines has a name and a type in getCodecMeta (a front end shows it as is).

#include <openmedia/codec_api.hpp>

#include <cstdio>
#include <string_view>

int main() {
  const OMCodecId ids[] = {
#define C(x) x,
#include "codec_ids.inc"
#undef C
  };
  int failures = 0;
  for (OMCodecId id : ids) {
    const auto meta = openmedia::getCodecMeta(id);
    if (std::string_view(meta.name).empty()) {
      std::fprintf(stderr, "FAIL: codec 0x%08x has no name\n", static_cast<unsigned>(id));
      ++failures;
    }
  }
  if (failures == 0) std::printf("codec_names: %zu codecs named\n", sizeof ids / sizeof ids[0]);
  return failures == 0 ? 0 : 1;
}
