#version 450
// The build uses the compiled copy in texture_detile_cs.h: regenerate it after
// any change here (the command is at the top of that file).
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require

// GPU form of the texture capture's block copy (CaptureTextureResourceUncached:
// GetTiledOffset2D/3D or linear addressing, then CopySwapBlock): one
// invocation per destination block of one subresource. The source is the
// subresource's raw guest bytes; the destination is laid out exactly like the
// CPU path's payload, so the image copies that follow are unchanged. Blocks of
// 4, 8 or 16 bytes only (the CPU path keeps the others).
//
// Flag bit 13: the source blocks are DXT1 (8 bytes) and each is rewritten as
// one 16-byte ASTC 4x4 block (native_astc_transcode.h, for GPUs without BC
// sampling): the destination blocks are 16 bytes.
// Flag bits 14-15 (1 = DXT2/3, 2 = DXT4/5): the 16-byte source blocks are
// decoded to R8G8B8A8 (texture_conversion::ConvertTexelDXT*ToR8G8B8A8, for
// GPUs without BC sampling); destination_pitch/slice count pixels and each
// invocation writes its block's 4x4 pixels.

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer SourceWords {
  uint words[];
};
layout(buffer_reference, std430, buffer_reference_align = 4) writeonly buffer DestinationWords {
  uint words[];
};

layout(push_constant) uniform DetileJob {
  uvec2 source;             // raw subresource bytes (device address)
  uvec2 destination;        // converted subresource bytes (device address)
  uint block_width;         // blocks per row to write
  uint block_height;        // rows to write
  uint depth;               // slices (3D), else 1
  uint pitch_h;             // guest pitch in blocks
  uint pitch_v;             // guest vertical pitch in blocks
  uint flags;               // bit 0 tiled, bit 1 3D, bits 4-5 endian, bits 8-12 log2(block bytes)
  uint packed_x;            // packed-mip block offset in the guest tile
  uint packed_y;
  uint destination_pitch;   // host row pitch in blocks
  uint destination_slice;   // host slice size in blocks
} job;

