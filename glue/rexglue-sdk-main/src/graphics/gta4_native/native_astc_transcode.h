#pragma once

// DXT1 (BC1) -> ASTC 4x4 transcoding, for GPUs that cannot sample BC formats
// (ARM Mali). A DXT1 block is two RGB565 colors plus a 2-bit index per texel;
// ASTC 4x4 can store the same thing, so each 8-byte block is rewritten as one
// 16-byte block without any search. Three encodings, all single partition:
//
//   A. 4-color DXT1 (c0 > c1): CEM 8 (LDR RGB direct), 4x4 weights QUANT_4
//      (0, 21, 43, 64 of 64 vs DXT1's 0, 1/3, 2/3, 1), endpoints QUANT_256.
//   B. 3-color DXT1 (c0 <= c1) that never uses index 3: CEM 8, weights QUANT_3
//      (trits: 0, 1/2, 1, exact), endpoints QUANT_256.
//   C. 3-color DXT1 using index 3 (transparent black): CEM 12 (LDR RGBA direct),
//      dual plane with alpha as the second plane (CCS 3), weights QUANT_3 on both
//      planes, endpoints QUANT_128 (the largest range that fits in 57 bits).
//      Transparent texels get alpha 0 and color c0 (DXT1 gives black).
//
// Endpoints are ordered so that sum(e1) >= sum(e0), which keeps the decoder out
// of the blue-contraction path; when they must be swapped the weights are
// mirrored.
//
// Verified against ARM astcenc 5.7.1 (-dl) on 16,384 blocks: alpha exact, RGB
// within 2/255 of DXT1 (4-color) and 1/255 (3-color, transparent). The
// reference vectors below come from that verified implementation;
// Bc1ToAstcSelfTest() must reproduce them bit for bit before the path is used.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace rex::graphics::gta4_native::astc {

namespace detail {

inline void Expand565(uint32_t color, uint32_t out[3]) {
  const uint32_t r = (color >> 11) & 31, g = (color >> 5) & 63, b = color & 31;
  out[0] = (r << 3) | (r >> 2);
  out[1] = (g << 2) | (g >> 4);
  out[2] = (b << 3) | (b >> 2);
}

// Five trits from one 8-bit packed value (ASTC integer sequence encoding).
inline std::array<uint8_t, 5> TritDecode(uint32_t t) {
  const auto bit = [](uint32_t v, uint32_t i) { return (v >> i) & 1u; };
  uint32_t c, t3, t4;
  if (((t >> 2) & 7u) == 7u) {
    c = (((t >> 5) & 7u) << 2) | (t & 3u);
    t4 = 2;
    t3 = 2;
  } else {
    c = t & 31u;
    if (((t >> 5) & 3u) == 3u) {
      t4 = 2;
      t3 = bit(t, 7);
    } else {
      t4 = bit(t, 7);
      t3 = (t >> 5) & 3u;
    }
  }
  uint32_t t0, t1, t2;
  if ((c & 3u) == 3u) {
    t2 = 2;
    t1 = bit(c, 4);
    t0 = (bit(c, 3) << 1) | (bit(c, 2) & (1u - bit(c, 3)));
  } else if (((c >> 2) & 3u) == 3u) {
    t2 = 2;
    t1 = 2;
    t0 = c & 3u;
  } else {
    t2 = bit(c, 4);
    t1 = (c >> 2) & 3u;
    t0 = (bit(c, 1) << 1) | (bit(c, 0) & (1u - bit(c, 1)));
  }
  return {uint8_t(t0), uint8_t(t1), uint8_t(t2), uint8_t(t3), uint8_t(t4)};
}

struct Tables {
  // Index t0 + 3*t1 + 9*t2 + 27*t3 + 81*t4 -> lowest packed value decoding to it.
  uint8_t trit_encode[243] = {};
  bool trit_complete = false;
  // Nearest QUANT_128 code (unquantized as v << 1 | v >> 6) for each 8-bit value.
  uint8_t q128[256] = {};
  // Encoding B: five consecutive DXT1 selectors (10 bits) -> the packed trit
  // byte of their QUANT_3 weights, [1] with the weights mirrored (2 - w).
  uint8_t trit_group[2][1024] = {};

