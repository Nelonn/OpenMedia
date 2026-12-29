#include <video/dovi_rpu.hpp>

#include <util/bit_reader.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <vector>

namespace openmedia::dovi {

namespace {

constexpr uint32_t HEVC_NAL_RPU = 62;
constexpr uint8_t RPU_NAL_PREFIX = 25;
constexpr uint32_t RPU_TYPE = 2;
constexpr uint8_t RPU_TERMINATOR = 0x80;
constexpr uint32_t MAX_MAPPING_ID = 15;

constexpr uint32_t COEFFICIENTS_FIXED = 0;
constexpr uint32_t COEFFICIENTS_FLOAT = 1;

// CRC-32/MPEG-2. Over data followed by its own checksum it comes to zero.
auto crc32(std::span<const uint8_t> data) -> uint32_t {
  uint32_t crc = 0xFFFFFFFFu;
  for (const uint8_t byte : data) {
    crc ^= static_cast<uint32_t>(byte) << 24;
    for (int bit = 0; bit < 8; ++bit) crc = (crc << 1) ^ ((crc & 0x80000000u) != 0 ? 0x04C11DB7u : 0u);
  }
  return crc;
}

struct Coefficients {
  uint32_t type = COEFFICIENTS_FIXED;
  uint32_t log2_denominator = 23;

  auto readFraction(BitReader& reader) const -> double {
    return std::ldexp(static_cast<double>(reader.readBits(log2_denominator)), -static_cast<int>(log2_denominator));
  }

  auto readSigned(BitReader& reader) const -> float {
    if (type == COEFFICIENTS_FLOAT) return std::bit_cast<float>(reader.readBits(32));
    const double whole = reader.readSE();
    return static_cast<float>(whole + readFraction(reader));
  }