// texture_util::GetTiledOffset2D.
int TiledOffset2D(int x, int y, uint pitch, int log2_bytes) {
  int p = int((pitch + 31u) & ~31u);
  int macro_bits = ((x >> 5) + (y >> 5) * (p >> 5)) << (log2_bytes + 7);
  int micro = ((x & 7) + ((y & 0xE) << 2)) << log2_bytes;
  int offset = macro_bits + ((micro & ~0xF) << 1) + (micro & 0xF) + ((y & 1) << 4);
  return ((offset & ~0x1FF) << 3) + ((y & 16) << 7) + ((offset & 0x1C0) << 2) +
         (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (offset & 0x3F);
}

// texture_util::GetTiledOffset3D.
int TiledOffset3D(int x, int y, int z, uint pitch, uint height, int log2_bytes) {
  int p = int((pitch + 31u) & ~31u);
  int h = int((height + 31u) & ~31u);
  int macro_outer = ((y >> 4) + (z >> 2) * (h >> 4)) * (p >> 5);
  int macro_bits = ((((x >> 5) + macro_outer) << (log2_bytes + 6)) & 0xFFFFFFF) << 1;
  int micro = (((x & 7) + ((y & 6) << 2)) << (log2_bytes + 6)) >> 6;
  int offset_outer = ((y >> 3) + (z >> 2)) & 1;
  int offset1 = offset_outer + ((((x >> 3) + (offset_outer << 1)) & 3) << 1);
  int offset2 = ((macro_bits + (micro & ~15)) << 1) + (micro & 15) +
                ((z & 3) << (log2_bytes + 6)) + ((y & 1) << 4);
  int address = (offset1 & 1) << 3;
  address += (offset2 >> 6) & 7;
  address <<= 3;
  address += offset1 & ~1;
  address <<= 2;
  address += offset2 & ~511;
  address <<= 3;
  address += offset2 & 63;
  return address;
}

// CopySwapBlock on one little-endian 32-bit word (xenos::Endian).
uint Swap(uint word, uint endian) {
  if (endian == 1u) return ((word & 0x00FF00FFu) << 8) | ((word >> 8) & 0x00FF00FFu);  // 8in16
  if (endian == 2u) {                                                                   // 8in32
    return (word << 24) | ((word & 0xFF00u) << 8) | ((word >> 8) & 0xFF00u) | (word >> 24);
  }
  if (endian == 3u) return (word << 16) | (word >> 16);                                 // 16in32
  return word;
}

// ---- DXT1 -> ASTC 4x4: the same bits as astc::TranscodeBc1BlockToAstc4x4 ----
// Lowest packed trit byte per 5-trit index; nearest QUANT_128 code per byte.
const uint kTritEncode[243] = uint[](
    0u, 1u, 2u, 4u, 5u, 6u, 8u, 9u, 10u, 16u, 17u, 18u, 20u, 21u, 22u, 24u,
    25u, 26u, 3u, 7u, 11u, 19u, 23u, 27u, 12u, 13u, 14u, 32u, 33u, 34u, 36u, 37u,
    38u, 40u, 41u, 42u, 48u, 49u, 50u, 52u, 53u, 54u, 56u, 57u, 58u, 35u, 39u, 43u,
    51u, 55u, 59u, 44u, 45u, 46u, 64u, 65u, 66u, 68u, 69u, 70u, 72u, 73u, 74u, 80u,
    81u, 82u, 84u, 85u, 86u, 88u, 89u, 90u, 67u, 71u, 75u, 83u, 87u, 91u, 76u, 77u,
    78u, 128u, 129u, 130u, 132u, 133u, 134u, 136u, 137u, 138u, 144u, 145u, 146u, 148u, 149u, 150u,
    152u, 153u, 154u, 131u, 135u, 139u, 147u, 151u, 155u, 140u, 141u, 142u, 160u, 161u, 162u, 164u,
    165u, 166u, 168u, 169u, 170u, 176u, 177u, 178u, 180u, 181u, 182u, 184u, 185u, 186u, 163u, 167u,
    171u, 179u, 183u, 187u, 172u, 173u, 174u, 192u, 193u, 194u, 196u, 197u, 198u, 200u, 201u, 202u,
    208u, 209u, 210u, 212u, 213u, 214u, 216u, 217u, 218u, 195u, 199u, 203u, 211u, 215u, 219u, 204u,
    205u, 206u, 96u, 97u, 98u, 100u, 101u, 102u, 104u, 105u, 106u, 112u, 113u, 114u, 116u, 117u,
    118u, 120u, 121u, 122u, 99u, 103u, 107u, 115u, 119u, 123u, 108u, 109u, 110u, 224u, 225u, 226u,
    228u, 229u, 230u, 232u, 233u, 234u, 240u, 241u, 242u, 244u, 245u, 246u, 248u, 249u, 250u, 227u,
    231u, 235u, 243u, 247u, 251u, 236u, 237u, 238u, 28u, 29u, 30u, 60u, 61u, 62u, 92u, 93u,
    94u, 156u, 157u, 158u, 188u, 189u, 190u, 220u, 221u, 222u, 31u, 63u, 95u, 159u, 191u, 223u,
    124u, 125u, 126u);
const uint kQuant128[256] = uint[](
    0u, 0u, 1u, 1u, 2u, 2u, 3u, 3u, 4u, 4u, 5u, 5u, 6u, 6u, 7u, 7u,
    8u, 8u, 9u, 9u, 10u, 10u, 11u, 11u, 12u, 12u, 13u, 13u, 14u, 14u, 15u, 15u,
    16u, 16u, 17u, 17u, 18u, 18u, 19u, 19u, 20u, 20u, 21u, 21u, 22u, 22u, 23u, 23u,
    24u, 24u, 25u, 25u, 26u, 26u, 27u, 27u, 28u, 28u, 29u, 29u, 30u, 30u, 31u, 31u,
    32u, 32u, 33u, 33u, 34u, 34u, 35u, 35u, 36u, 36u, 37u, 37u, 38u, 38u, 39u, 39u,
    40u, 40u, 41u, 41u, 42u, 42u, 43u, 43u, 44u, 44u, 45u, 45u, 46u, 46u, 47u, 47u,
    48u, 48u, 49u, 49u, 50u, 50u, 51u, 51u, 52u, 52u, 53u, 53u, 54u, 54u, 55u, 55u,
    56u, 56u, 57u, 57u, 58u, 58u, 59u, 59u, 60u, 60u, 61u, 61u, 62u, 62u, 63u, 63u,
    64u, 64u, 64u, 65u, 65u, 66u, 66u, 67u, 67u, 68u, 68u, 69u, 69u, 70u, 70u, 71u,
    71u, 72u, 72u, 73u, 73u, 74u, 74u, 75u, 75u, 76u, 76u, 77u, 77u, 78u, 78u, 79u,
    79u, 80u, 80u, 81u, 81u, 82u, 82u, 83u, 83u, 84u, 84u, 85u, 85u, 86u, 86u, 87u,
    87u, 88u, 88u, 89u, 89u, 90u, 90u, 91u, 91u, 92u, 92u, 93u, 93u, 94u, 94u, 95u,
    95u, 96u, 96u, 97u, 97u, 98u, 98u, 99u, 99u, 100u, 100u, 101u, 101u, 102u, 102u, 103u,
    103u, 104u, 104u, 105u, 105u, 106u, 106u, 107u, 107u, 108u, 108u, 109u, 109u, 110u, 110u, 111u,
    111u, 112u, 112u, 113u, 113u, 114u, 114u, 115u, 115u, 116u, 116u, 117u, 117u, 118u, 118u, 119u,
    119u, 120u, 120u, 121u, 121u, 122u, 122u, 123u, 123u, 124u, 124u, 125u, 125u, 126u, 126u, 127u);

const uint kModeQuant4Single = 2u | (2u << 5);
const uint kModeQuant3Single = 1u | (1u << 4) | (2u << 5);
const uint kModeQuant3Dual = kModeQuant3Single | (1u << 10);
const uint kMap3[4] = uint[](0u, 2u, 1u, 0u);

uvec3 Expand565(uint c) {
  uint r = (c >> 11) & 31u, g = (c >> 5) & 63u, b = c & 31u;
  return uvec3((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2));
}

// Encodings A and B: header (mode, one partition, CEM 8), six 8-bit endpoints
// from bit 17, weight stream bit p at block bit 127 - p.
uvec4 SinglePlaneBlock(uint mode, uvec3 e0, uvec3 e1, uint stream) {
  uint e_lo = e0.r | (e1.r << 8) | (e0.g << 16) | (e1.g << 24);
  uint e_hi = e0.b | (e1.b << 8);
  return uvec4(mode | (8u << 13) | (e_lo << 17), (e_lo >> 15) | (e_hi << 17), (e_hi >> 15) & 1u,
               bitfieldReverse(stream));
}

void PutBits(inout uvec4 block, uint position, uint value, uint count) {
  for (uint i = 0u; i < count; ++i) {
    if (((value >> i) & 1u) != 0u) {
      uint p = position + i;
      block[p >> 5] |= 1u << (p & 31u);
    }
  }
}

// w0: c0 | c1 << 16, w1: selectors (the block's little-endian words).
uvec4 TranscodeBc1ToAstc(uint w0, uint w1) {
  uint c0 = w0 & 0xFFFFu, c1 = w0 >> 16, selectors = w1;
  uvec3 p0 = Expand565(c0), p1 = Expand565(c1);
  bool mirrored = (p1.r + p1.g + p1.b) < (p0.r + p0.g + p0.b);
  uvec3 e0 = mirrored ? p1 : p0;
  uvec3 e1 = mirrored ? p0 : p1;
  if (c0 > c1) {
    // A. 4 colors: QUANT_4 symbol bit 0 = s0 ^ s1, bit 1 = s0; mirrored = complement.
    uint low = selectors & 0x55555555u, high = (selectors >> 1) & 0x55555555u;
    uint stream = (low ^ high) | (low << 1);
    if (mirrored) stream = ~stream;
    return SinglePlaneBlock(kModeQuant4Single, e0, e1, stream);
  }
  if ((selectors & (selectors >> 1) & 0x55555555u) == 0u) {
    // B. 3 colors, opaque: QUANT_3 trits, three 5-trit groups and one 1-trit group.
    uint stream = 0u;
    for (uint g = 0u; g < 3u; ++g) {
      uint index = 0u, scale = 1u;
      for (uint k = 0u; k < 5u; ++k) {
        uint w = kMap3[(selectors >> (10u * g + 2u * k)) & 3u];
        index += (mirrored ? 2u - w : w) * scale;
        scale *= 3u;
      }
      stream |= kTritEncode[index] << (8u * g);
    }
    uint last = kMap3[selectors >> 30];
    stream |= (kTritEncode[mirrored ? 2u - last : last] & 3u) << 24;
    return SinglePlaneBlock(kModeQuant3Single, e0, e1, stream);
  }
  // C. Transparent texels: CEM 12, dual plane (alpha second), QUANT_128 endpoints.
  uvec4 q0 = uvec4(kQuant128[p0.r], kQuant128[p0.g], kQuant128[p0.b], kQuant128[0]);
  uvec4 q1 = uvec4(kQuant128[p1.r], kQuant128[p1.g], kQuant128[p1.b], kQuant128[255]);
  uvec4 u0 = (q0 << 1) | (q0 >> 6), u1 = (q1 << 1) | (q1 >> 6);
  bool swapped = (u1.r + u1.g + u1.b) < (u0.r + u0.g + u0.b);
  if (swapped) {
    uvec4 t = q0;
    q0 = q1;
    q1 = t;
  }
  uvec4 block = uvec4(0u);
  PutBits(block, 0u, kModeQuant3Dual, 11u);
  PutBits(block, 13u, 12u, 4u);
  uint values[8] = uint[](q0.r, q1.r, q0.g, q1.g, q0.b, q1.b, q0.a, q1.a);
  for (uint k = 0u; k < 8u; ++k) PutBits(block, 17u + 7u * k, values[k], 7u);
  // 32 interleaved trits (RGB weight, alpha weight per texel): six 5-trit
  // groups of 8 bits and one 2-trit group of 4 bits, 52 stream bits.
  uint stream_bit = 0u;
  for (uint g = 0u; g < 7u; ++g) {
    uint count = g < 6u ? 5u : 2u;
    uint index = 0u, scale = 1u;
    for (uint k = 0u; k < count; ++k) {
      uint v = 5u * g + k;
      uint texel = (selectors >> (2u * (v >> 1))) & 3u;
      uint w = (v & 1u) == 0u ? kMap3[texel] : (texel == 3u ? 0u : 2u);
      index += (swapped ? 2u - w : w) * scale;
      scale *= 3u;
    }
    uint packed = kTritEncode[index];
    uint bits = g < 6u ? 8u : 4u;
    for (uint i = 0u; i < bits; ++i) {
      if (((packed >> i) & 1u) != 0u) {
        uint p = 127u - stream_bit;
        block[p >> 5] |= 1u << (p & 31u);
      }
      ++stream_bit;
    }
  }
  PutBits(block, 128u - 52u - 2u, 3u, 2u);  // CCS: alpha is the second plane
  return block;
}

// ---- DXT2/3, DXT4/5 -> R8G8B8A8: the same bytes as texture_conversion ----
uint PackRgba(uvec3 rgb, uint a) { return rgb.r | (rgb.g << 8) | (rgb.b << 16) | (a << 24); }

// Four-color BC1 palette (DXT2-5 never use the three-color mode), alpha 255.
void Bc1Palette4(uint w0, out uint palette[4]) {
  uvec3 e0 = Expand565(w0 & 0xFFFFu), e1 = Expand565(w0 >> 16);
  palette[0] = PackRgba(e0, 255u);
  palette[1] = PackRgba(e1, 255u);
  palette[2] = PackRgba((2u * e0 + e1 + 1u) / 3u, 255u);
  palette[3] = PackRgba((e0 + 2u * e1 + 1u) / 3u, 255u);
}

uint Bc4Value(uint a0, uint a1, uint selector) {
  if (selector == 0u) return a0;
  if (selector == 1u) return a1;
  if (a0 > a1) return ((8u - selector) * a0 + (selector - 1u) * a1) / 7u;
  if (selector == 6u) return 0u;
  if (selector == 7u) return 255u;
  return ((6u - selector) * a0 + (selector - 1u) * a1) / 5u;
}

// s0..s3: the block's little-endian words; returns pixel p's RGBA8 word.
uint DecodeDxtPixel(uint mode, uint s0, uint s1, uint s2, uint s3, uint palette[4], uint p) {
  uint color = palette[(s3 >> (2u * p)) & 3u] & 0x00FFFFFFu;
  uint alpha;
  if (mode == 1u) {
    alpha = ((p < 8u ? s0 >> (4u * p) : s1 >> (4u * (p - 8u))) & 15u) * 17u;
  } else {
    uint selectors_low = (s0 >> 16) | (s1 << 16);  // selector bits 0-31
    uint selectors_high = s1 >> 16;                // selector bits 32-47
    uint bit = 3u * p;
    uint selector = bit <= 29u   ? (selectors_low >> bit) & 7u
                    : bit >= 32u ? (selectors_high >> (bit - 32u)) & 7u
                                 : ((selectors_low >> 30) | (selectors_high << 2)) & 7u;
    alpha = Bc4Value(s0 & 0xFFu, (s0 >> 8) & 0xFFu, selector);
  }
  return color | (alpha << 24);
}

void main() {
  uvec3 id = gl_GlobalInvocationID;
  if (id.x >= job.block_width || id.y >= job.block_height || id.z >= job.depth) return;
  int log2_bytes = int((job.flags >> 8) & 31u);
  int sx = int(job.packed_x + id.x);
  int sy = int(job.packed_y + id.y);
  int sz = int(id.z);
  int source_offset;
  if ((job.flags & 1u) != 0u) {
    source_offset = (job.flags & 2u) != 0u
                        ? TiledOffset3D(sx, sy, sz, job.pitch_h, job.pitch_v, log2_bytes)
                        : TiledOffset2D(sx, sy, job.pitch_h, log2_bytes);
  } else {
    source_offset = int(((id.z * job.pitch_v + uint(sy)) * job.pitch_h + uint(sx)) << log2_bytes);
  }
  bool astc = (job.flags & (1u << 13)) != 0u;
  uint destination_offset = (id.z * job.destination_slice + id.y * job.destination_pitch + id.x)
                            << uint(log2_bytes + (astc ? 1 : 0));
  uint endian = (job.flags >> 4) & 3u;
  uint word_count = (1u << uint(log2_bytes)) >> 2;
  SourceWords source = SourceWords(job.source);
  DestinationWords destination = DestinationWords(job.destination);
  uint s = uint(source_offset) >> 2;
  uint d = destination_offset >> 2;
  uint decode_mode = (job.flags >> 14) & 3u;
  if (decode_mode != 0u) {
    uint s0 = Swap(source.words[s], endian), s1 = Swap(source.words[s + 1u], endian);
    uint s2 = Swap(source.words[s + 2u], endian), s3 = Swap(source.words[s + 3u], endian);
    uint palette[4];
    Bc1Palette4(s2, palette);
    uint pixel = id.z * job.destination_slice + id.y * 4u * job.destination_pitch + id.x * 4u;
    for (uint p = 0u; p < 16u; ++p) {
      destination.words[pixel + (p >> 2) * job.destination_pitch + (p & 3u)] =
          DecodeDxtPixel(decode_mode, s0, s1, s2, s3, palette, p);
    }
    return;
  }
  if (astc) {
    uvec4 block = TranscodeBc1ToAstc(Swap(source.words[s], endian), Swap(source.words[s + 1u], endian));
    destination.words[d] = block.x;
    destination.words[d + 1u] = block.y;
    destination.words[d + 2u] = block.z;
    destination.words[d + 3u] = block.w;
    return;
  }
  for (uint i = 0u; i < word_count; ++i) {
    destination.words[d + i] = Swap(source.words[s + i], endian);
  }
}
