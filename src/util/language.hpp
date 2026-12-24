#pragma once

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace openmedia {

// Track languages. OpenMedia's LANGUAGE metadata holds ISO 639-2/T ("deu"), as MP4's mdhd does;
// Matroska's Language element, mkvmerge and FFmpeg use the bibliographic form ("ger") for the
// twenty languages where the two differ.

inline constexpr std::pair<std::string_view, std::string_view> ISO639_B_TO_T[] = {
    {"alb", "sqi"}, {"arm", "hye"}, {"baq", "eus"}, {"bur", "mya"}, {"chi", "zho"},
    {"cze", "ces"}, {"dut", "nld"}, {"fre", "fra"}, {"geo", "kat"}, {"ger", "deu"},
    {"gre", "ell"}, {"ice", "isl"}, {"mac", "mkd"}, {"mao", "mri"}, {"may", "msa"},
    {"per", "fas"}, {"rum", "ron"}, {"slo", "slk"}, {"tib", "bod"}, {"wel", "cym"},
};

// ISO 639-2/T out of a 639-2/T or /B code, a 639-1 code or a BCP 47 tag ("pt-BR"); nothing when
// the primary subtag is none of these.
inline auto iso639T(std::string_view lang) -> std::optional<std::string> {
  static constexpr std::pair<std::string_view, std::string_view> TWO_TO_THREE[] = {
      {"af", "afr"}, {"am", "amh"}, {"ar", "ara"}, {"az", "aze"}, {"be", "bel"}, {"bg", "bul"},
      {"bn", "ben"}, {"bo", "bod"}, {"bs", "bos"}, {"ca", "cat"}, {"cs", "ces"}, {"cy", "cym"},
      {"da", "dan"}, {"de", "deu"}, {"el", "ell"}, {"en", "eng"}, {"eo", "epo"}, {"es", "spa"},
      {"et", "est"}, {"eu", "eus"}, {"fa", "fas"}, {"fi", "fin"}, {"fr", "fra"}, {"ga", "gle"},
      {"gl", "glg"}, {"gu", "guj"}, {"he", "heb"}, {"hi", "hin"}, {"hr", "hrv"}, {"hu", "hun"},
      {"hy", "hye"}, {"id", "ind"}, {"is", "isl"}, {"it", "ita"}, {"ja", "jpn"}, {"ka", "kat"},
      {"kk", "kaz"}, {"km", "khm"}, {"kn", "kan"}, {"ko", "kor"}, {"la", "lat"}, {"lt", "lit"},
      {"lv", "lav"}, {"mi", "mri"}, {"mk", "mkd"}, {"ml", "mal"}, {"mn", "mon"}, {"mr", "mar"},
      {"ms", "msa"}, {"my", "mya"}, {"nb", "nob"}, {"ne", "nep"}, {"nl", "nld"}, {"nn", "nno"},
      {"no", "nor"}, {"pa", "pan"}, {"pl", "pol"}, {"pt", "por"}, {"ro", "ron"}, {"ru", "rus"},
      {"si", "sin"}, {"sk", "slk"}, {"sl", "slv"}, {"sq", "sqi"}, {"sr", "srp"}, {"sv", "swe"},
      {"sw", "swa"}, {"ta", "tam"}, {"te", "tel"}, {"th", "tha"}, {"tl", "tgl"}, {"tr", "tur"},
      {"uk", "ukr"}, {"ur", "urd"}, {"uz", "uzb"}, {"vi", "vie"}, {"zh", "zho"}, {"zu", "zul"},
  };
  std::string code;
  for (const char c : lang.substr(0, lang.find_first_of("-_"))) {
    code.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (code.size() == 2) {
    const auto* it = std::ranges::find(TWO_TO_THREE, std::string_view(code), &std::pair<std::string_view, std::string_view>::first);
    if (it == std::end(TWO_TO_THREE)) return std::nullopt;
    code = it->second;
  }
  if (code.size() != 3 || !std::ranges::all_of(code, [](char c) { return c >= 'a' && c <= 'z'; })) return std::nullopt;
  const auto* b = std::ranges::find(ISO639_B_TO_T, std::string_view(code), &std::pair<std::string_view, std::string_view>::first);
  if (b != std::end(ISO639_B_TO_T)) code = b->second;
  return code;
}

// The bibliographic form Matroska writes.
inline auto iso639B(std::string_view lang) -> std::optional<std::string> {
  auto code = iso639T(lang);
  if (!code) return std::nullopt;
  const auto* t = std::ranges::find(ISO639_B_TO_T, std::string_view(*code), &std::pair<std::string_view, std::string_view>::second);
  if (t != std::end(ISO639_B_TO_T)) *code = t->first;
  return code;
}

} // namespace openmedia