  void skipUnsigned(BitReader& reader) const {
    if (type == COEFFICIENTS_FLOAT) {
      reader.skipBits(32);
      return;
    }
    reader.readUE();
    reader.skipBits(log2_denominator);
  }
};

// The curves of the three components, with the residual parameters of an enhancement layer passed
// over: the layer itself is not decoded.
auto readMapping(BitReader& reader, const Coefficients& coefficients, uint32_t base_bits, uint32_t enhancement_bits,
                 bool residual, std::array<OMDolbyVisionCurve, 3>& curves) -> bool {
  reader.readUE(); // mapping_color_space
  reader.readUE(); // mapping_chroma_format_idc

  const float pivot_scale = std::ldexp(1.0f, -static_cast<int>(base_bits));
  for (OMDolbyVisionCurve& curve : curves) {
    curve = {};
    const uint32_t pivots = reader.readUE() + 2;
    if (!reader.ok() || pivots > std::size(curve.pivots)) return false;
    curve.num_pivots = static_cast<uint8_t>(pivots);
    uint32_t pivot = 0;
    for (uint32_t i = 0; i < pivots; ++i) {
      pivot += reader.readBits(base_bits);
      curve.pivots[i] = static_cast<float>(pivot) * pivot_scale;
    }
  }

  uint32_t residual_method = 0;
  if (residual) {
    residual_method = reader.readBits(3);
    reader.skipBits(size_t {2} * base_bits);
    if (residual_method != 0) return false;
  }
  reader.readUE(); // num_x_partitions_minus1
  reader.readUE(); // num_y_partitions_minus1

  for (OMDolbyVisionCurve& curve : curves) {
    for (uint32_t i = 0; i + 1 < curve.num_pivots; ++i) {
      OMDolbyVisionCurve::Piece& piece = curve.pieces[i];
      const uint32_t method = reader.readUE();
      if (!reader.ok() || method > 1) return false;
      if (method == 0) {
        const uint32_t order = reader.readUE() + 1;
        if (!reader.ok() || order > 2) return false;
        // Linear interpolation between the pivots: not described anywhere, nor seen in use.
        if (order == 1 && reader.readFlag()) return false;
        for (uint32_t k = 0; k <= order; ++k) piece.polynomial[k] = coefficients.readSigned(reader);
      } else {
        const uint32_t order = reader.readBits(2) + 1;
        if (order > 3) return false;
        piece.mmr_order = static_cast<uint8_t>(order);
        piece.mmr_constant = coefficients.readSigned(reader);
        for (uint32_t j = 0; j < order; ++j) {
          for (float& coefficient : piece.mmr[j]) coefficient = coefficients.readSigned(reader);
        }
      }
    }
  }

  if (residual) {
    for (int component = 0; component < 3; ++component) {
      reader.skipBits(enhancement_bits);
      for (int i = 0; i < 3; ++i) coefficients.skipUnsigned(reader);
    }
  }
  return reader.ok();
}

void readColor(BitReader& reader, OMDolbyVisionMetadata& color) {
  for (auto& row : color.ycc_to_rgb) {
    for (float& value : row) value = static_cast<float>(reader.readSigned(16)) / 8192.0f;
  }
  for (float& value : color.ycc_offset) value = static_cast<float>(std::ldexp(static_cast<double>(reader.readBits(32)), -28));
  for (auto& row : color.rgb_to_lms) {
    for (float& value : row) value = static_cast<float>(reader.readSigned(16)) / 16384.0f;
  }
  // The signal's transfer and its parameters, bit depth, colour space, chroma format and range.
  reader.skipBits(16 + 16 + 16 + 32 + 5 + 2 + 2 + 2);
  color.source_min_pq = static_cast<uint16_t>(reader.readBits(12));
  color.source_max_pq = static_cast<uint16_t>(reader.readBits(12));
  reader.skipBits(10); // source_diagonal
}

auto readExtensions(BitReader& reader, OMDolbyVisionMetadata& metadata) -> bool {
  const uint32_t count = reader.readUE();
  reader.alignToByte();
  for (uint32_t i = 0; i < count && reader.ok(); ++i) {
    const uint32_t length = reader.readUE();
    const uint32_t level = reader.readBits(8);
    if (!reader.ok() || size_t {length} * 8 > reader.bitsLeft()) return false;
    const size_t end = reader.bitPosition() + size_t {length} * 8;
    if (level == 1 && length >= 5) {
      metadata.min_pq = static_cast<uint16_t>(reader.readBits(12));
      metadata.max_pq = static_cast<uint16_t>(reader.readBits(12));
      metadata.avg_pq = static_cast<uint16_t>(reader.readBits(12));
      metadata.has_light = metadata.max_pq > 0;
    }
    reader.seekBits(end);
  }
  return reader.ok();
}

} // namespace

void RpuParser::reset() {
  mappings_ = {};
  color_.reset();
}

auto RpuParser::parseRpu(std::span<const uint8_t> rpu) -> std::shared_ptr<const OMDolbyVisionMetadata> {
  while (!rpu.empty() && rpu.back() == 0) rpu = rpu.first(rpu.size() - 1);
  if (rpu.size() < 6 || rpu.back() != RPU_TERMINATOR) return nullptr;
  rpu = rpu.first(rpu.size() - 1);
  if (crc32(rpu) != 0) return nullptr;

  BitReader reader(rpu.first(rpu.size() - 4));
  if (reader.readBits(6) != RPU_TYPE) return nullptr;
  const uint32_t format = reader.readBits(11);
  reader.skipBits(4 + 4); // vdr_rpu_profile, vdr_rpu_level
  // Without the sequence information nothing after it can be read, nor is another format known.
  if (!reader.readFlag() || (format & 0x700u) != 0) return nullptr;

  Coefficients coefficients;
  reader.skipBits(1); // chroma_resampling_explicit_filter_flag
  coefficients.type = reader.readBits(2);
  if (coefficients.type == COEFFICIENTS_FIXED) {
    coefficients.log2_denominator = reader.readUE();
    if (coefficients.log2_denominator < 13 || coefficients.log2_denominator > 32) return nullptr;
  } else if (coefficients.type != COEFFICIENTS_FLOAT) {
    return nullptr;
  }
  reader.skipBits(2 + 1); // vdr_rpu_normalized_idc, bl_video_full_range_flag
  const uint32_t base_bits = reader.readUE() + 8;
  const uint32_t enhancement_bits = (reader.readUE() & 0xFFu) + 8; // an extended mapping id above
  const uint32_t output_bits = reader.readUE() + 8;
  if (!reader.ok() || base_bits > 16 || enhancement_bits > 16 || output_bits > 16) return nullptr;
  reader.skipBits(1); // spatial_resampling_filter_flag
  const uint32_t compression = reader.readBits(3);
  reader.skipBits(1); // el_spatial_resampling_filter_flag
  const bool residual = !reader.readFlag();

  const bool has_color = reader.readFlag();
  if (compression > 1) return nullptr;

  const bool earlier_mapping = reader.readFlag();
  const uint32_t mapping_id = reader.readUE();
  if (!reader.ok() || mapping_id > MAX_MAPPING_ID) return nullptr;
  if (!earlier_mapping) {
    Curves curves;
    if (!readMapping(reader, coefficients, base_bits, enhancement_bits, residual, curves)) return nullptr;
    mappings_[mapping_id] = curves;
  }
  const std::optional<Curves>& mapping = mappings_[mapping_id] ? mappings_[mapping_id] : mappings_[0];
  if (!mapping || !has_color) return nullptr;

  const uint32_t affected_id = reader.readUE();
  const uint32_t current_id = reader.readUE();
  if (!reader.ok() || affected_id != current_id) return nullptr;
  reader.readUE(); // scene_refresh_flag
  if (compression == 0) {
    OMDolbyVisionMetadata color;
    readColor(reader, color);
    if (!reader.ok()) return nullptr;
    color_ = color;
  }
  if (!color_) return nullptr;

  auto metadata = std::make_shared<OMDolbyVisionMetadata>(*color_);
  std::copy(mapping->begin(), mapping->end(), metadata->curves);
  // A second list of extensions may follow the first. The light levels are in the first.
  if (!readExtensions(reader, *metadata)) return nullptr;
  return metadata;
}

auto RpuParser::parseHevc(std::span<const uint8_t> packet) -> std::shared_ptr<const OMDolbyVisionMetadata> {
  const auto startCode = [&](size_t from) {
    for (size_t i = from; i + 3 <= packet.size(); ++i) {
      if (packet[i + 2] > 1) {
        i += 2;
      } else if (packet[i] == 0 && packet[i + 1] == 0 && packet[i + 2] == 1) {
        return i;
      }
    }
    return packet.size();
  };

  std::shared_ptr<const OMDolbyVisionMetadata> found;
  for (size_t start = startCode(0); start < packet.size();) {
    const size_t nal = start + 3;
    start = startCode(nal);
    if (nal + 3 > start || ((packet[nal] >> 1) & 0x3Fu) != HEVC_NAL_RPU) continue;
    const std::vector<uint8_t> rbsp = nalToRbsp(packet.subspan(nal + 2, start - nal - 2));
    if (rbsp.empty() || rbsp.front() != RPU_NAL_PREFIX) continue;
    if (auto metadata = parseRpu(std::span<const uint8_t>(rbsp).subspan(1))) found = std::move(metadata);
  }
  return found;
}

auto RpuParser::parseAv1(std::span<const uint8_t> packet) -> std::shared_ptr<const OMDolbyVisionMetadata> {
  constexpr uint32_t OBU_METADATA = 5;
  constexpr uint64_t METADATA_ITUT_T35 = 4;
  size_t pos = 0;
  const auto readLeb128 = [&]() -> std::optional<uint64_t> {
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8 && pos < packet.size(); ++i) {
      const uint8_t byte = packet[pos++];
      value |= static_cast<uint64_t>(byte & 0x7Fu) << (i * 7);
      if ((byte & 0x80u) == 0) return value;
    }
    return std::nullopt;
  };

