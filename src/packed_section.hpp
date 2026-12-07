#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace tuff::vkc {

// Compact 16x16x16 (4096 voxels) palette-bit-packed voxel section.
// Indexing order: (ly << 8) | (lz << 4) | lx for lx,ly,lz in [0, 15].
struct PackedSection {
  std::vector<uint16_t> palette;
  std::vector<uint8_t> data;
  uint16_t uniformBlock = 0;
  uint8_t bitsPerEntry = 0; // 0 (uniform), 1 (<=2), 2 (<=4), 4 (<=16), 8 (<=256), 16 (raw)
  uint8_t pad = 0;

  bool isUniform() const noexcept { return bitsPerEntry == 0u; }
  bool isUniformAir() const noexcept { return bitsPerEntry == 0u && uniformBlock == 0u; }

  static PackedSection makeUniform(uint16_t blockId) noexcept {
    PackedSection s;
    s.uniformBlock = blockId;
    s.bitsPerEntry = 0u;
    return s;
  }

  uint16_t get(size_t idx) const noexcept {
    switch (bitsPerEntry) {
    case 0u:
      return uniformBlock;
    case 1u:
      return palette[(data[idx >> 3u] >> (idx & 7u)) & 1u];
    case 2u:
      return palette[(data[idx >> 2u] >> ((idx & 3u) * 2u)) & 3u];
    case 4u:
      return palette[(data[idx >> 1u] >> ((idx & 1u) * 4u)) & 0xFu];
    case 8u:
      return palette[data[idx]];
    case 16u:
    default:
      return static_cast<uint16_t>(data[idx * 2u]) |
             (static_cast<uint16_t>(data[idx * 2u + 1u]) << 8u);
    }
  }

  void unpackTo(uint16_t dst[4096]) const noexcept {
    switch (bitsPerEntry) {
    case 0u:
      std::fill_n(dst, 4096, uniformBlock);
      return;
    case 1u: {
      const uint16_t p0 = palette[0];
      const uint16_t p1 = palette[1];
      for (size_t b = 0; b < 512u; ++b) {
        const uint8_t v = data[b];
        const size_t base = b * 8u;
        dst[base + 0u] = (v & 0x01u) ? p1 : p0;
        dst[base + 1u] = (v & 0x02u) ? p1 : p0;
        dst[base + 2u] = (v & 0x04u) ? p1 : p0;
        dst[base + 3u] = (v & 0x08u) ? p1 : p0;
        dst[base + 4u] = (v & 0x10u) ? p1 : p0;
        dst[base + 5u] = (v & 0x20u) ? p1 : p0;
        dst[base + 6u] = (v & 0x40u) ? p1 : p0;
        dst[base + 7u] = (v & 0x80u) ? p1 : p0;
      }
      return;
    }
    case 2u: {
      const uint16_t* pal = palette.data();
      for (size_t b = 0; b < 1024u; ++b) {
        const uint8_t v = data[b];
        const size_t base = b * 4u;
        dst[base + 0u] = pal[v & 0x03u];
        dst[base + 1u] = pal[(v >> 2u) & 0x03u];
        dst[base + 2u] = pal[(v >> 4u) & 0x03u];
        dst[base + 3u] = pal[(v >> 6u) & 0x03u];
      }
      return;
    }
    case 4u: {
      const uint16_t* pal = palette.data();
      for (size_t b = 0; b < 2048u; ++b) {
        const uint8_t v = data[b];
        const size_t base = b * 2u;
        dst[base + 0u] = pal[v & 0x0Fu];
        dst[base + 1u] = pal[(v >> 4u) & 0x0Fu];
      }
      return;
    }
    case 8u: {
      const uint16_t* pal = palette.data();
      for (size_t i = 0; i < 4096u; ++i) {
        dst[i] = pal[data[i]];
      }
      return;
    }
    case 16u:
    default:
      for (size_t i = 0; i < 4096u; ++i) {
        dst[i] = static_cast<uint16_t>(data[i * 2u]) |
                 (static_cast<uint16_t>(data[i * 2u + 1u]) << 8u);
      }
      return;
    }
  }

