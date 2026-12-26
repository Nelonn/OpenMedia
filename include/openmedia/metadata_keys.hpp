#pragma once

#include <openmedia/dictionary.hpp>

namespace openmedia {

// string - Title of the work
constexpr Key TITLE = "title";
// string - Performing artist
constexpr Key ARTIST = "artist";
// string - Artist the album as a whole is credited to
constexpr Key ALBUM_ARTIST = "album_artist";
// string - Album or collection this belongs to
constexpr Key ALBUM = "album";
// string - Release date, as written in the file; often just a year
constexpr Key DATE = "date";
// string - Genre name
constexpr Key GENRE = "genre";
// string - Free-form comment
constexpr Key COMMENT = "comment";
// string - Composer
constexpr Key COMPOSER = "composer";
// string - Software that produced the file
constexpr Key ENCODER = "encoder";
// string - Copyright notice
constexpr Key COPYRIGHT = "copyright";
// string - Lyrics
constexpr Key LYRICS = "lyrics";
// string - Longer description or synopsis
constexpr Key DESCRIPTION = "description";
// string - Work or grouping the piece belongs to
constexpr Key GROUPING = "grouping";
// string - Publisher or label
constexpr Key PUBLISHER = "publisher";
// string - ISO 639-2/T language code of a track
constexpr Key LANGUAGE = "language";
// string - When the file itself was written, as an ISO 8601 UTC timestamp.
// Distinct from DATE, which is when the content was released.
constexpr Key CREATION_TIME = "creation_time";

// int32 - Position of this track within its album
constexpr Key TRACK_NUMBER = "track";
// int32 - How many tracks the album has, when stated
constexpr Key TRACK_TOTAL = "track_total";
// int32 - Position of this disc within a set
constexpr Key DISC_NUMBER = "disc";
// int32 - How many discs the set has, when stated
constexpr Key DISC_TOTAL = "disc_total";
// int32 - Tempo in beats per minute
constexpr Key BPM = "bpm";
// bool - Part of a compilation rather than a single artist's album
constexpr Key COMPILATION = "compilation";

// Sort keys, for collation that differs from the displayed text
constexpr Key SORT_TITLE = "sort_title";
constexpr Key SORT_ARTIST = "sort_artist";
constexpr Key SORT_ALBUM = "sort_album";
constexpr Key SORT_ALBUM_ARTIST = "sort_album_artist";

// Loudness, as the file's tags state it. Strings, as written, since taggers do not agree on the
// form: ReplayGain gains in dB ("-6.48 dB") and peaks as a fraction of full scale ("0.988547");
// R128 gains as Opus files carry them, Q7.8 dB relative to -23 LUFS ("-1234"), on top of the
// output gain in the Opus header, which the decoder applies itself
constexpr Key REPLAYGAIN_TRACK_GAIN = "replaygain_track_gain";
constexpr Key REPLAYGAIN_TRACK_PEAK = "replaygain_track_peak";
constexpr Key REPLAYGAIN_ALBUM_GAIN = "replaygain_album_gain";
constexpr Key REPLAYGAIN_ALBUM_PEAK = "replaygain_album_peak";
constexpr Key R128_TRACK_GAIN = "r128_track_gain";
constexpr Key R128_ALBUM_GAIN = "r128_album_gain";
// string - iTunes gapless information, as written: " 00000000 00000840 0000037C 0000000000A5A6C4 ..."
// -- a reserved word, then the priming, the padding and the frames between, in hexadecimal
constexpr Key ITUNSMPB = "itunsmpb";

// Gapless playback, on an audio track, where the container itself says it.
// int32 - Frames the decoder puts out ahead of the sound proper -- an encoder's priming, the
// decoder's own delay, Opus's pre-skip -- at the rate the decoder puts out, which for Opus is
// 48 kHz whatever the track's sample_rate says the input was. The timestamps count them:
// the first packet is stamped start_time, the sound proper begins this many frames later and
// belongs at start_time, so a player moves the track back by them and drops what then falls
// before start_time. Not set where the container's timestamps already put the priming before the
// sound proper -- an MP4 edit list does, stamping it before zero.
constexpr Key ENCODER_DELAY = "encoder_delay";
// int32 - Frames at the end of the decoded sound past the sound proper, at the same rate. The
// track's duration counts them.
constexpr Key ENCODER_PADDING = "encoder_padding";

// int32 - Clockwise rotation a video track is to be displayed with, in degrees: 0, 90, 180 or 270
constexpr Key ROTATION = "rotation";
// string - SMPTE timecode of the first frame, "HH:MM:SS:FF", or "HH:MM:SS;FF" for drop-frame
constexpr Key TIMECODE = "timecode";

// binary - Cover artwork, in whatever format the file stored it
constexpr Key COVER_ART = "cover_art";
// string - Media type of COVER_ART, e.g. "image/jpeg"
constexpr Key COVER_ART_MIME = "cover_art.mime";

// Dolby Vision
// bool - Track carries Dolby Vision metadata or uses a Dolby Vision sample entry
constexpr Key DOLBY_VISION_PRESENT = "dolby_vision.present";
// string - BMFF sample entry fourcc (dvh1/dvhe/dva1/dvav), when present.
constexpr Key DOLBY_VISION_SAMPLE_ENTRY = "dolby_vision.sample_entry";
// int32 - Matroska BlockAddID value for Dolby Vision block additions
constexpr Key DOLBY_VISION_BLOCK_ADD_ID = "dolby_vision.block_add_id";
// binary - Raw dvcC/dvvC Dolby Vision configuration record
constexpr Key DOLBY_VISION_CONFIG = "dolby_vision.config";
// int32 - Dolby Vision configuration version major
constexpr Key DOLBY_VISION_VERSION_MAJOR = "dolby_vision.version_major";
// int32 - Dolby Vision configuration version minor
constexpr Key DOLBY_VISION_VERSION_MINOR = "dolby_vision.version_minor";
// int32 - Dolby Vision profile parsed from dvcC/dvvC
constexpr Key DOLBY_VISION_PROFILE = "dolby_vision.profile";
// int32 - Dolby Vision level parsed from dvcC/dvvC
constexpr Key DOLBY_VISION_LEVEL = "dolby_vision.level";
// bool - Reference Processing Unit metadata is present
constexpr Key DOLBY_VISION_RPU_PRESENT = "dolby_vision.rpu_present";
// bool - Enhancement layer is present
constexpr Key DOLBY_VISION_EL_PRESENT = "dolby_vision.el_present";
// bool - Base layer is present
constexpr Key DOLBY_VISION_BL_PRESENT = "dolby_vision.bl_present";
// int32 - Base-layer signal compatibility id, when present in dvcC/dvvC
constexpr Key DOLBY_VISION_BL_SIGNAL_COMPATIBILITY_ID = "dolby_vision.bl_signal_compatibility_id";

// Images and animations
// binary - Embedded ICC colour profile
constexpr Key ICC_PROFILE = "icc_profile";
// binary - Raw EXIF block, without any container-specific framing
constexpr Key EXIF = "exif";
// binary - XMP packet, as UTF-8 XML
constexpr Key XMP = "xmp";
// int32 - How many times an animation repeats; 0 means forever
constexpr Key ANIMATION_LOOP_COUNT = "animation.loop_count";
// int32 - Canvas colour behind an animation, as 0xAARRGGBB
constexpr Key ANIMATION_BACKGROUND_COLOR = "animation.background_color";

// bool - Track samples are encrypted and need a decryption layer before decode
constexpr Key ENCRYPTED = "encryption.encrypted";
// string - Four-character protection scheme, e.g. "cenc", "cbcs"
constexpr Key ENCRYPTION_SCHEME = "encryption.scheme";
// binary - 16-byte default key id (KID) naming the key the track's samples are
// encrypted with. A stream that rotates keys names the others per packet, in
// Packet::encryption, and only the first one here
constexpr Key ENCRYPTION_KEY_ID = "encryption.key_id";
// binary - Every protection system header in the container, concatenated and
// complete with their box headers: the initialization data a DRM system is
// handed to ask for a licence, which is also EME's "cenc" init data type.
// Container-level, since one header serves every track it names
constexpr Key ENCRYPTION_INIT_DATA = "encryption.init_data";
// binary - The Widevine protection system headers alone, in the same shape as
// ENCRYPTION_INIT_DATA, for a caller that drives a Widevine CDM and would
// otherwise have to pick them out by system id itself
constexpr Key ENCRYPTION_WIDEVINE_PSSH = "encryption.widevine_pssh";

// Still images: on the track of an image, what its file says about itself; image encoders read the
// same keys from EncoderOptions::extra (codec_extra.hpp).
// int32 - Bits per sample stored in the file (16 for half floats)
constexpr Key IMAGE_BIT_DEPTH = "image.bit_depth";
// int32 - Samples per pixel stored in the file (1 grey, 2 grey and alpha, 3, 4)
constexpr Key IMAGE_CHANNELS = "image.channels";
// bool - The samples are IEEE floats (EXR, PFM, float TIFF, 32-bit DPX)
constexpr Key IMAGE_FLOAT = "image.float";
// string - How the samples are compressed: "none", "rle", "lzw", "packbits", "deflate", "zip",
// "zips"
constexpr Key IMAGE_COMPRESSION = "image.compression";
// bool - The file stores colour premultiplied by alpha and says so (TIFF associated alpha). A fact
// about the file: decoders still hand out straight alpha (TIFF divides it out; EXR, whose
// convention is premultiplied, is handed out as stored and not marked)
constexpr Key IMAGE_PREMULTIPLIED_ALPHA = "image.premultiplied_alpha";
// bool - Multi-byte samples are big-endian in the file
constexpr Key IMAGE_BIG_ENDIAN = "image.big_endian";
// float - Pixels per inch (PNG pHYs, TIFF resolution, BMP)
constexpr Key IMAGE_DPI = "image.dpi";
// string - The software that wrote the file (TIFF Software, DPX creator, EXR "software",
// Cineon input device) is ENCODER; its description (TIFF ImageDescription, EXR "comments")
// DESCRIPTION; a DPX or Cineon time code TIMECODE ("HH:MM:SS:FF").
// int32 - DPX transfer characteristic (header byte 801): 0 user defined, 1 printing density,
// 2 linear, 3 logarithmic, 4 unspecified video, 5 SMPTE 274M, 6 ITU-R 709-4, 7 ITU-R 601-5 B/G,
// 8 ITU-R 601-5 M, 9 NTSC, 10 PAL, 11 Z linear, 12 Z homogeneous
constexpr Key DPX_TRANSFER = "dpx.transfer";
// int32 - DPX colorimetric specification (byte 802), the same codes; absent when writing: the
// transfer's
constexpr Key DPX_COLORIMETRIC = "dpx.colorimetric";
// int32 - DPX packing of the samples: 0 packed, 1 filled method A, 2 filled method B
constexpr Key DPX_PACKING = "dpx.packing";
// string - DPX project name; "dpx.copyright" its copyright statement
constexpr Key DPX_PROJECT = "dpx.project";
// float - Frames per second the DPX TV header states (0: undefined)
constexpr Key DPX_FRAME_RATE = "dpx.frame_rate";
// string - OpenEXR chromaticities: red, green, blue and white x y, eight numbers separated by
// spaces (the primaries the RGB samples are in; absent: Rec. 709)
constexpr Key EXR_CHROMATICITIES = "exr.chromaticities";
// EXR string attributes other than "comments" and "software" are on the track as "exr.<name>",
// and an encoder writes every "exr.<name>" string it is given as the attribute <name>.

constexpr Key FILENAME = "filename";
constexpr Key MIMETYPE = "mimetype";
constexpr Key FONT_NAME = "font_name";

} // namespace openmedia