  std::shared_ptr<const OMDolbyVisionMetadata> found;
  while (pos < packet.size()) {
    const uint8_t header = packet[pos++];
    if ((header & 0x04u) != 0) ++pos; // the extension byte
    if (pos > packet.size()) break;
    size_t end = packet.size();
    if ((header & 0x02u) != 0) {
      const std::optional<uint64_t> size = readLeb128();
      if (!size || *size > packet.size() - pos) break;
      end = pos + static_cast<size_t>(*size);
    }
    if (((header >> 3) & 0x0Fu) == OBU_METADATA && readLeb128() == METADATA_ITUT_T35 && pos <= end) {
      if (auto metadata = parseT35(packet.subspan(pos, end - pos))) found = std::move(metadata);
    }
    pos = end;
  }
  return found;
}

auto RpuParser::parseT35(std::span<const uint8_t> message) -> std::shared_ptr<const OMDolbyVisionMetadata> {
  // The country, the provider and its code for Dolby Vision, then an EMDF container whose fields
  // have fixed values but for the size.
  constexpr std::array<uint8_t, 7> HEADER = {0xB5, 0x00, 0x3B, 0x00, 0x00, 0x08, 0x00};
  constexpr uint32_t CONTAINER = 0x01BE6841u;
  if (message.size() <= HEADER.size() || !std::equal(HEADER.begin(), HEADER.end(), message.begin())) return nullptr;

  BitReader reader(message.subspan(HEADER.size()));
  if (reader.readBits(27) != CONTAINER) return nullptr;
  uint32_t size = reader.readBits(8);
  while (reader.readFlag()) {
    if (size > 0xFFFF) return nullptr;
    size = ((size + 1) << 8) | reader.readBits(8);
  }
  if (!reader.ok() || size_t {size} * 8 > reader.bitsLeft()) return nullptr;
  std::vector<uint8_t> rpu(size);
  for (uint8_t& byte : rpu) byte = static_cast<uint8_t>(reader.readBits(8));
  return parseRpu(rpu);
}

} // namespace openmedia::dovi
