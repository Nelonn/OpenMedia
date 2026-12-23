// What a player levels and trims a track by -- ReplayGain and R128 tags, iTunSMPB, and the encoder
// delay and padding the containers themselves state -- must come through every demuxer, under the
// keys of metadata_keys.hpp, rather than be dropped for having no key to live under.
//
// The clips, a quarter of a second of a 440 Hz sine each:
//
//   S="-f lavfi -i sine=frequency=440:sample_rate=48000:duration=0.25 -ac 1"
//   ffmpeg $S -c:a flac -metadata REPLAYGAIN_TRACK_GAIN="-6.48 dB" -metadata REPLAYGAIN_TRACK_PEAK=0.988547 \
//     -metadata REPLAYGAIN_ALBUM_GAIN="-7.10 dB" -metadata REPLAYGAIN_ALBUM_PEAK=0.999 -metadata TITLE=sine \
//     loudness_tags.flac
//   ffmpeg $S -c:a libopus -b:a 24k -metadata R128_TRACK_GAIN=-1234 -metadata R128_ALBUM_GAIN=-512 loudness_tags.opus
//   ffmpeg $S -c:a libopus -b:a 24k -metadata:s:a:0 REPLAYGAIN_TRACK_GAIN="-2.50 dB" \
//     -metadata REPLAYGAIN_ALBUM_GAIN="-4.00 dB" loudness_tags.mka
//   ffmpeg -f lavfi -i sine=frequency=440:sample_rate=44100:duration=0.25 -ac 1 -c:a libmp3lame -b:a 32k \
//     -id3v2_version 4 -metadata REPLAYGAIN_TRACK_GAIN="-3.20 dB" -metadata REPLAYGAIN_TRACK_PEAK=0.5 lame_gapless.mp3
//   ffmpeg -f lavfi -i sine=frequency=440:sample_rate=44100:duration=0.25 -ac 1 -c:a aac -b:a 32k base.m4a
//
// and loudness_tags.m4a is base.m4a with three freeform `----` items (mean com.apple.iTunes) added
// to the end of moov/udta/meta/ilst, the four boxes around them grown to match -- moov comes after
// mdat, so no chunk offset moves: iTunSMPB " 00000000 00000400 000000EF 0000000000002B11 00000000
// 00000000", replaygain_track_gain "-4.25 dB" and replaygain_track_peak "0.750000", lower case as
// foobar2000 writes them. Its edit list starts at 1024 and lasts 11025 frames of the 12288 coded.
//
// The MP3's iTunes comments and the seek past a large tag are made here, around lame_gapless.mp3.
//
// Exit codes: 0 pass, 1 fail.

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/format_detector.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>
#include <openmedia/metadata_keys.hpp>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace openmedia;

