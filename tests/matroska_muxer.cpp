// The Matroska muxer, checked by reading what it writes back through the library's own Matroska
// demuxer: frames that show in another order than they decode, priming stamped before zero or
// stated as ENCODER_DELAY, padding as DiscardPadding, text subtitles, tags alongside chapters,
// track names and languages, and 24-bit PCM.
//
// It uses the clips in tests/data:
//   h264_bframes_aac_tx3g.mp4  two seconds of H.264 with B-frames, AAC with its priming and a
//                              3GPP text track with two cues and the gaps between them, made with
//     printf '1\n00:00:00,200 --> 00:00:00,700\nFirst cue\n\n2\n00:00:01,000 --> 00:00:01,600\nSecond cue, with ünïcode\n\n' > subs.srt
//     ffmpeg -f lavfi -i testsrc2=size=96x64:rate=25:duration=2 \
//            -f lavfi -i sine=frequency=440:sample_rate=44100:duration=2 -i subs.srt \
//            -map 0:v -map 1:a -map 2:s -c:v libx264 -preset veryslow -bf 3 -g 25 -crf 40 \
//            -pix_fmt yuv420p -x264-params b-pyramid=normal -c:a aac -b:a 24k -ac 1 \
//            -c:s mov_text -metadata:s:s:0 language=eng -map_metadata -1 -fflags +bitexact \
//            -flags:v +bitexact -flags:a +bitexact -movflags +faststart h264_bframes_aac_tx3g.mp4
//   h265_320x184_scroll.mkv    HEVC with B-frames in Matroska, which has no decode timestamps
//   loudness_tags.opus         Opus in Ogg, its pre-skip stated as ENCODER_DELAY
//
// Usage: matroska_muxer <tests/data> [directory to leave the written files in]
// Exit codes: 0 pass, 1 fail.

#include <openmedia/format_api.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>
#include <openmedia/metadata_keys.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace openmedia;

