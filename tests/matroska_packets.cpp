// What the demuxers hand out besides plain packets: the frames of a Matroska track that mkvmerge
// deflated or took the common first bytes of, an attached font, and only the tracks picked with
// selectTracks(). The Matroska file is written here, element by element.
//
// Usage: matroska_packets <tests/data>
// Exit codes: 0 pass, 1 fail.

#include <openmedia/format_api.hpp>
#include <openmedia/format_registry.hpp>
#include <openmedia/io.hpp>
#include <openmedia/metadata_keys.hpp>

#include <array>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace openmedia;
using Bytes = std::vector<uint8_t>;

namespace {

int failures = 0;

void check(bool passed, const char* what) {
  if (passed) return;
  std::fprintf(stderr, "FAIL: %s\n", what);
  ++failures;
}

auto operator+(Bytes a, const Bytes& b) -> Bytes {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

auto bytesOf(std::string_view text) -> Bytes { return {text.begin(), text.end()}; }

auto element(uint32_t id, const Bytes& payload) -> Bytes {
  Bytes out;
  for (int shift = 24; shift >= 0; shift -= 8) {
    if (id >> shift) out.push_back(static_cast<uint8_t>(id >> shift));
  }
  out.push_back(0x08); // a size of five bytes
  for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>(payload.size() >> shift));
  return out + payload;
}

auto number(uint32_t id, uint8_t value) -> Bytes { return element(id, {value}); }

// A zlib stream of one stored block, which needs no compressor.
auto deflated(std::string_view text) -> Bytes {
  uint32_t a = 1;
  uint32_t b = 0;
  for (const char c : text) {
    a = (a + static_cast<uint8_t>(c)) % 65521;
    b = (b + a) % 65521;
  }
  const auto n = static_cast<uint16_t>(text.size());
  Bytes out {0x78, 0x01, 0x01, static_cast<uint8_t>(n), static_cast<uint8_t>(n >> 8), static_cast<uint8_t>(~n),
             static_cast<uint8_t>(static_cast<uint16_t>(~n) >> 8)};
  out = out + bytesOf(text);
  return out + Bytes {static_cast<uint8_t>(b >> 8), static_cast<uint8_t>(b), static_cast<uint8_t>(a >> 8), static_cast<uint8_t>(a)};
}

auto subtitleTrack(uint8_t number_of, const Bytes& compression) -> Bytes {
  Bytes track = number(0xD7, number_of) + number(0x73C5, number_of) + number(0x83, 0x11) + element(0x86, bytesOf("S_TEXT/UTF8"));
  if (!compression.empty()) {
    const Bytes encoding = number(0x5031, 0) + number(0x5032, 1) + number(0x5033, 0) + element(0x5034, compression);
    track = track + element(0x6D80, element(0x6240, encoding));
  }
  return element(0xAE, track);
}

auto pictureTrack(uint8_t number_of) -> Bytes {
  return element(0xAE, number(0xD7, number_of) + number(0x73C5, number_of) + number(0x83, 1) + element(0x86, bytesOf("V_VP8")) +
                           element(0xE0, number(0xB0, 16) + number(0xBA, 16)));
}

auto block(uint8_t track, uint8_t time, const Bytes& frame) -> Bytes {
  return element(0xA0, element(0xA1, Bytes {static_cast<uint8_t>(0x80 | track), 0, time, 0} + frame) + number(0x9B, 5));
}

// A film of one AV1 track, 10-bit 4:2:0 at level 5.1 by its av1C.
auto av1File() -> Bytes {
  const Bytes header = element(0x1A45DFA3, number(0x4286, 1) + number(0x42F7, 1) + number(0x42F2, 4) + number(0x42F3, 8) +
                                               element(0x4282, bytesOf("matroska")) + number(0x4287, 4) + number(0x4285, 2));
  const Bytes info = element(0x1549A966, element(0x2AD7B1, {0x0F, 0x42, 0x40}) + element(0x4D80, bytesOf("t")) + element(0x5741, bytesOf("t")));
  const Bytes track = element(0xAE, number(0xD7, 1) + number(0x73C5, 1) + number(0x83, 1) + element(0x86, bytesOf("V_AV1")) +
                                        element(0x63A2, {0x81, 13, 0x4C, 0}) + element(0xE0, number(0xB0, 16) + number(0xBA, 16)));
  return header + element(0x18538067, info + element(0x1654AE6B, track) + element(0x1F43B675, number(0xE7, 0) + block(1, 0, {0})));
}

void checkCoded(Demuxer& demuxer, uint32_t depth, OMChromaFormat chroma, int32_t level, const char* what) {
  for (const Track& track : demuxer.tracks()) {
    if (track.format.type != OM_MEDIA_VIDEO) continue;
    const auto& video = track.format.video;
    const bool right = video.bit_depth == depth && video.chroma_format == chroma && track.format.level == level;
    if (!right) std::fprintf(stderr, "depth %u chroma %d level %d\n", video.bit_depth, video.chroma_format, track.format.level);
    check(right, what);
    return;
  }
  check(false, what);
}

const std::string LONG_LINE(9000, 'x');

auto matroskaFile() -> Bytes {
  const Bytes header = element(0x1A45DFA3, number(0x4286, 1) + number(0x42F7, 1) + number(0x42F2, 4) + number(0x42F3, 8) +
                                               element(0x4282, bytesOf("matroska")) + number(0x4287, 4) + number(0x4285, 2));
  const Bytes info = element(0x1549A966, element(0x2AD7B1, {0x0F, 0x42, 0x40}) + element(0x4D80, bytesOf("t")) + element(0x5741, bytesOf("t")));
  const Bytes tracks = element(0x1654AE6B, subtitleTrack(1, {}) + subtitleTrack(2, number(0x4254, 0)) +
                                               subtitleTrack(3, number(0x4254, 3) + element(0x4255, bytesOf("Hel"))) + pictureTrack(4));
  const Bytes font = element(0x1941A469, element(0x61A7, element(0x466E, bytesOf("Sign.ttf")) + element(0x4660, bytesOf("font/ttf")) +
                                                             element(0x465C, bytesOf("glyphs")) + number(0x46AE, 9)));
  const Bytes cluster = element(0x1F43B675, number(0xE7, 0) + block(1, 1, bytesOf("plain")) + block(2, 2, deflated("packed")) +
                                                block(3, 3, bytesOf("lo")) + block(2, 4, deflated(LONG_LINE)) +
                                                block(1, 5, bytesOf("again")));
  return header + element(0x18538067, info + tracks + font + cluster);
}

// Two subtitle tracks, the first with three frames laced into one block.
auto lacedFile() -> Bytes {
  const Bytes header = element(0x1A45DFA3, number(0x4286, 1) + number(0x42F7, 1) + number(0x42F2, 4) + number(0x42F3, 8) +
                                               element(0x4282, bytesOf("matroska")) + number(0x4287, 4) + number(0x4285, 2));
  const Bytes info = element(0x1549A966, element(0x2AD7B1, {0x0F, 0x42, 0x40}) + element(0x4D80, bytesOf("t")) + element(0x5741, bytesOf("t")));
  // Xiph lacing: the number of frames less one, then the sizes of all but the last.
  const Bytes laced = element(0xA0, element(0xA1, Bytes {0x81, 0, 1, 0x02, 2, 2, 2} + bytesOf("aabbcc")));
  return header + element(0x18538067, info + element(0x1654AE6B, subtitleTrack(1, {}) + subtitleTrack(2, {})) +
                                          element(0x1F43B675, number(0xE7, 0) + laced + block(2, 2, bytesOf("two"))));
}

// A damaged frame between good ones, in a block of its own and as the last one of a laced block.
auto damagedFile() -> Bytes {
  const Bytes header = element(0x1A45DFA3, number(0x4286, 1) + number(0x42F7, 1) + number(0x42F2, 4) + number(0x42F3, 8) +
                                               element(0x4282, bytesOf("matroska")) + number(0x4287, 4) + number(0x4285, 2));
  const Bytes info = element(0x1549A966, element(0x2AD7B1, {0x0F, 0x42, 0x40}) + element(0x4D80, bytesOf("t")) + element(0x5741, bytesOf("t")));
  const Bytes two = deflated("two");
  const Bytes laced = element(0xA0, element(0xA1, Bytes {0x81, 0, 3, 0x02, 1, static_cast<uint8_t>(two.size())} + two + bytesOf("junk")));
  return header + element(0x18538067, info + element(0x1654AE6B, subtitleTrack(1, number(0x4254, 0))) +
                                          element(0x1F43B675, number(0xE7, 0) + block(1, 1, deflated("one")) + block(1, 2, bytesOf("junk")) +
                                                                  laced + block(1, 4, deflated("three"))));
}

// A cluster that begins in the middle of a group of pictures.
auto midGopFile() -> Bytes {
  const Bytes header = element(0x1A45DFA3, number(0x4286, 1) + number(0x42F7, 1) + number(0x42F2, 4) + number(0x42F3, 8) +
                                               element(0x4282, bytesOf("matroska")) + number(0x4287, 4) + number(0x4285, 2));
  const Bytes info = element(0x1549A966, element(0x2AD7B1, {0x0F, 0x42, 0x40}) + element(0x4D80, bytesOf("t")) + element(0x5741, bytesOf("t")));
  const auto picture = [](uint8_t time, bool key, std::string_view text) {
    return element(0xA3, Bytes {0x82, 0, time, static_cast<uint8_t>(key ? 0x80 : 0)} + bytesOf(text));
  };
  return header + element(0x18538067, info + element(0x1654AE6B, subtitleTrack(1, {}) + pictureTrack(2)) +
                                          element(0x1F43B675, number(0xE7, 0) + picture(1, false, "p1") + picture(2, false, "p2") +
                                                                  block(1, 3, bytesOf("text")) + picture(4, true, "key") + picture(5, false, "p3")));
}

struct Read {
  std::vector<std::string> texts;
  std::vector<int32_t> streams;
};

auto readAll(Demuxer& demuxer) -> Read {
  Read read;
  for (;;) {
    auto result = demuxer.readPacket();
    if (!result) return read;
    const Packet packet = std::move(result).unwrap();
    read.texts.emplace_back(packet.bytes.begin(), packet.bytes.end());
    read.streams.push_back(packet.stream_index);
  }
}

} // namespace

