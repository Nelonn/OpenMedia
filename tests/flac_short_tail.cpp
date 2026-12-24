// A raw FLAC file's last frame is usually shorter than the rest, and can be only a few dozen
// bytes. The demuxer must still hand it over -- and, from a file cut off inside it, what is left
// of it -- rather than drop it for failing a lookahead that reaches past the end of the file.
//
// The clip, two seconds of a 440 Hz sine, 87 frames of which the last starts at sample 88064 and
// holds 136 samples in 110 bytes:
//
//   ffmpeg -f lavfi -i sine=frequency=440:sample_rate=44100:duration=2 -c:a flac short_tail.flac
//
// Exit codes: 0 pass, 1 fail.

#include <openmedia/codec_api.hpp>
#include <openmedia/codec_registry.hpp>
#include <openmedia/format_api.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace openmedia;

namespace {

constexpr int64_t FRAMES = 87;
constexpr int64_t SAMPLES = 88200;
constexpr int64_t LAST_PTS = 88064;
constexpr int64_t LAST_SAMPLES = 136;
constexpr size_t LAST_BYTES = 110;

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

struct Demuxed {
  std::vector<Track> tracks;
  std::vector<Packet> packets;
};

auto demux(const FormatRegistry& formats, const std::vector<uint8_t>& bytes, const std::string& name) -> Demuxed {
  Demuxed out;
  auto demuxer = formats.createDecoder(OM_CONTAINER_FLAC);
  if (!demuxer || demuxer->open(InputStream::createMemoryStream(bytes)) != OM_SUCCESS) {
    fail(name + ": does not open");
    return out;
  }
  out.tracks = demuxer->tracks();
  for (;;) {
    auto result = demuxer->readPacket();
    if (result.isErr()) break;
    out.packets.push_back(std::move(result).unwrap());
  }
  return out;
}

// Every frame, back to back, the last one starting where the clip's does and running to the end of `bytes`.
void expectAllFrames(const Demuxed& got, const std::string& name, size_t file_size, size_t last_bytes) {
  expectEqual(name + ": packet count", static_cast<int64_t>(got.packets.size()), FRAMES);
  if (got.packets.empty()) return;
  int64_t next = 0;
  for (const Packet& p : got.packets) {
    if (p.pts != next) {
      fail(name + ": packet at " + std::to_string(p.pts) + " where " + std::to_string(next) + " was due");
      break;
    }
    next += p.duration;
  }
  expectEqual(name + ": samples", next, SAMPLES);
  const Packet& last = got.packets.back();
  expectEqual(name + ": last pts", last.pts, LAST_PTS);
  expectEqual(name + ": last duration", last.duration, LAST_SAMPLES);
  expectEqual(name + ": last size", static_cast<int64_t>(last.bytes.size()), static_cast<int64_t>(last_bytes));
  expectEqual(name + ": last packet ends at", last.pos + static_cast<int64_t>(last.bytes.size()),
              static_cast<int64_t>(file_size));
}

// What the built-in FLAC decoder makes of the packets, in samples per channel.
auto decodedSamples(const CodecRegistry& codecs, const Demuxed& got) -> int64_t {
  if (got.tracks.empty()) return -1;
  for (const CodecDescriptor* desc : codecs.getCodecsByCodecId(OM_CODEC_FLAC)) {
    if (!desc->isDecoding() || std::string_view(desc->name).starts_with("ffmpeg")) continue;
    auto decoder = desc->decoder_factory();
    if (!decoder) continue;
    DecoderOptions options;
    options.format = got.tracks[0].format;
    options.time_base = got.tracks[0].time_base;
    options.extradata = got.tracks[0].extradata;
    if (decoder->configure(options) != OM_SUCCESS) continue;
    int64_t samples = 0;
    const auto drain = [&] {
      for (;;) {
        auto result = decoder->receiveFrame();
        if (result.isErr()) return;
        auto received = std::move(result).unwrap();
        if (received.status != ReceivedFrame::Status::Frame) return;
        if (const auto* audio = std::get_if<AudioSamples>(&received.frame.data)) samples += audio->nb_samples;
      }
    };
    for (const Packet& packet : got.packets) {
      while (decoder->sendPacket(packet) == OM_CODEC_NEED_MORE_DATA) drain();
      drain();
    }
    decoder->sendEndOfStream();
    drain();
    return samples;
  }
  fail("no FLAC decoder");
  return -1;
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s tests/data\n", argv[0]);
    return 1;
  }
  CodecRegistry codecs;
  FormatRegistry formats;
  registerBuiltInCodecs(&codecs);
  registerBuiltInFormats(&formats);

  const std::vector<uint8_t> whole = readFile(std::string(argv[1]) + "/short_tail.flac");
  if (whole.size() < 1000) {
    fail("short_tail.flac is missing");
    return 1;
  }

  // The whole file: the short last frame comes through, and decodes to the samples it holds.
  const Demuxed complete = demux(formats, whole, "whole");
  expectAllFrames(complete, "whole", whole.size(), LAST_BYTES);
  expectEqual("whole: decoded samples", decodedSamples(codecs, complete), SAMPLES);

  // Cut off 40 bytes into the last frame's subframes: what is left of it is still a packet.
  const size_t cut = 40;
  const std::vector<uint8_t> truncated(whole.begin(), whole.end() - static_cast<ptrdiff_t>(cut));
  expectAllFrames(demux(formats, truncated, "truncated"), "truncated", truncated.size(), LAST_BYTES - cut);

  if (failures == 0) std::printf("flac_short_tail: all checks passed\n");
  return failures == 0 ? 0 : 1;
}