  static PackedSection packFrom(const uint16_t src[4096]) {
    PackedSection out;
    std::array<uint16_t, 256> palBuf{};
    std::array<uint8_t, 4096> idxBuf{};
    uint32_t palCount = 0;

    uint16_t lastVal = src[0];
    uint8_t lastIdx = 0;
    palBuf[0] = lastVal;
    palCount = 1u;
    idxBuf[0] = 0u;

    bool overflow256 = false;
    for (size_t i = 1; i < 4096u; ++i) {
      const uint16_t v = src[i];
      if (v == lastVal) {
        idxBuf[i] = lastIdx;
        continue;
      }
      uint32_t found = palCount;
      for (uint32_t p = 0; p < palCount; ++p) {
        if (palBuf[p] == v) {
          found = p;
          break;
        }
      }
      if (found == palCount) {
        if (palCount >= 256u) {
          overflow256 = true;
          break;
        }
        palBuf[palCount++] = v;
      }
      lastVal = v;
      lastIdx = static_cast<uint8_t>(found);
      idxBuf[i] = lastIdx;
    }

    if (overflow256) {
      out.bitsPerEntry = 16u;
      out.data.resize(8192u);
      for (size_t i = 0; i < 4096u; ++i) {
        out.data[i * 2u] = static_cast<uint8_t>(src[i] & 0xFFu);
        out.data[i * 2u + 1u] = static_cast<uint8_t>(src[i] >> 8u);
      }
      return out;
    }

    if (palCount <= 1u) {
      out.bitsPerEntry = 0u;
      out.uniformBlock = palBuf[0];
      return out;
    }

    if (palCount <= 2u) {
      out.bitsPerEntry = 1u;
      out.palette.assign(palBuf.begin(), palBuf.begin() + 2);
      out.data.resize(512u, 0u);
      for (size_t b = 0; b < 512u; ++b) {
        const size_t base = b * 8u;
        out.data[b] = static_cast<uint8_t>(
            (idxBuf[base + 0u] & 1u) |
            ((idxBuf[base + 1u] & 1u) << 1u) |
            ((idxBuf[base + 2u] & 1u) << 2u) |
            ((idxBuf[base + 3u] & 1u) << 3u) |
            ((idxBuf[base + 4u] & 1u) << 4u) |
            ((idxBuf[base + 5u] & 1u) << 5u) |
            ((idxBuf[base + 6u] & 1u) << 6u) |
            ((idxBuf[base + 7u] & 1u) << 7u));
      }
      return out;
    }

    if (palCount <= 4u) {
      out.bitsPerEntry = 2u;
      out.palette.assign(palBuf.begin(), palBuf.begin() + palCount);
      out.data.resize(1024u, 0u);
      for (size_t b = 0; b < 1024u; ++b) {
        const size_t base = b * 4u;
        out.data[b] = static_cast<uint8_t>(
            (idxBuf[base + 0u] & 3u) |
            ((idxBuf[base + 1u] & 3u) << 2u) |
            ((idxBuf[base + 2u] & 3u) << 4u) |
            ((idxBuf[base + 3u] & 3u) << 6u));
      }
      return out;
    }

    if (palCount <= 16u) {
      out.bitsPerEntry = 4u;
      out.palette.assign(palBuf.begin(), palBuf.begin() + palCount);
      out.data.resize(2048u, 0u);
      for (size_t b = 0; b < 2048u; ++b) {
        const size_t base = b * 2u;
        out.data[b] = static_cast<uint8_t>((idxBuf[base + 0u] & 0xFu) |
                                           ((idxBuf[base + 1u] & 0xFu) << 4u));
      }
      return out;
    }

    out.bitsPerEntry = 8u;
    out.palette.assign(palBuf.begin(), palBuf.begin() + palCount);
    out.data.assign(idxBuf.begin(), idxBuf.end());
    return out;
  }

  size_t heapBytes() const noexcept {
    return palette.capacity() * sizeof(uint16_t) + data.capacity();
  }
};

} // namespace tuff::vkc