auto main(int argc, char** argv) -> int {
  FormatRegistry formats;
  registerBuiltInFormats(&formats);

  const Bytes file = matroskaFile();
  const auto open = [&]() {
    auto demuxer = formats.createDecoder(OM_CONTAINER_MKV);
    check(demuxer && demuxer->open(InputStream::createMemoryStream(file)) == OM_SUCCESS, "the Matroska file opens");
    return demuxer;
  };

  auto demuxer = open();
  if (failures > 0) return 1;
  const Read all = readAll(*demuxer);
  check(all.texts == std::vector<std::string> {"plain", "packed", "Hello", LONG_LINE, "again"}, "frames come out as they went in");

  check(demuxer->tracks().size() == 5, "four tracks and an attachment");
  if (demuxer->tracks().size() == 5) {
    const Track& font = demuxer->tracks()[4];
    check(font.isAttachment() && font.extradata == bytesOf("glyphs"), "the attachment's bytes");
    check(font.metadata.getString(FILENAME) == "Sign.ttf", "the attachment's name");
  }

  auto coded = formats.createDecoder(OM_CONTAINER_MKV);
  check(coded->open(InputStream::createMemoryStream(av1File())) == OM_SUCCESS, "the AV1 file opens");
  checkCoded(*coded, 10, OM_CHROMA_420, 13, "depth, chroma and level out of an av1C");
  if (argc > 1) {
    const std::string data = argv[1];
    coded = formats.createDecoder(OM_CONTAINER_MKV);
    check(coded->open(InputStream::createFileStream(data + "/h265_320x184_scroll.mkv")) == OM_SUCCESS, "the H.265 file opens");
    checkCoded(*coded, 8, OM_CHROMA_420, 60, "depth, chroma and level out of an hvcC");
    coded = formats.createDecoder(OM_CONTAINER_MP4);
    check(coded->open(InputStream::createFileStream(data + "/h264_bframes_aac_tx3g.mp4")) == OM_SUCCESS, "the H.264 file opens");
    checkCoded(*coded, 8, OM_CHROMA_420, 10, "depth, chroma and level out of an avcC");
  }

  demuxer = open();
  const std::array<int32_t, 1> second {1};
  check(demuxer->selectTracks(second) == OM_SUCCESS, "Matroska picks tracks");
  check(readAll(*demuxer).texts == std::vector<std::string> {"packed", LONG_LINE}, "only the picked track's frames");
  // A seek goes by the pictures, whose keyframe is not waited for when they are not read.
  check(demuxer->seek(-1, 0) == OM_SUCCESS, "Matroska seeks with tracks picked");
  check(readAll(*demuxer).texts == std::vector<std::string> {"packed", LONG_LINE}, "the picked track's frames after a seek");

  // Tracks picked with a laced block half read.
  for (const int32_t picked : {0, 1}) {
    demuxer = formats.createDecoder(OM_CONTAINER_MKV);
    check(demuxer->open(InputStream::createMemoryStream(lacedFile())) == OM_SUCCESS, "the laced file opens");
    check(!demuxer->readPacket().isErr(), "the first laced frame");
    const std::array<int32_t, 1> only {picked};
    check(demuxer->selectTracks(only) == OM_SUCCESS, "Matroska picks tracks inside a laced block");
    const std::vector<std::string> expected = picked == 0 ? std::vector<std::string> {"bb", "cc"} : std::vector<std::string> {"two"};
    check(readAll(*demuxer).texts == expected, "the rest of a laced block only when its track is picked");
  }

  demuxer = formats.createDecoder(OM_CONTAINER_MKV);
  check(demuxer->open(InputStream::createMemoryStream(damagedFile())) == OM_SUCCESS, "the damaged file opens");
  check(readAll(*demuxer).texts == std::vector<std::string> {"one", "two", "three"}, "a frame that does not inflate is stepped over");

  // The pictures picked only after the seek still begin at a keyframe.
  demuxer = formats.createDecoder(OM_CONTAINER_MKV);
  check(demuxer->open(InputStream::createMemoryStream(midGopFile())) == OM_SUCCESS, "the file cut mid-GOP opens");
  const std::array<int32_t, 1> text_only {0};
  check(demuxer->selectTracks(text_only) == OM_SUCCESS && demuxer->seek(-1, 0) == OM_SUCCESS &&
            demuxer->selectTracks({}) == OM_SUCCESS,
        "every track picked again after a seek");
  check(readAll(*demuxer).texts == std::vector<std::string> {"text", "key", "p3"}, "pictures begin at a keyframe after a seek");

  if (argc > 1) {
    std::ifstream stream(std::string(argv[1]) + "/h264_bframes_aac_tx3g.mp4", std::ios::binary);
    const Bytes mp4 {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    auto movie = formats.createDecoder(OM_CONTAINER_MP4);
    check(movie && movie->open(InputStream::createMemoryStream(mp4)) == OM_SUCCESS, "the MP4 file opens");
    int32_t text = -1;
    for (const Track& track : movie->tracks()) {
      if (track.isSubtitle()) text = track.index;
    }
    const std::array<int32_t, 1> picked {text};
    check(text >= 0 && movie->selectTracks(picked) == OM_SUCCESS, "MP4 picks tracks");
    const Read read = readAll(*movie);
    bool only = !read.streams.empty();
    for (const int32_t index : read.streams) only = only && index == text;
    check(only, "only the text of the MP4 file");
    check(movie->selectTracks({}) == OM_SUCCESS && movie->seek(-1, 0) == OM_SUCCESS, "MP4 goes back to every track");
    check(readAll(*movie).streams.size() > read.streams.size(), "every track of the MP4 file again");
  }

  if (failures == 0) std::printf("PASS\n");
  return failures == 0 ? 0 : 1;
}