namespace {

int failures = 0;

void fail(const std::string& what) {
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  ++failures;
}

auto readFile(const std::string& path) -> std::vector<uint8_t> {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

struct Opened {
  // The bytes a memory stream reads from, kept alive beside the demuxer reading them.
  std::vector<uint8_t> bytes;
  std::unique_ptr<Demuxer> demuxer;

  auto audio() const -> const Track* {
    for (const Track& track : demuxer->tracks()) {
      if (track.format.type == OM_MEDIA_AUDIO) return &track;
    }
    return nullptr;
  }
};

auto open(std::vector<uint8_t> bytes, const FormatRegistry& formats, const std::string& name) -> std::optional<Opened> {
  Opened opened {.bytes = std::move(bytes)};
  auto input = InputStream::createMemoryStream(opened.bytes);
  FormatDetector detector;
  detector.addAllStandard();
  const DetectedFormat detected =
      detector.detect(std::span<const uint8_t>(opened.bytes).first(std::min<size_t>(opened.bytes.size(), 4096)));
  const auto* desc = detected.isContainer() ? formats.getFormat(detected.container) : nullptr;
  if (!desc || !desc->isDemuxing()) {
    fail(name + ": no demuxer");
    return std::nullopt;
  }
  opened.demuxer = desc->demuxer_factory();
  if (opened.demuxer->open(std::move(input)) != OM_SUCCESS || !opened.audio()) {
    fail(name + ": does not open");
    return std::nullopt;
  }
  return opened;
}

// The tag in the track's own metadata or, failing that, the file's -- where a player looks.
auto text(const Opened& file, const Key& key) -> std::string {
  for (const Dictionary* tags : {&file.audio()->metadata, &file.demuxer->metadata()}) {
    if (const Value* value = tags->get(key)) {
      if (const auto string = value->getString()) return std::string(*string);
    }
  }
  return "<none>";
}

auto trackInt(const Opened& file, const Key& key) -> std::optional<int32_t> {
  if (const Value* value = file.audio()->metadata.get(key)) return value->getInt32();
  return std::nullopt;
}

void expectText(const Opened& file, const std::string& name, const Key& key, std::string_view expected) {
  const std::string got = text(file, key);
  if (got != expected) fail(name + ": " + key.toString() + " is \"" + got + "\", expected \"" + std::string(expected) + "\"");
}

void expectInt(const Opened& file, const std::string& name, const Key& key, std::optional<int32_t> expected) {
  const std::optional<int32_t> got = trackInt(file, key);
  if (got != expected) {
    fail(name + ": " + key.toString() + " is " + (got ? std::to_string(*got) : "unset") + ", expected " +
         (expected ? std::to_string(*expected) : "unset"));
  }
}

void expectEqual(const std::string& what, int64_t got, int64_t expected) {
  if (got != expected) fail(what + " is " + std::to_string(got) + ", expected " + std::to_string(expected));
}

// --- ID3v2.3 by hand, for what FFmpeg will not write: comments told apart by description -------

void appendFrame(std::vector<uint8_t>& tag, const char id[4], const std::vector<uint8_t>& body) {
  tag.insert(tag.end(), id, id + 4);
  const auto size = static_cast<uint32_t>(body.size());
  for (int shift = 24; shift >= 0; shift -= 8) tag.push_back(static_cast<uint8_t>(size >> shift));
  tag.push_back(0);
  tag.push_back(0);
  tag.insert(tag.end(), body.begin(), body.end());
}

auto comment(std::string_view description, std::string_view value) -> std::vector<uint8_t> {
  std::vector<uint8_t> body = {0, 'e', 'n', 'g'}; // Latin-1, English
  body.insert(body.end(), description.begin(), description.end());
  body.push_back(0);
  body.insert(body.end(), value.begin(), value.end());
  return body;
}

// `frames` and then `padding` zero bytes as an ID3v2.3 tag, in front of the sound of an MP3 whose
// own tag is dropped.
auto withTag(const std::vector<uint8_t>& mp3, const std::vector<uint8_t>& frames, size_t padding) -> std::vector<uint8_t> {
  size_t audio = 0;
  if (mp3.size() > 10 && std::memcmp(mp3.data(), "ID3", 3) == 0) {
    audio = 10 + ((size_t {mp3[6]} << 21) | (size_t {mp3[7]} << 14) | (size_t {mp3[8]} << 7) | mp3[9]);
  }
  const size_t size = frames.size() + padding;
  std::vector<uint8_t> out = {'I', 'D', '3', 3, 0, 0, static_cast<uint8_t>((size >> 21) & 0x7F),
                              static_cast<uint8_t>((size >> 14) & 0x7F), static_cast<uint8_t>((size >> 7) & 0x7F),
                              static_cast<uint8_t>(size & 0x7F)};
  out.insert(out.end(), frames.begin(), frames.end());
  out.resize(out.size() + padding, 0);
  out.insert(out.end(), mp3.begin() + static_cast<ptrdiff_t>(audio), mp3.end());
  return out;
}

// --- Opus output gain ---------------------------------------------------------------------------

auto opusHead(int16_t gain_q78) -> std::vector<uint8_t> {
  std::vector<uint8_t> head = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 1, 0x38, 0x01, 0x80, 0xBB, 0, 0};
  head.push_back(static_cast<uint8_t>(gain_q78 & 0xFF));
  head.push_back(static_cast<uint8_t>((gain_q78 >> 8) & 0xFF));
  head.push_back(0); // mapping family 0
  return head;
}

// The loudest sample of the clip's sound packets, decoded with a header saying `gain_q78`.
auto opusPeak(const CodecRegistry& codecs, const std::vector<Packet>& packets, const Track& track, int16_t gain_q78)
    -> float {
  for (const CodecDescriptor* desc : codecs.getCodecsByCodecId(OM_CODEC_OPUS)) {
    if (!desc->isDecoding() || std::string_view(desc->name).starts_with("ffmpeg")) continue;
    auto decoder = desc->decoder_factory();
    if (!decoder) continue;
    DecoderOptions options;
    options.format = track.format;
    options.time_base = track.time_base;
    const std::vector<uint8_t> head = opusHead(gain_q78);
    options.extradata = head;
    if (decoder->configure(options) != OM_SUCCESS) continue;
    float peak = 0.0f;
    const auto drain = [&] {
      for (;;) {
        auto result = decoder->receiveFrame();
        if (result.isErr()) return;
        auto received = std::move(result).unwrap();
        if (received.status != ReceivedFrame::Status::Frame) return;
        const auto* samples = std::get_if<AudioSamples>(&received.frame.data);
        if (!samples || samples->format.sample_format != OM_SAMPLE_F32) continue;
        const auto* data = reinterpret_cast<const float*>(samples->planes.getData(0));
        for (uint32_t i = 0; i < samples->nb_samples * samples->format.channels; ++i) {
          peak = std::max(peak, std::abs(data[i]));
        }
      }
    };
    for (const Packet& packet : packets) {
      while (decoder->sendPacket(packet) == OM_CODEC_NEED_MORE_DATA) drain();
      drain();
    }
    return peak;
  }
  fail("no Opus decoder");
  return 0.0f;
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s tests/data\n", argv[0]);
    return 1;
  }
  const std::string dir = std::string(argv[1]) + "/";
  CodecRegistry codecs;
  FormatRegistry formats;
  registerBuiltInCodecs(&codecs);
  registerBuiltInFormats(&formats);