  Tables() {
    bool seen[243] = {};
    uint32_t covered = 0;
    for (uint32_t t = 0; t < 256; ++t) {
      const auto trits = TritDecode(t);
      const uint32_t index =
          trits[0] + 3u * trits[1] + 9u * trits[2] + 27u * trits[3] + 81u * trits[4];
      if (index < 243 && !seen[index]) {
        seen[index] = true;
        trit_encode[index] = uint8_t(t);
        ++covered;
      }
    }
    trit_complete = covered == 243;
    for (int c = 0; c < 256; ++c) {
      int best = 0, best_difference = 1 << 30;
      for (int v = 0; v < 128; ++v) {
        const int difference = std::abs(((v << 1) | (v >> 6)) - c);
        if (difference < best_difference) {
          best_difference = difference;
          best = v;
        }
      }
      q128[c] = uint8_t(best);
    }
    static constexpr uint8_t kMap3[4] = {0, 2, 1, 0};
    for (uint32_t mirrored = 0; mirrored < 2; ++mirrored) {
      for (uint32_t selectors = 0; selectors < 1024; ++selectors) {
        uint32_t index = 0;
        for (uint32_t k = 0, scale = 1; k < 5; ++k, scale *= 3) {
          const uint32_t w = kMap3[(selectors >> (2 * k)) & 3u];
          index += (mirrored ? 2 - w : w) * scale;
        }
        trit_group[mirrored][selectors] = trit_encode[index];
      }
    }
  }
};

inline const Tables& GetTables() {
  static const Tables tables;
  return tables;
}

struct Block128 {
  uint64_t lo = 0, hi = 0;
  void SetBit(uint32_t position) {
    if (position < 64) {
      lo |= uint64_t(1) << position;
    } else {
      hi |= uint64_t(1) << (position - 64);
    }
  }
  void Put(uint32_t position, uint32_t value, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
      if ((value >> i) & 1u) SetBit(position + i);
    }
  }
  void Store(uint8_t out[16]) const {
    for (uint32_t i = 0; i < 8; ++i) {
      out[i] = uint8_t(lo >> (8 * i));
      out[8 + i] = uint8_t(hi >> (8 * i));
    }
  }
};

// The weight stream is stored bit-reversed from the top of the block.
struct WeightWriter {
  Block128& block;
  uint32_t position = 0;
  void Bit(uint32_t value) {
    if (value & 1u) block.SetBit(127 - position);
    ++position;
  }
};

inline uint32_t Reverse32(uint32_t v) {
  v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
  v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
  v = ((v >> 4) & 0x0F0F0F0Fu) | ((v & 0x0F0F0F0Fu) << 4);
  v = ((v >> 8) & 0x00FF00FFu) | ((v & 0x00FF00FFu) << 8);
  return (v >> 16) | (v << 16);
}

// Encodings A and B as two 64-bit words: header (mode, one partition, CEM 8)
// at bit 0, six 8-bit endpoints from bit 17, and a weight stream of at most
// 32 bits written bit-reversed from bit 127 down (stream bit p -> block bit
// 127 - p). Same bits as Block128/WeightWriter, without the per-bit loops.
inline void StoreSinglePlaneBlock(uint32_t mode, const uint32_t e0[3], const uint32_t e1[3],
                                  uint32_t weight_stream, uint8_t out[16]) {
  const uint64_t endpoints = uint64_t(e0[0]) | (uint64_t(e1[0]) << 8) |
                             (uint64_t(e0[1]) << 16) | (uint64_t(e1[1]) << 24) |
                             (uint64_t(e0[2]) << 32) | (uint64_t(e1[2]) << 40);
  const uint64_t lo = uint64_t(mode) | (uint64_t(8) << 13) | (endpoints << 17);
  const uint64_t hi = (endpoints >> 47) | (uint64_t(Reverse32(weight_stream)) << 32);
  for (uint32_t i = 0; i < 8; ++i) {
    out[i] = uint8_t(lo >> (8 * i));
    out[8 + i] = uint8_t(hi >> (8 * i));
  }
}

// QUANT_3 (trits only): per 5-value group, after value k emit these bits of T.
inline void PutTrits(WeightWriter& writer, const uint8_t* values, uint32_t count) {
  static constexpr uint8_t kFirst[5] = {0, 2, 4, 5, 7};
  static constexpr uint8_t kCount[5] = {2, 2, 1, 2, 1};
  const Tables& tables = GetTables();
  for (uint32_t start = 0; start < count; start += 5) {
    const uint32_t in_group = std::min<uint32_t>(5, count - start);
    uint8_t group[5] = {};
    for (uint32_t k = 0; k < in_group; ++k) group[k] = values[start + k];
    const uint32_t index =
        group[0] + 3u * group[1] + 9u * group[2] + 27u * group[3] + 81u * group[4];
    const uint32_t packed = tables.trit_encode[index];
    for (uint32_t k = 0; k < in_group; ++k) {
      for (uint32_t i = 0; i < kCount[k]; ++i) {
        writer.Bit(packed >> (kFirst[k] + i));
      }
    }
  }
}