namespace {

int failures = 0;
std::string keep_dir;

void fail(const std::string& what) {
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  ++failures;
}

void expectEqual(const std::string& what, int64_t got, int64_t expected) {
  if (got != expected) fail(what + " is " + std::to_string(got) + ", expected " + std::to_string(expected));
}

auto readFile(const std::string& path) -> std::vector<uint8_t> {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

class MemoryOutput final : public OutputStream {
  std::vector<uint8_t>& data_;
  int64_t pos_ = 0;

public:
  explicit MemoryOutput(std::vector<uint8_t>& data) : data_(data) {}

  auto write(std::span<const uint8_t> bytes) -> size_t override {
    if (static_cast<size_t>(pos_) + bytes.size() > data_.size()) data_.resize(static_cast<size_t>(pos_) + bytes.size());
    std::memcpy(data_.data() + pos_, bytes.data(), bytes.size());
    pos_ += static_cast<int64_t>(bytes.size());
    return bytes.size();
  }
  auto tell() const -> int64_t override { return pos_; }
  auto isValid() const -> bool override { return true; }
  auto canSeek() const -> bool override { return true; }
  auto seek(int64_t pos, Whence whence) -> bool override {
    const int64_t base = whence == Whence::BEG ? 0 : whence == Whence::CUR ? pos_ : static_cast<int64_t>(data_.size());
    if (base + pos < 0) return false;
    pos_ = base + pos;
    return true;
  }
  auto flush() -> bool override { return true; }
};

struct Media {
  std::vector<uint8_t> bytes;
  std::unique_ptr<Demuxer> demuxer;
  std::vector<Track> tracks;
  std::vector<Packet> packets;
};

auto copyOf(const Packet& packet) -> Packet {
  Packet copy = packet;
  copy.allocate(packet.bytes.size());
  std::memcpy(copy.bytes.data(), packet.bytes.data(), packet.bytes.size());
  return copy;
}

auto demux(const FormatRegistry& formats, OMContainerId container, std::vector<uint8_t> bytes, const std::string& name)
    -> std::optional<Media> {
  Media media {.bytes = std::move(bytes)};
  media.demuxer = formats.createDecoder(container);
  if (!media.demuxer || media.demuxer->open(InputStream::createMemoryStream(media.bytes)) != OM_SUCCESS) {
    fail(name + ": does not open");
    return std::nullopt;
  }
  media.tracks = media.demuxer->tracks();
  for (;;) {
    auto result = media.demuxer->readPacket();
    if (!result) break;
    media.packets.push_back(copyOf(std::move(result).unwrap()));
  }
  return media;
}

// Writes the tracks and packets into Matroska, packets for which `keep` says false left out.
auto toMkv(const FormatRegistry& formats, const std::vector<Track>& tracks, const std::vector<Packet>& packets,
           const std::string& name, const std::function<bool(const Packet&, size_t)>& keep = {})
    -> std::vector<uint8_t> {
  std::vector<uint8_t> out;
  auto muxer = formats.createEncoder(OM_CONTAINER_MKV);
  if (!muxer || muxer->open(std::make_unique<MemoryOutput>(out)) != OM_SUCCESS) {
    fail(name + ": does not open for writing");
    return {};
  }
  std::vector<int32_t> map;
  for (const Track& track : tracks) {
    map.push_back(muxer->addTrack(track));
    if (map.back() < 0) fail(name + ": track " + std::to_string(map.size() - 1) + " refused");
  }
  for (size_t i = 0; i < packets.size(); ++i) {
    if (keep && !keep(packets[i], i)) continue;
    Packet packet = packets[i];
    if (packet.stream_index < 0 || static_cast<size_t>(packet.stream_index) >= map.size()) continue;
    packet.stream_index = map[static_cast<size_t>(packet.stream_index)];
    if (muxer->writePacket(packet) != OM_SUCCESS) {
      fail(name + ": packet " + std::to_string(i) + " refused");
      return {};
    }
  }
  if (muxer->finalize() != OM_SUCCESS) fail(name + ": finalize failed");
  if (!keep_dir.empty()) {
    std::ofstream(keep_dir + "/" + name + ".mkv", std::ios::binary).write(reinterpret_cast<const char*>(out.data()),
                                                                         static_cast<std::streamsize>(out.size()));
  }
  return out;
}

// floor(v * mul / div) for mul >= 0, div > 0 in 64 bits: no __int128, which MSVC lacks.
auto mulDivFloor(int64_t v, int64_t mul, int64_t div) -> int64_t {
  int64_t q = v / div, r = v % div;
  if (r < 0) r += div, --q;
  return q * mul + r * (mul / div) + r * (mul % div) / div;
}

auto toMicros(int64_t ts, Rational tb) -> int64_t {
  if (tb.num <= 0 || tb.den <= 0) return ts;
  return mulDivFloor(ts, int64_t {tb.num} * 1'000'000, tb.den);
}

auto ofTrack(const Media& media, int32_t index) -> std::vector<const Packet*> {
  std::vector<const Packet*> out;
  for (const Packet& p : media.packets) {
    if (p.stream_index == index) out.push_back(&p);
  }
  return out;
}

auto trackOfType(const Media& media, OMMediaType type) -> int32_t {
  for (size_t i = 0; i < media.tracks.size(); ++i) {
    if (media.tracks[i].format.type == type) return static_cast<int32_t>(i);
  }
  return -1;
}

auto text(const Packet& p) -> std::string { return {reinterpret_cast<const char*>(p.bytes.data()), p.bytes.size()}; }

// Matroska keeps milliseconds.
constexpr int64_t TOLERANCE_US = 1000;

// Each packet of `want` in `have`, in the same order with the same bytes, shown `shift_us` later.
void expectSameTrack(const Media& want, int32_t want_index, const Media& have, int32_t have_index,
                     const std::string& name, int64_t shift_us = 0, size_t skip = 0) {
  const auto a = ofTrack(want, want_index);
  const auto b = ofTrack(have, have_index);
  expectEqual(name + ": packet count", static_cast<int64_t>(b.size()), static_cast<int64_t>(a.size() - skip));
  const Rational ta = want.tracks[static_cast<size_t>(want_index)].time_base;
  const Rational tb = have.tracks[static_cast<size_t>(have_index)].time_base;
  size_t keys_a = 0, keys_b = 0;
  for (size_t i = 0; i < b.size() && i + skip < a.size(); ++i) {
    const Packet& pa = *a[i + skip];
    const Packet& pb = *b[i];
    keys_a += pa.is_keyframe;
    keys_b += pb.is_keyframe;
    if (!std::ranges::equal(pa.bytes, pb.bytes)) {
      fail(name + ": packet " + std::to_string(i) + " bytes differ");
      return;
    }
    const int64_t ua = toMicros(pa.pts, ta) + shift_us, ub = toMicros(pb.pts, tb);
    if (std::abs(ua - ub) > TOLERANCE_US) {
      fail(name + ": packet " + std::to_string(i) + " shows at " + std::to_string(ub) + " us, expected " + std::to_string(ua));
      return;
    }
  }
  expectEqual(name + ": key frames", static_cast<int64_t>(keys_b), static_cast<int64_t>(keys_a));
}

// MP4 with B-frames, AAC priming stamped before zero, and 3GPP text.
void mp4Remux(const FormatRegistry& formats, const std::string& dir) {
  const std::string name = "mp4 remux";
  const auto source = demux(formats, OM_CONTAINER_MP4, readFile(dir + "/h264_bframes_aac_tx3g.mp4"), name + " source");
  if (!source) return;
  const int32_t sv = trackOfType(*source, OM_MEDIA_VIDEO), sa = trackOfType(*source, OM_MEDIA_AUDIO),
                ss = trackOfType(*source, OM_MEDIA_SUBTITLE);
  if (sv < 0 || sa < 0 || ss < 0) return fail(name + ": source lacks a track");
  const auto audio_in = ofTrack(*source, sa);
  const Track& audio_track = source->tracks[static_cast<size_t>(sa)];
  const int64_t priming_us = -toMicros(audio_in.front()->pts, audio_track.time_base);
  if (priming_us <= 0) fail(name + ": source has no priming before zero");

  auto bytes = toMkv(formats, source->tracks, source->packets, "mp4_remux");
  const auto out = demux(formats, OM_CONTAINER_MKV, std::move(bytes), name);
  if (!out) return;
  expectEqual(name + ": track count", static_cast<int64_t>(out->tracks.size()), 3);
  const int32_t ov = trackOfType(*out, OM_MEDIA_VIDEO), oa = trackOfType(*out, OM_MEDIA_AUDIO),
                os = trackOfType(*out, OM_MEDIA_SUBTITLE);
  if (ov < 0 || oa < 0 || os < 0) return fail(name + ": a track went missing");

  expectSameTrack(*source, sv, *out, ov, name + " video");
  // The priming moves after zero, and CodecDelay says how much of it there is.
  expectSameTrack(*source, sa, *out, oa, name + " audio", priming_us);
  const int64_t rate = audio_track.format.audio.sample_rate;
  expectEqual(name + ": encoder delay", out->tracks[static_cast<size_t>(oa)].metadata.getInt32(ENCODER_DELAY, -1),
              (priming_us * rate + 500'000) / 1'000'000);
  // The padding past the end of the sound goes on the last block as DiscardPadding, and what is
  // left to hear is its duration.
  const int64_t padding = audio_track.metadata.getInt32(ENCODER_PADDING, 0);
  if (padding <= 0 || padding >= 1024) fail(name + ": source states no padding within its last frame");
  const auto audio_out = ofTrack(*out, oa);
  if (!audio_out.empty()) {
    const int64_t last_us = toMicros(audio_out.back()->duration, out->tracks[static_cast<size_t>(oa)].time_base);
    const int64_t want_us = (1024 - padding) * 1'000'000 / rate;
    if (std::abs(last_us - want_us) > TOLERANCE_US) {
      fail(name + ": last audio frame lasts " + std::to_string(last_us) + " us, expected " + std::to_string(want_us));
    }
  }

  // The cues as text, the empty samples between them left out.
  expectEqual(name + ": subtitle codec", out->tracks[static_cast<size_t>(os)].format.codec_id, OM_CODEC_SUBRIP);
  const auto cues = ofTrack(*out, os);
  expectEqual(name + ": subtitle count", static_cast<int64_t>(cues.size()), 2);
  struct Cue {
    const char* text;
    int64_t start_us, duration_us;
  };
  const Cue want[] = {{"First cue", 200'000, 500'000}, {"Second cue, with \xC3\xBCn\xC3\xAF" "code", 1'000'000, 600'000}};
  const Rational tb = out->tracks[static_cast<size_t>(os)].time_base;
  for (size_t i = 0; i < cues.size() && i < std::size(want); ++i) {
    if (text(*cues[i]) != want[i].text) fail(name + ": cue " + std::to_string(i) + " is \"" + text(*cues[i]) + "\"");
    if (std::abs(toMicros(cues[i]->pts, tb) - want[i].start_us) > TOLERANCE_US) fail(name + ": cue " + std::to_string(i) + " start");
    if (std::abs(toMicros(cues[i]->duration, tb) - want[i].duration_us) > TOLERANCE_US) {
      fail(name + ": cue " + std::to_string(i) + " lasts " + std::to_string(toMicros(cues[i]->duration, tb)) + " us");
    }
  }
}

// Matroska HEVC with B-frames and presentation times only, back into Matroska.
void hevcRemux(const FormatRegistry& formats, const std::string& dir) {
  const std::string name = "hevc remux";
  const auto source = demux(formats, OM_CONTAINER_MKV, readFile(dir + "/h265_320x184_scroll.mkv"), name + " source");
  if (!source) return;
  bool reordered = false;
  for (size_t i = 1; i < source->packets.size(); ++i) reordered |= source->packets[i].pts < source->packets[i - 1].pts;
  if (!reordered) fail(name + ": source has no B-frames");
  auto bytes = toMkv(formats, source->tracks, source->packets, "hevc_remux");
  const auto out = demux(formats, OM_CONTAINER_MKV, std::move(bytes), name);
  if (out) expectSameTrack(*source, 0, *out, 0, name);
}

// Opus with its pre-skip as ENCODER_DELAY, and the same with the pre-skip stamped before zero
// instead. Both read back with CodecDelay as ENCODER_DELAY and the times from zero.
void opusRemux(const FormatRegistry& formats, const std::string& dir) {
  const auto source = demux(formats, OM_CONTAINER_OGG, readFile(dir + "/loudness_tags.opus"), "opus source");
  if (!source) return;
  const int64_t pre_skip = source->tracks.front().metadata.getInt32(ENCODER_DELAY, -1);
  expectEqual("opus source: pre-skip", pre_skip, 312);
  // OpusHead and OpusTags come as packets from Ogg; Matroska has them in CodecPrivate.
  const auto audio = [](const Packet&, size_t i) { return i >= 2; };

  for (const bool before_zero : {false, true}) {
    const std::string name = before_zero ? "opus before zero" : "opus delay";
    std::vector<Track> tracks = source->tracks;
    std::vector<Packet> packets = source->packets;
    if (before_zero) {
      tracks.front().metadata.remove(ENCODER_DELAY);
      const Rational tb = tracks.front().time_base;
      const int64_t shift = pre_skip * tb.den / (48'000LL * tb.num);
      for (size_t i = 2; i < packets.size(); ++i) packets[i].pts -= shift, packets[i].dts = packets[i].pts;
    }
    auto bytes = toMkv(formats, tracks, packets, before_zero ? "opus_before_zero" : "opus_delay", audio);
    const auto out = demux(formats, OM_CONTAINER_MKV, std::move(bytes), name);
    if (!out) continue;
    expectSameTrack(*source, 0, *out, 0, name, 0, 2);
    expectEqual(name + ": encoder delay", out->tracks.front().metadata.getInt32(ENCODER_DELAY, -1), pre_skip);
  }
}

// Each text codec, with block durations.
void textSubtitles(const FormatRegistry& formats) {
  struct Case {
    const char* name;
    OMCodecId codec;
    const char* in;
    const char* out;
  };
  const Case cases[] = {
      {"srt", OM_CODEC_SUBRIP, "Hello\nworld", "Hello\nworld"},
      {"ass", OM_CODEC_ASS, "Dialogue: 0,0:00:00.50,0:00:01.25,Default,,0,0,0,,Hello {\\i1}world",
       "0,0,Default,,0,0,0,,Hello {\\i1}world"},
      {"webvtt", OM_CODEC_WEBVTT, "Hello <b>world</b>", "Hello <b>world</b>"},
  };
  for (const Case& c : cases) {
    const std::string name = std::string("subtitles ") + c.name;
    Track track;
    track.format.type = OM_MEDIA_SUBTITLE;
    track.format.codec_id = c.codec;
    track.time_base = {1, 1000};
    Packet packet;
    const std::string_view in = c.in;
    packet.allocate(in.size());
    std::memcpy(packet.bytes.data(), in.data(), in.size());
    packet.stream_index = 0;
    packet.pts = packet.dts = 500;
    packet.duration = 750;
    packet.is_keyframe = true;
    auto bytes = toMkv(formats, {track}, {packet}, std::string("subtitles_") + c.name);
    const auto out = demux(formats, OM_CONTAINER_MKV, std::move(bytes), name);
    if (!out) continue;
    if (out->packets.size() != 1) {
      fail(name + ": " + std::to_string(out->packets.size()) + " packets");
      continue;
    }
    const Packet& p = out->packets.front();
    const Rational tb = out->tracks.front().time_base;
    expectEqual(name + ": codec", out->tracks.front().format.codec_id, c.codec);
    if (text(p) != c.out) fail(name + ": text is \"" + text(p) + "\"");
    expectEqual(name + ": start", toMicros(p.pts, tb), 500'000);
    expectEqual(name + ": duration", toMicros(p.duration, tb), 750'000);
    if (c.codec == OM_CODEC_ASS && out->tracks.front().extradata.empty()) fail(name + ": no script header");
  }
}

// Chapters and tags both: libwebm's seek head holds one of them only, so the tags go after the
// clusters and must still be found there.
void tagsWithChapters(const FormatRegistry& formats) {
  const std::string name = "tags with chapters";
  std::vector<uint8_t> out;
  auto muxer = formats.createEncoder(OM_CONTAINER_MKV);
  if (!muxer || muxer->open(std::make_unique<MemoryOutput>(out)) != OM_SUCCESS) {
    fail(name + ": does not open for writing");
    return;
  }
  Track track;
  track.format.type = OM_MEDIA_SUBTITLE;
  track.format.codec_id = OM_CODEC_SUBRIP;
  track.time_base = {1, 1000};
  const int32_t index = muxer->addTrack(track);
  Dictionary metadata;
  metadata.setString(TITLE, std::string_view("Tagged"));
  metadata.setString(ARTIST, std::string_view("Someone"));
  const Chapter chapters[] = {{.start_us = 0, .title = "One"}, {.start_us = 1'000'000, .title = "Two"}};
  if (muxer->setMetadata(metadata) != OM_SUCCESS || muxer->setChapters(chapters) != OM_SUCCESS) {
    fail(name + ": metadata or chapters refused");
  }
  Packet packet;
  constexpr std::string_view TEXT = "Hello";
  packet.allocate(TEXT.size());
  std::memcpy(packet.bytes.data(), TEXT.data(), TEXT.size());
  packet.stream_index = index;
  packet.pts = packet.dts = 1500;
  packet.duration = 500;
  packet.is_keyframe = true;
  if (muxer->writePacket(packet) != OM_SUCCESS) fail(name + ": packet refused");
  if (muxer->finalize() != OM_SUCCESS) {
    fail(name + ": finalize failed");
    return;
  }

  const auto media = demux(formats, OM_CONTAINER_MKV, std::move(out), name);
  if (!media) return;
  if (media->demuxer->metadata().getString(TITLE) != "Tagged") fail(name + ": title lost");
  if (media->demuxer->metadata().getString(ARTIST) != "Someone") fail(name + ": artist lost");
  const auto& read = media->demuxer->chapters();
  expectEqual(name + ": chapters", static_cast<int64_t>(read.size()), 2);
  if (read.size() == 2) {
    expectEqual(name + ": second chapter", read[1].start_us, 1'000'000);
    if (read[1].title != "Two") fail(name + ": second chapter is \"" + read[1].title + "\"");
  }
  expectEqual(name + ": packets", static_cast<int64_t>(media->packets.size()), 1);
}

// Per-track Name and Language: German goes in as "de", is written in Matroska's bibliographic
// form ("ger") and read back as MP4 has it ("deu"); a track without one stays undetermined
// instead of turning English.
void trackNamesAndLanguages(const FormatRegistry& formats) {
  const std::string name = "track names";
  std::vector<uint8_t> out;
  auto muxer = formats.createEncoder(OM_CONTAINER_MKV);
  if (!muxer || muxer->open(std::make_unique<MemoryOutput>(out)) != OM_SUCCESS) {
    fail(name + ": does not open for writing");
    return;
  }
  struct Want {
    std::string_view title, language, read_back;
  };
  constexpr Want WANT[] = {{"Русские", "rus", "rus"}, {"Deutsch", "de", "deu"}, {"", "", ""}};
  std::vector<int32_t> indices;
  for (const Want& want : WANT) {
    Track track;
    track.format.type = OM_MEDIA_SUBTITLE;
    track.format.codec_id = OM_CODEC_SUBRIP;
    track.time_base = {1, 1000};
    if (!want.title.empty()) track.metadata.setString(TITLE, want.title);
    if (!want.language.empty()) track.metadata.setString(LANGUAGE, want.language);
    indices.push_back(muxer->addTrack(track));
  }
  for (const int32_t index : indices) {
    Packet packet;
    packet.allocate(2);
    std::memcpy(packet.bytes.data(), "Hi", 2);
    packet.stream_index = index;
    packet.pts = packet.dts = 100;
    packet.duration = 500;
    packet.is_keyframe = true;
    if (muxer->writePacket(packet) != OM_SUCCESS) fail(name + ": packet refused");
  }
  if (muxer->finalize() != OM_SUCCESS) {
    fail(name + ": finalize failed");
    return;
  }
  constexpr std::string_view GER = "ger";
  if (std::search(out.begin(), out.end(), GER.begin(), GER.end()) == out.end()) fail(name + ": no \"ger\" in the file");

  const auto media = demux(formats, OM_CONTAINER_MKV, std::move(out), name);
  if (!media) return;
  const auto& tracks = media->demuxer->tracks();
  expectEqual(name + ": tracks", static_cast<int64_t>(tracks.size()), 3);
  for (size_t i = 0; i < std::min<size_t>(tracks.size(), 3); ++i) {
    const std::string title = tracks[i].metadata.getString(TITLE);
    const std::string language = tracks[i].metadata.getString(LANGUAGE);
    if (title != WANT[i].title) fail(name + ": track " + std::to_string(i) + " titled \"" + title + "\"");
    if (language != WANT[i].read_back) fail(name + ": track " + std::to_string(i) + " language \"" + language + "\"");
  }
}

// 24-bit PCM is A_PCM/INT/LIT or A_PCM/INT/BIG with BitDepth 24, and comes back as S24, not as the
// 16-bit samples the codec id alone would say. S16LE with a bit depth of 24, as callers had to
// write it before S24 existed, still makes 24-bit Matroska.
void pcm24(const FormatRegistry& formats) {
  struct Case {
    OMCodecId written, read;
    const char* name;
  };
  constexpr Case CASES[] = {{OM_CODEC_PCM_S24LE, OM_CODEC_PCM_S24LE, "pcm24 le"},
                            {OM_CODEC_PCM_S24BE, OM_CODEC_PCM_S24BE, "pcm24 be"},
                            {OM_CODEC_PCM_S16LE, OM_CODEC_PCM_S24LE, "pcm24 as s16 + depth"}};
  for (const auto& [codec, expected, case_name] : CASES) {
    const std::string name = case_name;
    std::vector<uint8_t> out;
    auto muxer = formats.createEncoder(OM_CONTAINER_MKV);
    if (!muxer || muxer->open(std::make_unique<MemoryOutput>(out)) != OM_SUCCESS) {
      fail(name + ": does not open for writing");
      continue;
    }
    Track track;
    track.format.type = OM_MEDIA_AUDIO;
    track.format.codec_id = codec;
    track.format.audio = {.sample_rate = 48000, .channels = 2, .bit_depth = 24};
    track.time_base = {1, 48000};
    const int32_t index = muxer->addTrack(track);
    std::vector<uint8_t> want;
    for (int p = 0; p < 4; ++p) {
      Packet packet;
      packet.allocate(480 * 2 * 3);
      for (size_t i = 0; i < packet.bytes.size(); ++i) packet.bytes[i] = static_cast<uint8_t>(i * 29 + p);
      want.insert(want.end(), packet.bytes.begin(), packet.bytes.end());
      packet.stream_index = index;
      packet.pts = packet.dts = p * 480;
      packet.duration = 480;
      packet.is_keyframe = true;
      if (muxer->writePacket(packet) != OM_SUCCESS) fail(name + ": packet refused");
    }
    if (muxer->finalize() != OM_SUCCESS) {
      fail(name + ": finalize failed");
      continue;
    }
    const auto media = demux(formats, OM_CONTAINER_MKV, std::move(out), name);
    if (!media) continue;
    const Track& read = media->demuxer->tracks().at(0);
    if (read.format.codec_id != expected) fail(name + ": read back as another codec");
    expectEqual(name + ": bit depth", read.format.audio.bit_depth, 24);
    std::vector<uint8_t> got;
    for (const Packet& packet : media->packets) got.insert(got.end(), packet.bytes.begin(), packet.bytes.end());
    if (got != want) fail(name + ": samples changed");
  }
}

} // namespace

auto main(int argc, char** argv) -> int {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s <tests/data> [directory to leave the written files in]\n", argv[0]);
    return 1;
  }
  const std::string dir = argv[1];
  if (argc > 2) keep_dir = argv[2];
  FormatRegistry formats;
  registerBuiltInFormats(&formats);

  mp4Remux(formats, dir);
  hevcRemux(formats, dir);
  opusRemux(formats, dir);
  textSubtitles(formats);
  tagsWithChapters(formats);
  trackNamesAndLanguages(formats);
  pcm24(formats);

  if (failures) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("PASS\n");
  return 0;
}