  // FLAC: Vorbis comments.
  if (auto flac = open(readFile(dir + "loudness_tags.flac"), formats, "flac")) {
    expectText(*flac, "flac", REPLAYGAIN_TRACK_GAIN, "-6.48 dB");
    expectText(*flac, "flac", REPLAYGAIN_TRACK_PEAK, "0.988547");
    expectText(*flac, "flac", REPLAYGAIN_ALBUM_GAIN, "-7.10 dB");
    expectText(*flac, "flac", REPLAYGAIN_ALBUM_PEAK, "0.999");
    expectText(*flac, "flac", TITLE, "sine");
    expectInt(*flac, "flac", ENCODER_DELAY, std::nullopt);
  }

  // Ogg Opus: R128 tags, and the pre-skip as the encoder delay. The final granule position counts
  // the pre-skip and not the padding, so what is left is the clip.
  if (auto opus = open(readFile(dir + "loudness_tags.opus"), formats, "opus")) {
    expectText(*opus, "opus", R128_TRACK_GAIN, "-1234");
    expectText(*opus, "opus", R128_ALBUM_GAIN, "-512");
    expectInt(*opus, "opus", ENCODER_DELAY, 312);
    expectEqual("opus duration less the pre-skip", opus->audio()->duration - 312, 12000);

    // The header's output gain is the decoder's to apply: +6 dB doubles the sound, near enough.
    std::vector<Packet> packets;
    for (;;) {
      auto packet = opus->demuxer->readPacket();
      if (packet.isErr()) break;
      Packet p = std::move(packet).unwrap();
      const bool header = p.bytes.size() >= 8 && (std::memcmp(p.bytes.data(), "OpusHead", 8) == 0 ||
                                                  std::memcmp(p.bytes.data(), "OpusTags", 8) == 0);
      if (!header) packets.push_back(std::move(p));
    }
    const float plain = opusPeak(codecs, packets, *opus->audio(), 0);
    const float louder = opusPeak(codecs, packets, *opus->audio(), 6 * 256);
    const double ratio = plain > 0.0f ? louder / plain : 0.0;
    if (std::abs(ratio - std::pow(10.0, 6.0 / 20.0)) > 0.02) {
      fail("opus output gain of +6 dB scaled the peak by " + std::to_string(ratio));
    }
  }

  // Matroska: a track's SimpleTag, the file's, and CodecDelay as the encoder delay.
  if (auto mka = open(readFile(dir + "loudness_tags.mka"), formats, "mka")) {
    expectText(*mka, "mka", REPLAYGAIN_TRACK_GAIN, "-2.50 dB");
    expectText(*mka, "mka", REPLAYGAIN_ALBUM_GAIN, "-4.00 dB");
    expectInt(*mka, "mka", ENCODER_DELAY, 312);
  }

