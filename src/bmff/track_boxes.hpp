#pragma once

// Parsers of the boxes describing a movie or a track: headers, edit lists, codec configuration.
// Each takes the box body, version and flags included.

#include <bmff/track.hpp>

namespace openmedia::bmff {

// MovieHeaderBox: creation and modification times, then the timescale. The
// times count seconds from 1904-01-01 UTC rather than the Unix epoch.
void parseMvhd(std::span<const uint8_t> body, uint32_t& out_movie_timescale,
               Dictionary& metadata);

void parseTkhd(std::span<const uint8_t> body, BMFFTrack& track);
void parseMdhd(std::span<const uint8_t> body, BMFFTrack& track);
void parseHdlr(std::span<const uint8_t> body, BMFFTrack& track);
void parseElst(std::span<const uint8_t> body, BMFFTrack& track);

// Subtracted from every decode timestamp, in the track's timescale. Folds a leading empty
// edit and the first playable edit into one number, as FFmpeg does. Empty-edit durations
// are in the movie timescale, so they are rescaled first.
auto getEditListStartDts(const BMFFTrack& track, uint32_t movie_timescale) -> int64_t;

void applyEditList(BMFFTrack& track, uint32_t movie_timescale);
void parseColr(std::span<const uint8_t> body, BMFFTrack& track);

// Absent leaves {0,0}, which also means square pixels.
void parsePasp(std::span<const uint8_t> body, BMFFTrack& track);

// FieldHandlingBox: fields(8), detail(8). `detail` only means anything for
// interlaced content, where it says which field leads in coding and in display.
void parseFiel(std::span<const uint8_t> body, BMFFTrack& track);

// Centre-relative in the box, but cropping wants edges. Runs after width and height are
// known: the entry's fixed fields are read before its children.
void parseClap(std::span<const uint8_t> body, BMFFTrack& track);

void parseMdcv(std::span<const uint8_t> body, BMFFTrack& track);
void parseClli(std::span<const uint8_t> body, BMFFTrack& track);
void parseBtrt(std::span<const uint8_t> body, BMFFTrack& track);

auto parseAvcc(std::span<const uint8_t> body,
               BMFFTrack& track) -> bool;

auto parseHvcc(std::span<const uint8_t> body,
               BMFFTrack& track) -> bool;

auto parseDolbyVisionConfiguration(std::span<const uint8_t> body,
                                   BMFFTrack& track) -> bool;

auto parseVvcc(std::span<const uint8_t> body,
               BMFFTrack& track) -> bool;

// Luma depth has nowhere to live in MediaFormat's video arm, so it is left out rather than
// written into the audio arm of the same union.
void parseEvcc(std::span<const uint8_t> body, BMFFTrack& track);

// Extradata keeps everything from `profile` on, which is what VP9 consumers expect.
void parseVpcc(std::span<const uint8_t> body, BMFFTrack& track);

void parseAv1c(std::span<const uint8_t> body, BMFFTrack& track);

// InputSampleRate only records what the encoder was fed; Opus always decodes at 48 kHz.
// dOps is the big-endian twin of Ogg's OpusHead (RFC 7845 5.1). Everything in OpenMedia that
// takes Opus extradata (the decoder, the Matroska muxer's CodecPrivate) wants the OpusHead, so
// the box is rewritten into one here; the BMFF muxer turns it back into dOps.
void parseDops(std::span<const uint8_t> body, BMFFTrack& track);

// AudioSampleEntry habitually claims two channels even for 5.1, so only this box is
// trustworthy for the count.
void parseDac3(std::span<const uint8_t> body, BMFFTrack& track);

// The first substream is the main programme; the rest are alternatives.
void parseDec3(std::span<const uint8_t> body, BMFFTrack& track);

// Dolby TrueHD in ISOBMFF: format_info(32) peak_data_rate(15) reserved. The `mlpa` entry
// writes its rate as a plain 32-bit integer rather than 16.16, so this box is what holds it.
void parseDmlp(std::span<const uint8_t> body, BMFFTrack& track);

// The ChannelLayout mask needs the extension substream's asset tables to decode, so the
// sample entry's channel count stands.
void parseDdts(std::span<const uint8_t> body, BMFFTrack& track);

void parseDfla(std::span<const uint8_t> body, BMFFTrack& track);

// mp4v carries MPEG-4 Visual configuration here, so its payload is opaque extradata.
void parseEsds(std::span<const uint8_t> body, BMFFTrack& track, bool is_audio);

void parseAlacSpecific(std::span<const uint8_t> body, BMFFTrack& track);

} // namespace openmedia::bmff