// Block modes for a 4x4 weight grid: bits 1:0 and 4 = weight range, bits 6:5 =
// A = 2, bits 8:7 = B = 0, bit 9 = H = 0, bit 10 = dual plane.
constexpr uint32_t kModeQuant4Single = 2u | (2u << 5);
constexpr uint32_t kModeQuant3Single = 1u | (1u << 4) | (2u << 5);
constexpr uint32_t kModeQuant3Dual = kModeQuant3Single | (1u << 10);

}  // namespace detail

// bc1: an 8-byte DXT1 block in little-endian (PC) byte order.
inline void TranscodeBc1BlockToAstc4x4(const uint8_t bc1[8], uint8_t astc[16]) {
  using namespace detail;
  const uint32_t c0 = uint32_t(bc1[0]) | (uint32_t(bc1[1]) << 8);
  const uint32_t c1 = uint32_t(bc1[2]) | (uint32_t(bc1[3]) << 8);
  const uint32_t selectors = uint32_t(bc1[4]) | (uint32_t(bc1[5]) << 8) |
                             (uint32_t(bc1[6]) << 16) | (uint32_t(bc1[7]) << 24);
  uint32_t p0[3], p1[3];
  Expand565(c0, p0);
  Expand565(c1, p1);
  // Index 3 (both selector bits set) anywhere = transparent black is used.
  const bool transparent = (selectors & (selectors >> 1) & 0x55555555u) != 0;
  const uint32_t sum0 = p0[0] + p0[1] + p0[2];
  const uint32_t sum1 = p1[0] + p1[1] + p1[2];
  const bool mirrored = sum1 < sum0;
  const uint32_t* e0 = mirrored ? p1 : p0;
  const uint32_t* e1 = mirrored ? p0 : p1;

  if (c0 > c1) {
    // A. DXT1 index -> QUANT_4 symbol {0, 3, 1, 2}: bit 0 = s0 ^ s1, bit 1 = s0
    // for selector bits s1 s0; mirrored weights (3 - w) are the complement.
    // Stream: texel i's bit 0 then bit 1, i.e. the 2-bit symbols packed LSB first.
    const uint32_t low = selectors & 0x55555555u;
    const uint32_t high = (selectors >> 1) & 0x55555555u;
    uint32_t stream = (low ^ high) | (low << 1);
    if (mirrored) stream = ~stream;
    StoreSinglePlaneBlock(kModeQuant4Single, e0, e1, stream, astc);
    return;
  }

  // 3-color DXT1: index 0 -> c0, 1 -> c1, 2 -> midpoint; trits 0, 2, 1.
  static constexpr uint8_t kMap3[4] = {0, 2, 1, 0};
  if (!transparent) {
    // B. Three full 5-trit groups (8 bits each) and one 1-trit group (2 bits):
    // 26 stream bits, packed LSB first.
    const Tables& tables = GetTables();
    const auto* group = tables.trit_group[mirrored ? 1 : 0];
    const uint32_t last = kMap3[selectors >> 30];
    const uint32_t stream =
        uint32_t(group[selectors & 0x3FFu]) | (uint32_t(group[(selectors >> 10) & 0x3FFu]) << 8) |
        (uint32_t(group[(selectors >> 20) & 0x3FFu]) << 16) |
        ((uint32_t(tables.trit_encode[mirrored ? 2 - last : last]) & 3u) << 24);
    StoreSinglePlaneBlock(kModeQuant3Single, e0, e1, stream, astc);
    return;
  }

  Block128 block;
  WeightWriter weights{block};
  uint8_t index[16];
  for (uint32_t i = 0; i < 16; ++i) index[i] = uint8_t((selectors >> (2 * i)) & 3u);
  // C. Dual plane: plane 0 = RGB weights, plane 1 = alpha weights.
  const Tables& tables = GetTables();
  uint8_t wc[16], wa[16];
  for (uint32_t i = 0; i < 16; ++i) {
    wc[i] = kMap3[index[i]];
    wa[i] = index[i] == 3 ? 0 : 2;
  }
  uint32_t q0[4] = {tables.q128[p0[0]], tables.q128[p0[1]], tables.q128[p0[2]], tables.q128[0]};
  uint32_t q1[4] = {tables.q128[p1[0]], tables.q128[p1[1]], tables.q128[p1[2]], tables.q128[255]};
  const auto unquantize = [](uint32_t v) { return (v << 1) | (v >> 6); };
  if (unquantize(q1[0]) + unquantize(q1[1]) + unquantize(q1[2]) <
      unquantize(q0[0]) + unquantize(q0[1]) + unquantize(q0[2])) {
    for (uint32_t k = 0; k < 4; ++k) std::swap(q0[k], q1[k]);
    for (uint32_t i = 0; i < 16; ++i) {
      wc[i] = uint8_t(2 - wc[i]);
      wa[i] = uint8_t(2 - wa[i]);
    }
  }
  block.Put(0, kModeQuant3Dual, 11);
  block.Put(11, 0, 2);
  block.Put(13, 12, 4);  // CEM 12
  const uint32_t values[8] = {q0[0], q1[0], q0[1], q1[1], q0[2], q1[2], q0[3], q1[3]};
  for (uint32_t k = 0; k < 8; ++k) block.Put(17 + 7 * k, values[k], 7);
  uint8_t interleaved[32];
  for (uint32_t i = 0; i < 16; ++i) {
    interleaved[2 * i] = wc[i];
    interleaved[2 * i + 1] = wa[i];
  }
  PutTrits(weights, interleaved, 32);  // 52 bits
  block.Put(128 - 52 - 2, 3, 2);       // CCS: alpha is the second plane
  block.Store(astc);
}