  // MP4: freeform items, and the padding the edit list leaves; its start is in the timestamps.
  if (auto m4a = open(readFile(dir + "loudness_tags.m4a"), formats, "m4a")) {
    expectText(*m4a, "m4a", ITUNSMPB, " 00000000 00000400 000000EF 0000000000002B11 00000000 00000000");
    expectText(*m4a, "m4a", REPLAYGAIN_TRACK_GAIN, "-4.25 dB");
    expectText(*m4a, "m4a", REPLAYGAIN_TRACK_PEAK, "0.750000");
    expectInt(*m4a, "m4a", ENCODER_DELAY, std::nullopt);
    expectInt(*m4a, "m4a", ENCODER_PADDING, 0xEF);
    expectEqual("m4a start", m4a->audio()->start_time, -1024);
    expectEqual("m4a duration less priming and padding", m4a->audio()->duration - 1024 - 0xEF, 11025);
  }

  // MP3: TXXX tags, the LAME header's delay and padding, the header frame not handed on as sound,
  // and iTunes's comments.
  const std::vector<uint8_t> mp3 = readFile(dir + "lame_gapless.mp3");
  if (auto lame = open(mp3, formats, "mp3")) {
    expectText(*lame, "mp3", REPLAYGAIN_TRACK_GAIN, "-3.20 dB");
    expectText(*lame, "mp3", REPLAYGAIN_TRACK_PEAK, "0.5");
    // FFmpeg's LAME header: 576 of the encoder's own and 1071 of padding, both counting the
    // decoder's 529 from where the encoder's delay ends.
    expectInt(*lame, "mp3", ENCODER_DELAY, 576 + 529);
    expectInt(*lame, "mp3", ENCODER_PADDING, 1071 - 529);
    expectEqual("mp3 duration less delay and padding", lame->audio()->duration - (576 + 529) - (1071 - 529), 11025);

    int64_t decoded = 0;
    for (bool first = true;; first = false) {
      auto packet = lame->demuxer->readPacket();
      if (packet.isErr()) break;
      const Packet p = std::move(packet).unwrap();
      if (first) {
        expectEqual("mp3 first packet pts", p.pts, 0);
        const std::string_view body(reinterpret_cast<const char*>(p.bytes.data()), p.bytes.size());
        if (body.find("Info") != std::string_view::npos || body.find("Xing") != std::string_view::npos) {
          fail("mp3: the Info header frame was handed on as a packet");
        }
      }
      decoded += p.duration;
    }
    expectEqual("mp3 samples in the packets", decoded, lame->audio()->duration);
  }

  std::vector<uint8_t> itunes;
  appendFrame(itunes, "COMM", comment("iTunSMPB", " 00000000 00000210 0000038C 0000000000002B11"));
  appendFrame(itunes, "COMM", comment("iTunNORM", " 000001F4 000001F4 00000000 00000000"));
  appendFrame(itunes, "COMM", comment("", "a person wrote this"));
  if (auto tagged = open(withTag(mp3, itunes, 0), formats, "mp3 with iTunes comments")) {
    expectText(*tagged, "mp3 with iTunes comments", ITUNSMPB, " 00000000 00000210 0000038C 0000000000002B11");
    expectText(*tagged, "mp3 with iTunes comments", COMMENT, "a person wrote this");
  }

  // A seek lands where it was asked to however large the tag in front of the sound: 256 KiB of it
  // is over a minute at 32 kbps, which is how far the timestamps used to be off.
  if (auto padded = open(withTag(mp3, {}, 256 * 1024), formats, "mp3 behind a large tag")) {
    const int64_t target = 4410; // 0.1 s
    if (padded->demuxer->seek(0, target) != OM_SUCCESS) {
      fail("mp3 behind a large tag: seek failed");
    } else if (auto packet = padded->demuxer->readPacket(); packet.isErr()) {
      fail("mp3 behind a large tag: nothing after the seek");
    } else if (const int64_t pts = std::move(packet).unwrap().pts; std::abs(pts - target) > 2 * 1152) {
      fail("mp3 behind a large tag: a seek to 4410 landed at " + std::to_string(pts));
    }
  }

  if (failures == 0) std::printf("audio_tags_gapless: all passed\n");
  return failures == 0 ? 0 : 1;
}
