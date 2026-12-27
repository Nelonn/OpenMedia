// The ISO BMFF muxer, checked by reading what it writes back through the library's own
// demuxers: every packet's bytes and timing, gapless trimming, tags, chapters and the encryption
// records, for progressive, fast-start (moved in place or staged) and fragmented files alike; Opus's OpusHead through dOps,
// 24-bit PCM, the ProRes profiles' four-CCs and the DNxHD/DNxHR ones with their profiles. Also
// the chapters of the Matroska muxer.
//
// It uses the clips in tests/data, made as their own tests say:
//   loudness_tags.m4a        AAC with 1024 frames of priming and a trimmed end, and tags
//   loudness_tags.opus       Opus in Ogg, whose headers the demuxer hands over as packets
//   h265_320x184_scroll.mkv  HEVC in Matroska, which has no decode timestamps
//
// Exit codes: 0 pass, 1 fail.

#include <openmedia/format_api.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>
#include <openmedia/metadata_keys.hpp>
#include <openmedia/muxer_options.hpp>

#include <algorithm>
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

void expectEqual(const std::string& what, int64_t got, int64_t expected) {
  if (got != expected) fail(what + " is " + std::to_string(got) + ", expected " + std::to_string(expected));
}

auto readFile(const std::string& path) -> std::vector<uint8_t> {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// Bytes any MemoryOutput was asked to give back, which only moving in place does.
size_t memory_reads = 0;

// An output in memory, seekable or not, and when seekable readable back or not.
class MemoryOutput final : public OutputStream {
  std::vector<uint8_t>& data_;
  int64_t pos_ = 0;
  bool seekable_;
  bool readable_;

public:
  MemoryOutput(std::vector<uint8_t>& data, bool seekable, bool readable = false)
      : data_(data), seekable_(seekable), readable_(seekable && readable) {}

  auto write(std::span<const uint8_t> bytes) -> size_t override {
    if (static_cast<size_t>(pos_) + bytes.size() > data_.size()) data_.resize(static_cast<size_t>(pos_) + bytes.size());
    std::memcpy(data_.data() + pos_, bytes.data(), bytes.size());
    pos_ += static_cast<int64_t>(bytes.size());
    return bytes.size();
  }
  auto tell() const -> int64_t override { return pos_; }
  auto isValid() const -> bool override { return true; }
  auto canSeek() const -> bool override { return seekable_; }
  auto seek(int64_t pos, Whence whence) -> bool override {
    if (!seekable_) return false;
    const int64_t base = whence == Whence::BEG ? 0 : whence == Whence::CUR ? pos_ : static_cast<int64_t>(data_.size());
    if (base + pos < 0) return false;
    pos_ = base + pos;
    return true;
  }
  auto flush() -> bool override { return true; }
  auto canRead() const -> bool override { return readable_; }
  auto read(std::span<uint8_t> bytes) -> size_t override {
    if (!readable_ || static_cast<size_t>(pos_) >= data_.size()) return 0;
    const size_t n = std::min(bytes.size(), data_.size() - static_cast<size_t>(pos_));
    std::memcpy(bytes.data(), data_.data() + pos_, n);
    pos_ += static_cast<int64_t>(n);
    memory_reads += n;
    return n;
  }
};

struct Media {
  std::vector<uint8_t> bytes; // what a memory input reads from
  std::unique_ptr<Demuxer> demuxer;
  std::vector<Packet> packets;
};

auto demux(const FormatRegistry& formats, OMContainerId container, std::vector<uint8_t> bytes, const std::string& name)
    -> std::optional<Media> {
  Media media {.bytes = std::move(bytes)};
  media.demuxer = formats.createDecoder(container);
  if (!media.demuxer || media.demuxer->open(InputStream::createMemoryStream(media.bytes)) != OM_SUCCESS) {
    fail(name + ": does not open");
    return std::nullopt;
  }
  for (;;) {
    auto result = media.demuxer->readPacket();
    if (!result) break;
    Packet packet = std::move(result).unwrap();
    // Copied out: a packet may point into a buffer the demuxer reuses.
    Packet copy = packet;
    copy.allocate(packet.bytes.size());
    std::memcpy(copy.bytes.data(), packet.bytes.data(), packet.bytes.size());
    media.packets.push_back(std::move(copy));
  }
  return media;
}

struct MuxSetup {
  Dictionary options;
  Dictionary metadata;
  std::vector<Chapter> chapters;
  bool seekable = true;
  // Lets the muxer read back what it wrote, to move the media in place rather than stage it.
  bool readable = false;
  // Called on every packet before it goes in.
  void (*touch)(Packet&, size_t) = nullptr;
};

auto mux(const FormatRegistry& formats, OMContainerId container, const Media& source, const MuxSetup& setup,
         const std::string& name) -> std::vector<uint8_t> {
  std::vector<uint8_t> out;
  auto muxer = formats.createEncoder(container);
  if (!muxer) {
    fail(name + ": no muxer");
    return {};
  }
  if (muxer->setOptions(setup.options) != OM_SUCCESS) fail(name + ": options refused");
  if (muxer->open(std::make_unique<MemoryOutput>(out, setup.seekable, setup.readable)) != OM_SUCCESS) {
    fail(name + ": does not open for writing");
    return {};
  }
  std::vector<int32_t> map;
  for (const Track& track : source.demuxer->tracks()) map.push_back(muxer->addTrack(track));
  if (muxer->setMetadata(setup.metadata) != OM_SUCCESS) fail(name + ": metadata refused");
  if (!setup.chapters.empty() && muxer->setChapters(setup.chapters) != OM_SUCCESS) fail(name + ": chapters refused");
  for (size_t i = 0; i < source.packets.size(); ++i) {
    Packet packet = source.packets[i];
    if (packet.stream_index < 0 || static_cast<size_t>(packet.stream_index) >= map.size()) continue;
    packet.stream_index = map[static_cast<size_t>(packet.stream_index)];
    if (setup.touch) setup.touch(packet, i);
    if (muxer->writePacket(packet) != OM_SUCCESS) {
      fail(name + ": packet " + std::to_string(i) + " refused");
      return {};
    }
  }
  if (muxer->finalize() != OM_SUCCESS) fail(name + ": finalize failed");
  return out;
}

// floor(v * mul / div) for mul >= 0, div > 0 in 64 bits: no __int128, which MSVC lacks.
auto mulDivFloor(int64_t v, int64_t mul, int64_t div) -> int64_t {
  int64_t q = v / div, r = v % div;
  if (r < 0) r += div, --q;
  return q * mul + r * (mul / div) + r * (mul % div) / div;
}

// Rounded toward zero.
auto toMicros(int64_t ts, Rational tb) -> int64_t {
  if (tb.num <= 0 || tb.den <= 0) return ts;
  const int64_t mul = int64_t {tb.num} * 1'000'000;
  return ts < 0 ? -mulDivFloor(-ts, mul, tb.den) : mulDivFloor(ts, mul, tb.den);
}

auto boxAt(const std::vector<uint8_t>& file, std::string_view type) -> int64_t {
  size_t pos = 0;
  while (pos + 8 <= file.size()) {
    uint64_t size = (uint64_t {file[pos]} << 24) | (uint64_t {file[pos + 1]} << 16) | (uint64_t {file[pos + 2]} << 8) | file[pos + 3];
    if (size == 1 && pos + 16 <= file.size()) {
      size = 0;
      for (int i = 0; i < 8; ++i) size = size << 8 | file[pos + 8 + i];
    }
    if (std::memcmp(file.data() + pos + 4, type.data(), 4) == 0) return static_cast<int64_t>(pos);
    if (size < 8) return -1;
    pos += size;
  }
  return -1;
}

// Every packet of `got` as `expected` had it: bytes and presentation time, the latter less
// `shift_us` -- priming a source states as ENCODER_DELAY, which ISO BMFF stamps before zero.
void expectSamePackets(const Media& expected, const Media& got, const std::string& name, size_t skip_expected = 0,
                       int64_t shift_us = 0) {
  const auto& want = expected.packets;
  const auto& have = got.packets;
  expectEqual(name + ": packet count", static_cast<int64_t>(have.size()), static_cast<int64_t>(want.size() - skip_expected));
  const Rational want_tb = expected.demuxer->tracks().front().time_base;
  const Rational have_tb = got.demuxer->tracks().front().time_base;
  for (size_t i = 0; i < have.size() && i + skip_expected < want.size(); ++i) {
    const Packet& a = want[i + skip_expected];
    const Packet& b = have[i];
    if (a.bytes.size() != b.bytes.size() || !std::equal(a.bytes.begin(), a.bytes.end(), b.bytes.begin())) {
      fail(name + ": packet " + std::to_string(i) + " bytes differ");
      return;
    }
    const int64_t pa = toMicros(a.pts, want_tb) - shift_us, pb = toMicros(b.pts, have_tb);
    if (std::abs(pa - pb) > 1) {
      fail(name + ": packet " + std::to_string(i) + " pts " + std::to_string(pb) + " us, expected " + std::to_string(pa));
      return;
    }
  }
}

void expectChapters(const std::vector<Chapter>& got, const std::vector<Chapter>& want, const std::string& name) {
  expectEqual(name + ": chapter count", static_cast<int64_t>(got.size()), static_cast<int64_t>(want.size()));
  for (size_t i = 0; i < got.size() && i < want.size(); ++i) {
    if (got[i].title != want[i].title) fail(name + ": chapter " + std::to_string(i) + " is \"" + got[i].title + "\"");
    if (std::abs(got[i].start_us - want[i].start_us) > 1000) {
      fail(name + ": chapter " + std::to_string(i) + " starts at " + std::to_string(got[i].start_us));
    }
  }
}

auto trackInt(const Media& media, const Key& key) -> int64_t {
  return media.demuxer->tracks().front().metadata.getInt32(key, -1);
}

const std::vector<Chapter> CHAPTERS = {{0, -1, "Intro"}, {120'000, -1, "Second part"}};

void aacGapless(const FormatRegistry& formats, const std::string& dir) {
  const auto source = demux(formats, OM_CONTAINER_MP4, readFile(dir + "/loudness_tags.m4a"), "m4a source");
  if (!source) return;
  // The priming comes stamped before zero, the padding as ENCODER_PADDING.
  const int64_t padding = trackInt(*source, ENCODER_PADDING);
  expectEqual("m4a source: first pts", source->packets.front().pts, -1024);

  struct Variant {
    const char* name;
    bool fragmented;
    const char* segment_index;
    bool faststart;
    bool seekable;
  };
  for (const Variant v : {Variant {"progressive", false, nullptr, false, true},
                          Variant {"faststart", false, nullptr, true, true},
                          Variant {"unseekable", false, nullptr, false, false},
                          Variant {"fragmented", true, nullptr, false, true},
                          Variant {"fragmented+sidx", true, "global", false, true}}) {
    const std::string name = std::string("aac ") + v.name;
    MuxSetup setup;
    setup.seekable = v.seekable;
    setup.metadata = source->demuxer->metadata();
    setup.chapters = CHAPTERS;
    if (v.fragmented) setup.options.setBool(muxer_option::FRAGMENTED, true);
    if (v.segment_index) setup.options.setString(muxer_option::MP4_SEGMENT_INDEX, std::string_view(v.segment_index));
    if (v.faststart) setup.options.setBool(muxer_option::MP4_FASTSTART, true);
    auto bytes = mux(formats, OM_CONTAINER_MP4, *source, setup, name);
    if (bytes.empty()) continue;
    if (!v.fragmented && !(boxAt(bytes, "mdat") > boxAt(bytes, "moov")) && (v.faststart || !v.seekable)) {
      fail(name + ": moov does not come first");
    }
    const auto out = demux(formats, OM_CONTAINER_MP4, std::move(bytes), name);
    if (!out) continue;
    expectSamePackets(*source, *out, name);
    if (!v.fragmented) expectEqual(name + ": encoder padding", trackInt(*out, ENCODER_PADDING), padding);
    const std::string gain = out->demuxer->metadata().getString(REPLAYGAIN_TRACK_GAIN);
    if (gain != source->demuxer->metadata().getString(REPLAYGAIN_TRACK_GAIN)) fail(name + ": replaygain is \"" + gain + "\"");
    expectChapters(out->demuxer->chapters(), CHAPTERS, name);
  }
}

void hevcWithoutDecodeTimes(const FormatRegistry& formats, const std::string& dir) {
  const auto source = demux(formats, OM_CONTAINER_MKV, readFile(dir + "/h265_320x184_scroll.mkv"), "hevc source");
  if (!source) return;
  for (const bool fragmented : {false, true}) {
    const std::string name = fragmented ? "hevc fragmented" : "hevc";
    MuxSetup setup;
    if (fragmented) setup.options.setBool(muxer_option::FRAGMENTED, true);
    auto bytes = mux(formats, OM_CONTAINER_MP4, *source, setup, name);
    const auto out = demux(formats, OM_CONTAINER_MP4, std::move(bytes), name);
    if (!out) continue;
    expectEqual(name + ": packet count", static_cast<int64_t>(out->packets.size()), static_cast<int64_t>(source->packets.size()));

    // The same presentation times, decode times rising and never after presentation.
    const Rational in_tb = source->demuxer->tracks().front().time_base;
    const Rational out_tb = out->demuxer->tracks().front().time_base;
    std::vector<int64_t> want, have;
    for (const Packet& p : source->packets) want.push_back(toMicros(p.pts, in_tb));
    int64_t last_dts = INT64_MIN;
    size_t keys_in = 0, keys_out = 0;
    for (const Packet& p : source->packets) keys_in += p.is_keyframe;
    for (const Packet& p : out->packets) {
      have.push_back(toMicros(p.pts, out_tb));
      if (p.dts < last_dts) fail(name + ": decode times go back");
      if (p.dts > p.pts) fail(name + ": a frame decodes after it is shown");
      last_dts = p.dts;
      keys_out += p.is_keyframe;
    }
    std::ranges::sort(want);
    std::ranges::sort(have);
    for (size_t i = 0; i < want.size() && i < have.size(); ++i) {
      if (std::abs(want[i] - have[i]) > 1) {
        fail(name + ": presentation times differ at " + std::to_string(i));
        break;
      }
    }
    expectEqual(name + ": key frames", static_cast<int64_t>(keys_out), static_cast<int64_t>(keys_in));
  }
}

void opusFromOgg(const FormatRegistry& formats, const std::string& dir) {
  const auto source = demux(formats, OM_CONTAINER_OGG, readFile(dir + "/loudness_tags.opus"), "opus source");
  if (!source) return;
  auto bytes = mux(formats, OM_CONTAINER_MP4, *source, {}, "opus");
  const auto out = demux(formats, OM_CONTAINER_MP4, std::move(bytes), "opus");
  if (!out) return;
  // OpusHead and OpusTags stay out of the samples, and the pre-skip goes before zero.
  const int64_t pre_skip = trackInt(*source, ENCODER_DELAY);
  expectEqual("opus source: pre-skip", pre_skip, 312);
  expectSamePackets(*source, *out, "opus", 2, pre_skip * 1'000'000 / 48'000);
  // dOps comes back as the OpusHead it was made from, which is what the Opus decoder takes.
  // (Ogg hands its OpusHead over as the first packet.)
  const auto& head_in = source->packets.at(0).bytes;
  const auto& head_out = out->demuxer->tracks().at(0).extradata;
  if (head_out.size() < 19 || std::memcmp(head_out.data(), "OpusHead", 8) != 0) fail("opus: extradata is not an OpusHead");
  if (!std::ranges::equal(head_in, head_out)) fail("opus: OpusHead changed on the way through dOps");
}

// Encryption records the muxer only carries: made-up IVs on clear AAC, read back as written.
void commonEncryption(const FormatRegistry& formats, const std::string& dir) {
  const auto source = demux(formats, OM_CONTAINER_MP4, readFile(dir + "/loudness_tags.m4a"), "cenc source");
  if (!source) return;
  for (const bool fragmented : {false, true}) {
    const std::string name = fragmented ? "cenc fragmented" : "cenc";
    MuxSetup setup;
    if (fragmented) setup.options.setBool(muxer_option::FRAGMENTED, true);
    setup.touch = [](Packet& packet, size_t i) {
      auto enc = std::make_shared<SampleEncryption>();
      enc->scheme = OM_ENCRYPTION_CENC;
      for (int k = 0; k < 16; ++k) enc->key_id[k] = static_cast<uint8_t>(0xA0 + k);
      enc->iv_size = 8;
      for (int k = 0; k < 8; ++k) enc->iv[k] = static_cast<uint8_t>(i * 7 + k);
      // Every other sample in two parts, the first left clear.
      if (i % 2 && packet.bytes.size() > 4) enc->subsamples = {{3, static_cast<uint32_t>(packet.bytes.size() - 3)}};
      packet.encryption = std::move(enc);
    };
    auto bytes = mux(formats, OM_CONTAINER_MP4, *source, setup, name);
    const auto out = demux(formats, OM_CONTAINER_MP4, std::move(bytes), name);
    if (!out) continue;
    expectEqual(name + ": packet count", static_cast<int64_t>(out->packets.size()), static_cast<int64_t>(source->packets.size()));
    for (size_t i = 0; i < out->packets.size(); ++i) {
      const auto& enc = out->packets[i].encryption;
      if (!enc || enc->scheme != OM_ENCRYPTION_CENC || enc->iv_size != 8 || enc->key_id[15] != 0xAF) {
        fail(name + ": packet " + std::to_string(i) + " lost its encryption record");
        break;
      }
      if (enc->iv[0] != static_cast<uint8_t>(i * 7) || enc->iv[7] != static_cast<uint8_t>(i * 7 + 7)) {
        fail(name + ": packet " + std::to_string(i) + " has another IV");
        break;
      }
      const size_t parts = i % 2 && out->packets[i].bytes.size() > 4 ? 1 : 0;
      if (enc->subsamples.size() != parts || (parts && enc->subsamples[0].clear_bytes != 3)) {
        fail(name + ": packet " + std::to_string(i) + " has another subsample map");
        break;
      }
    }
  }
}

void matroskaChapters(const FormatRegistry& formats, const std::string& dir) {
  const auto source = demux(formats, OM_CONTAINER_OGG, readFile(dir + "/loudness_tags.opus"), "mkv source");
  if (!source) return;
  MuxSetup setup;
  setup.chapters = CHAPTERS;
  auto bytes = mux(formats, OM_CONTAINER_MKV, *source, setup, "mkv chapters");
  const auto out = demux(formats, OM_CONTAINER_MKV, std::move(bytes), "mkv chapters");
  if (out) expectChapters(out->demuxer->chapters(), CHAPTERS, "mkv chapters");
}

} // namespace

// One track of made-up packets through a muxer, read back.
auto muxPackets(const FormatRegistry& formats, OMContainerId container, const Dictionary& options, const Track& track,
                const std::vector<std::vector<uint8_t>>& payloads, int64_t duration, const std::string& name,
                bool readable = false) -> std::optional<Media> {
  std::vector<uint8_t> out;
  auto muxer = formats.createEncoder(container);
  if (!muxer || muxer->setOptions(options) != OM_SUCCESS ||
      muxer->open(std::make_unique<MemoryOutput>(out, true, readable)) != OM_SUCCESS) {
    fail(name + ": does not open for writing");
    return std::nullopt;
  }
  const int32_t index = muxer->addTrack(track);
  if (index < 0) {
    fail(name + ": track refused");
    return std::nullopt;
  }
  int64_t at = 0;
  for (const auto& bytes : payloads) {
    Packet packet;
    packet.allocate(bytes.size());
    std::memcpy(packet.bytes.data(), bytes.data(), bytes.size());
    packet.stream_index = index;
    packet.pts = packet.dts = at;
    packet.duration = duration;
    packet.is_keyframe = true;
    at += duration;
    if (muxer->writePacket(packet) != OM_SUCCESS) {
      fail(name + ": packet refused");
      return std::nullopt;
    }
  }
  if (muxer->finalize() != OM_SUCCESS) {
    fail(name + ": finalize failed");
    return std::nullopt;
  }
  return demux(formats, container, std::move(out), name);
}

// Packed 24-bit PCM, either byte order: QuickTime `in24` (with `enda` for little-endian) and ISO
// `ipcm`, read back as the same codec and the same bytes.
void pcm24(const FormatRegistry& formats) {
  std::vector<std::vector<uint8_t>> payloads;
  for (int p = 0; p < 4; ++p) {
    std::vector<uint8_t> bytes(256 * 2 * 3);
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<uint8_t>(i * 37 + p * 11);
    payloads.push_back(std::move(bytes));
  }
  for (const OMCodecId codec : {OM_CODEC_PCM_S24LE, OM_CODEC_PCM_S24BE}) {
    for (const std::string_view brand : {"", "mp4"}) {
      const std::string name = std::string("pcm24 ") + (codec == OM_CODEC_PCM_S24LE ? "le" : "be") + (brand.empty() ? " mov" : " iso");
      Track track;
      track.format.type = OM_MEDIA_AUDIO;
      track.format.codec_id = codec;
      track.format.audio = {.sample_rate = 48000, .channels = 2, .bit_depth = 24};
      track.time_base = {1, 48000};
      Dictionary options;
      if (!brand.empty()) options.setString(muxer_option::MP4_BRAND, brand);
      const auto media = muxPackets(formats, OM_CONTAINER_MP4, options, track, payloads, 256, name);
      if (!media) continue;
      const Track& read = media->demuxer->tracks().at(0);
      if (read.format.codec_id != codec) fail(name + ": read back as another codec");
      expectEqual(name + ": bit depth", read.format.audio.bit_depth, 24);
      std::vector<uint8_t> want, got;
      for (const auto& bytes : payloads) want.insert(want.end(), bytes.begin(), bytes.end());
      for (const Packet& packet : media->packets) got.insert(got.end(), packet.bytes.begin(), packet.bytes.end());
      if (want != got) fail(name + ": samples changed");
      // The file counts every PCM frame as a sample; they are read in runs, not a packet each.
      if (media->packets.size() > payloads.size()) fail(name + ": read as " + std::to_string(media->packets.size()) + " packets");
      int64_t at = 0;
      for (const Packet& packet : media->packets) {
        expectEqual(name + ": packet time", packet.pts, at);
        expectEqual(name + ": packet duration", packet.duration, static_cast<int64_t>(packet.bytes.size() / 6));
        at += packet.duration;
      }
      expectEqual(name + ": length", at, 4 * 256);
    }
  }
}

// ProRes Proxy is a profile of its own (`apco`), not "not stated" (`apcn`).
void proresProfiles(const FormatRegistry& formats) {
  for (const OMProfile profile : {OM_PROFILE_PRORES_PROXY, OM_PROFILE_PRORES_LT, OM_PROFILE_PRORES_XQ}) {
    const std::string name = "prores profile " + std::to_string(profile);
    Track track;
    track.format.type = OM_MEDIA_VIDEO;
    track.format.codec_id = OM_CODEC_PRORES;
    track.format.profile = profile;
    track.format.video.width = 1920;
    track.format.video.height = 1080;
    track.format.video.framerate = {24, 1};
    track.time_base = {1, 24};
    const auto media = muxPackets(formats, OM_CONTAINER_MOV, {}, track, {std::vector<uint8_t>(64, 0x5A)}, 1, name);
    if (!media) continue;
    expectEqual(name + ": read back", media->demuxer->tracks().at(0).format.profile, profile);
  }
}

// DNxHD / DNxHR: AVdh for the DNxHR profiles and AVdn otherwise, and the profile read back from
// the compression ID in the frame header, so a track that came without one gains it.
void vc3Profiles(const FormatRegistry& formats) {
  struct Case {
    OMProfile written;
    uint32_t cid;
    OMProfile read;
    std::string_view fourcc;
  };
  for (const Case& c : {Case {OM_PROFILE_DNXHR_LB, 1274, OM_PROFILE_DNXHR_LB, "AVdh"},
                        Case {OM_PROFILE_DNXHR_HQX, 1271, OM_PROFILE_DNXHR_HQX, "AVdh"},
                        Case {OM_PROFILE_DNXHR_444, 1270, OM_PROFILE_DNXHR_444, "AVdh"},
                        Case {OM_PROFILE_NONE, 1272, OM_PROFILE_DNXHR_HQ, "AVdn"},
                        Case {OM_PROFILE_DNXHD, 1237, OM_PROFILE_DNXHD, "AVdn"}}) {
    const std::string name = "vc3 cid " + std::to_string(c.cid);
    std::vector<uint8_t> frame(256, 0x5A);
    const uint8_t prefix[] = {0x00, 0x00, 0x02, 0x80, 0x03};
    std::memcpy(frame.data(), prefix, sizeof(prefix));
    frame[0x28] = static_cast<uint8_t>(c.cid >> 24);
    frame[0x29] = static_cast<uint8_t>(c.cid >> 16);
    frame[0x2A] = static_cast<uint8_t>(c.cid >> 8);
    frame[0x2B] = static_cast<uint8_t>(c.cid);
    Track track;
    track.format.type = OM_MEDIA_VIDEO;
    track.format.codec_id = OM_CODEC_VC3;
    track.format.profile = c.written;
    track.format.video.width = 1920;
    track.format.video.height = 1080;
    track.format.video.framerate = {24, 1};
    track.time_base = {1, 24};
    const auto media = muxPackets(formats, OM_CONTAINER_MOV, {}, track, {frame, frame}, 1, name);
    if (!media) continue;
    const MediaFormat& format = media->demuxer->tracks().at(0).format;
    expectEqual(name + ": codec", format.codec_id, OM_CODEC_VC3);
    expectEqual(name + ": profile", format.profile, c.read);
    if (std::ranges::search(media->bytes, c.fourcc).empty()) fail(name + ": no " + std::string(c.fourcc) + " entry");
    if (media->packets.size() != 2 || !std::ranges::equal(media->packets[0].bytes, frame)) fail(name + ": packets changed");
  }
}

// faststart and a global sidx on an output that can be read back: the media goes out at once and
// moves up behind the boxes ahead of it, which must give the very file staging it gives.
void inPlaceMatchesStaged(const FormatRegistry& formats, const std::string& dir) {
  const auto aac = demux(formats, OM_CONTAINER_MP4, readFile(dir + "/loudness_tags.m4a"), "in-place source");
  if (!aac) return;
  struct Variant {
    const char* name;
    bool fragmented;
    int64_t moov_padding;
  };
  for (const Variant v : {Variant {"faststart", false, 0}, Variant {"faststart+padding", false, 4096},
                          Variant {"fragmented+sidx", true, 0}}) {
    const std::string name = std::string("in place ") + v.name;
    MuxSetup setup;
    setup.metadata = aac->demuxer->metadata();
    setup.chapters = CHAPTERS;
    if (v.fragmented) {
      setup.options.setBool(muxer_option::FRAGMENTED, true);
      setup.options.setString(muxer_option::MP4_SEGMENT_INDEX, std::string_view("global"));
    } else {
      setup.options.setBool(muxer_option::MP4_FASTSTART, true);
    }
    if (v.moov_padding) setup.options.setInt64(muxer_option::MP4_MOOV_PADDING, v.moov_padding);
    const auto staged = mux(formats, OM_CONTAINER_MP4, *aac, setup, name + " staged");
    setup.readable = true;
    memory_reads = 0;
    auto moved = mux(formats, OM_CONTAINER_MP4, *aac, setup, name);
    if (staged.empty() || moved.empty()) continue;
    if (memory_reads == 0) fail(name + ": nothing was moved in place");
    if (moved != staged) fail(name + ": differs from the staged file");
    const auto out = demux(formats, OM_CONTAINER_MP4, std::move(moved), name);
    if (out) expectSamePackets(*aac, *out, name);
  }

  // More media than one block of the move, so it goes block by block from the end.
  Track track;
  track.format.type = OM_MEDIA_VIDEO;
  track.format.codec_id = OM_CODEC_PRORES;
  track.format.video.width = 1920;
  track.format.video.height = 1080;
  track.format.video.framerate = {24, 1};
  track.time_base = {1, 24};
  std::vector<std::vector<uint8_t>> payloads;
  for (int p = 0; p < 5; ++p) {
    std::vector<uint8_t> bytes(3'000'000 + p * 1'111);
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<uint8_t>(i * 131 + p * 7 + (i >> 16));
    payloads.push_back(std::move(bytes));
  }
  Dictionary options;
  options.setBool(muxer_option::MP4_FASTSTART, true);
  options.setInt64(muxer_option::MP4_STAGING_MEMORY_LIMIT, 1 << 20); // the staged one goes to a file
  const auto staged = muxPackets(formats, OM_CONTAINER_MOV, options, track, payloads, 1, "in place big staged");
  memory_reads = 0;
  const auto moved = muxPackets(formats, OM_CONTAINER_MOV, options, track, payloads, 1, "in place big", true);
  if (!staged || !moved) return;
  // Everything once over, the media and the headers it came behind.
  if (memory_reads < 15'000'000) fail("in place big: read back " + std::to_string(memory_reads) + " bytes");
  if (moved->bytes != staged->bytes) fail("in place big: differs from the staged file");
  if (!(boxAt(moved->bytes, "moov") < boxAt(moved->bytes, "mdat"))) fail("in place big: moov does not come first");
  expectEqual("in place big: packets", static_cast<int64_t>(moved->packets.size()), static_cast<int64_t>(payloads.size()));
  for (size_t i = 0; i < moved->packets.size() && i < payloads.size(); ++i) {
    if (!std::ranges::equal(moved->packets[i].bytes, payloads[i])) fail("in place big: packet " + std::to_string(i) + " changed");
  }
}

auto main(int argc, char** argv) -> int {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s <tests/data>\n", argv[0]);
    return 1;
  }
  const std::string dir = argv[1];
  FormatRegistry formats;
  registerBuiltInFormats(&formats);

  aacGapless(formats, dir);
  hevcWithoutDecodeTimes(formats, dir);
  opusFromOgg(formats, dir);
  commonEncryption(formats, dir);
  matroskaChapters(formats, dir);
  pcm24(formats);
  proresProfiles(formats);
  vc3Profiles(formats);
  inPlaceMatchesStaged(formats, dir);

  if (failures) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("PASS\n");
  return 0;
}