// Returns 0 when the transcoder reproduces every verified reference block,
// otherwise 1 + the index of the first mismatch (or 1000 if the trit table is
// incomplete).
inline uint32_t Bc1ToAstcSelfTest() {
  struct Vector {
    uint16_t c0, c1;
    uint32_t selectors;
    uint8_t astc[16];
  };
  static constexpr Vector kVectors[] = {
    {0xF800, 0x001F, 0xE4E4E4E4u, {0x42, 0x00, 0xFF, 0x01, 0x00, 0x00, 0x00, 0xFE, 0x01, 0x00, 0x00, 0x00, 0x39, 0x39, 0x39, 0x39}},  // 4c
    {0x001F, 0xF800, 0xE4E4E4E4u, {0x51, 0x84, 0x01, 0x7F, 0x00, 0xE0, 0x0F, 0x00, 0xFC, 0x0D, 0x77, 0x90, 0xF8, 0x5A, 0x46, 0x33}},  // tr
    {0xFFFF, 0x0000, 0x1B1B1B1Bu, {0x42, 0x00, 0x01, 0xFE, 0x01, 0xFE, 0x01, 0xFE, 0x01, 0x00, 0x00, 0x00, 0x93, 0x93, 0x93, 0x93}},  // 4c
    {0x0000, 0xFFFF, 0x00000000u, {0x51, 0x00, 0x01, 0xFE, 0x01, 0xFE, 0x01, 0xFE, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},  // 3c
    {0x07E0, 0x07E0, 0x55555555u, {0x51, 0x00, 0x01, 0x00, 0xFE, 0xFF, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x7E, 0x7E, 0x7E}},  // 3c
    {0x1234, 0x9ABC, 0xA5A5A5A5u, {0x51, 0x00, 0x21, 0x38, 0x8B, 0xAA, 0x4A, 0xCF, 0x01, 0x00, 0x00, 0x00, 0x80, 0xEB, 0x7D, 0x5F}},  // 3c
    {0x9ABC, 0x1234, 0x5A5A5A5Au, {0x42, 0x00, 0x21, 0x38, 0x8B, 0xAA, 0x4A, 0xCF, 0x01, 0x00, 0x00, 0x00, 0x50, 0x50, 0x50, 0x50}},  // 4c
    {0x0000, 0xFFFF, 0xFFFFFFFFu, {0x51, 0x84, 0x01, 0x7F, 0xC0, 0x1F, 0xF0, 0x07, 0xFC, 0x0D, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},  // tr
    {0x8410, 0xC618, 0x3C3C3C3Cu, {0x51, 0x84, 0x83, 0x62, 0x60, 0x38, 0x28, 0x06, 0xFC, 0x1D, 0x40, 0x02, 0xD0, 0x00, 0xC6, 0x10}},  // tr
    {0x4208, 0x2104, 0xFFFFFFFFu, {0x42, 0x00, 0x43, 0x84, 0x40, 0x82, 0x42, 0x84, 0x00, 0x00, 0x00, 0x00, 0xAA, 0xAA, 0xAA, 0xAA}},  // 4c
    {0x2104, 0x4208, 0xD2D2D2D2u, {0x51, 0x84, 0x21, 0x21, 0x08, 0x08, 0x12, 0x02, 0xFC, 0x0D, 0xFA, 0x51, 0xCE, 0x32, 0x47, 0xBA}},  // tr
    {0x0001, 0x0000, 0x0F0F0F0Fu, {0x42, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0xAF, 0xAF, 0xAF, 0xAF}},  // 4c
    {0xA5CD, 0x4D3C, 0x0C5C7FD0u, {0x42, 0x00, 0x4B, 0x95, 0x74, 0x4D, 0xD7, 0xCE, 0x01, 0x00, 0x00, 0x00, 0x10, 0x1F, 0x57, 0x0D}},  // 4c
    {0x3031, 0xBB3B, 0x9531985Du, {0x51, 0x84, 0x31, 0x5E, 0x81, 0xAC, 0xE8, 0x06, 0xFC, 0x9D, 0x7E, 0x38, 0x76, 0xB3, 0x76, 0x56}},  // tr
    {0x6DEC, 0x1332, 0x1600A35Au, {0x42, 0x00, 0x21, 0xD6, 0xCA, 0x7C, 0x29, 0xC7, 0x00, 0x00, 0x00, 0x00, 0x43, 0xFF, 0xB5, 0x50}},  // 4c
    {0xD61A, 0x23C4, 0x3D9C1724u, {0x42, 0x00, 0x43, 0xAC, 0xF3, 0x86, 0x43, 0xAC, 0x01, 0x00, 0x00, 0x00, 0x2B, 0xE1, 0x83, 0xC7}},  // 4c
    {0xD95A, 0x1E43, 0xF29D0DA9u, {0x42, 0x00, 0x31, 0xBC, 0x97, 0x51, 0x30, 0xAC, 0x01, 0x00, 0x00, 0x00, 0x7A, 0x21, 0x2F, 0x15}},  // 4c
    {0xCB19, 0x1963, 0xF9EBDACCu, {0x42, 0x00, 0x31, 0x9C, 0x59, 0xC2, 0x30, 0x9C, 0x01, 0x00, 0x00, 0x00, 0x1A, 0x96, 0x52, 0xEE}},  // 4c
    {0x17D9, 0x442F, 0x4A23D596u, {0x51, 0x84, 0x43, 0x08, 0x61, 0xBF, 0x67, 0xFE, 0x03, 0x0C, 0x22, 0xE1, 0x72, 0x06, 0x20, 0x80}},  // tr
    {0x49DB, 0x3C4F, 0x92276658u, {0x42, 0x00, 0x73, 0x94, 0x14, 0x71, 0xF6, 0xBC, 0x01, 0x00, 0x00, 0x00, 0x71, 0x87, 0x44, 0xD0}},  // 4c
    {0x5C88, 0x34C3, 0xA38FD547u, {0x42, 0x00, 0x63, 0xB4, 0x34, 0x25, 0x31, 0x84, 0x00, 0x00, 0x00, 0x00, 0xB5, 0xAD, 0x02, 0x8C}},  // 4c
    {0xBEAA, 0x31E2, 0x34B9B5DFu, {0x42, 0x00, 0x63, 0x7A, 0x79, 0xAE, 0x21, 0xA4, 0x00, 0x00, 0x00, 0x00, 0xCB, 0x19, 0x09, 0xA2}},  // 4c
    {0xDAED, 0xA0D7, 0xEC66A787u, {0x42, 0x00, 0x4B, 0xBD, 0x31, 0xBA, 0x7A, 0xD7, 0x00, 0x00, 0x00, 0x00, 0xE6, 0x44, 0x85, 0x8D}},  // 4c
    {0xB921, 0x997B, 0xC7A2EA20u, {0x42, 0x00, 0x7B, 0x39, 0x49, 0x58, 0x10, 0xBC, 0x01, 0x00, 0x00, 0x00, 0x71, 0x8A, 0xA9, 0x08}},  // 4c
  };
  if (!detail::GetTables().trit_complete) return 1000;
  for (uint32_t i = 0; i < sizeof(kVectors) / sizeof(kVectors[0]); ++i) {
    const Vector& vector = kVectors[i];
    const uint8_t bc1[8] = {uint8_t(vector.c0), uint8_t(vector.c0 >> 8), uint8_t(vector.c1),
                            uint8_t(vector.c1 >> 8), uint8_t(vector.selectors),
                            uint8_t(vector.selectors >> 8), uint8_t(vector.selectors >> 16),
                            uint8_t(vector.selectors >> 24)};
    uint8_t astc[16];
    TranscodeBc1BlockToAstc4x4(bc1, astc);
    if (std::memcmp(astc, vector.astc, 16) != 0) return i + 1;
  }
  return 0;
}

}  // namespace rex::graphics::gta4_native::astc
