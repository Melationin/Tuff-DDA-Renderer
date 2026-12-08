#pragma once

#include "zlib_compat.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace tuff::vkc {

struct NbtStreamError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

inline bool decompressZlibUnlimited(const uint8_t* src, size_t srcLen, int windowBits,
                                    std::vector<uint8_t>& out, std::string& error,
                                    const std::atomic<bool>* cancel = nullptr,
                                    size_t maxOutputBytes = 0) {
  out.clear();
  if (!src && srcLen > 0) {
    error = "Null input buffer for zlib decompression";
    return false;
  }

  ZStream zs{};
  if (zInflateInit2(&zs, windowBits) != Z_OK) {
    error = "zlib inflateInit2 failed";
    return false;
  }
  struct Guard {
    ZStream* s;
    ~Guard() { zInflateEnd(s); }
  } guard{&zs};

  // Pre-reserve from GZIP 4-byte ISIZE trailer to avoid repeated vector reallocations & copies.
  if (srcLen >= 18 && src[0] == 0x1Fu && src[1] == 0x8Bu) {
    const uint32_t isize = static_cast<uint32_t>(src[srcLen - 4]) |
                           (static_cast<uint32_t>(src[srcLen - 3]) << 8) |
                           (static_cast<uint32_t>(src[srcLen - 2]) << 16) |
                           (static_cast<uint32_t>(src[srcLen - 1]) << 24);
    if (isize > srcLen && (maxOutputBytes == 0 || static_cast<size_t>(isize) <= maxOutputBytes)) {
      out.reserve(static_cast<size_t>(isize));
    }
  }

  constexpr size_t kMaxSlice = 0x40000000u; // 1 GiB per avail_in slice (unlimited total)
  constexpr size_t kChunkOut = 4u * 1024u * 1024u; // 4 MiB direct inflate chunks (no intermediate copy)
  size_t inOff = 0;
  size_t written = 0;

  while (true) {
    if (cancel && cancel->load(std::memory_order_relaxed)) {
      error = "加载已取消";
      return false;
    }
    if (zs.avail_in == 0 && inOff < srcLen) {
      const size_t chunk = std::min(kMaxSlice, srcLen - inOff);
      zs.next_in = zInPtr(src + inOff);
      zs.avail_in = static_cast<ZAvail>(chunk);
      inOff += chunk;
    }

    size_t stepOut = kChunkOut;
    if (maxOutputBytes > 0) {
      if (written >= maxOutputBytes) {
        error = "Decompressed NBT exceeds memory limit (" +
                std::to_string(maxOutputBytes / (1024ull * 1024ull)) + " MB)";
        return false;
      }
      stepOut = std::min(stepOut, maxOutputBytes - written + 1u);
    }
    if (out.capacity() > written) {
      stepOut = std::max(stepOut, std::min(out.capacity() - written, size_t{64u * 1024u * 1024u}));
      if (maxOutputBytes > 0 && written + stepOut > maxOutputBytes + 1u) {
        stepOut = maxOutputBytes - written + 1u;
      }
    }
    out.resize(written + stepOut);
    zs.next_out = zOutPtr(out.data() + written);
    zs.avail_out = static_cast<ZAvail>(stepOut);

    const int flushMode = (inOff >= srcLen) ? Z_FINISH : Z_NO_FLUSH;
    const int ret = zInflate(&zs, flushMode);
    const size_t have = stepOut - static_cast<size_t>(zs.avail_out);
    written += have;
    if (maxOutputBytes > 0 && written > maxOutputBytes) {
      out.clear();
      out.shrink_to_fit();
      error = "Decompressed NBT exceeds memory limit (" +
              std::to_string(maxOutputBytes / (1024ull * 1024ull)) + " MB)";
      return false;
    }

    if (ret == Z_STREAM_END) {
      // Support RFC 1952 concatenated gzip members (e.g. pigz / chunked gzip writers).
      if (windowBits >= 16) {
        const size_t curPos = inOff - static_cast<size_t>(zs.avail_in);
        if (curPos + 2u <= srcLen && src[curPos] == 0x1Fu && src[curPos + 1u] == 0x8Bu) {
          if (zs.avail_in < 2u) {
            const size_t chunk = std::min(kMaxSlice, srcLen - curPos);
            zs.next_in = zInPtr(src + curPos);
            zs.avail_in = static_cast<ZAvail>(chunk);
            inOff = curPos + chunk;
          }
          if (zInflateReset(&zs) == Z_OK) {
            continue;
          }
        }
      }
      out.resize(written);
      return true;
    }
    if (ret == Z_OK || (ret == Z_BUF_ERROR && (have > 0 || zs.avail_in > 0 || inOff < srcLen))) {
      continue;
    }
    out.clear();
    out.shrink_to_fit();
    error = zs.msg ? std::string("zlib inflate failed: ") + zs.msg : "zlib inflate failed";
    return false;
  }
}

inline bool decompressChunkPayloadUnlimited(const uint8_t* payload, size_t payloadSize,
                                            uint8_t compType, std::vector<uint8_t>& out,
                                            std::string& error,
                                            const std::atomic<bool>* cancel = nullptr) {
  if (compType == 1u || compType == 2u) {
    return decompressZlibUnlimited(payload, payloadSize, 47, out, error, cancel);
  }
  if (compType == 3u) {
    out.assign(payload, payload + payloadSize);
    return true;
  }
  error = "unsupported compression type";
  return false;
}

struct StreamNbt {
  const uint8_t* ptr = nullptr;
  size_t size = 0;
  size_t pos = 0;

  bool canRead(size_t n) const noexcept { return n <= size - pos; }
  [[noreturn]] void fail(const char* msg) const { throw NbtStreamError(msg); }

  uint8_t readU8() {
    if (!canRead(1)) fail("unexpected EOF in NBT stream");
    return ptr[pos++];
  }

  int16_t readI16() {
    if (!canRead(2)) fail("unexpected EOF in NBT short");
    uint16_t v = (static_cast<uint16_t>(ptr[pos]) << 8) | static_cast<uint16_t>(ptr[pos + 1]);
    pos += 2;
    return static_cast<int16_t>(v);
  }

  uint16_t readU16() { return static_cast<uint16_t>(readI16()); }

  int32_t readI32() {
    if (!canRead(4)) fail("unexpected EOF in NBT int");
    uint32_t v = (static_cast<uint32_t>(ptr[pos]) << 24) |
                 (static_cast<uint32_t>(ptr[pos + 1]) << 16) |
                 (static_cast<uint32_t>(ptr[pos + 2]) << 8) |
                 static_cast<uint32_t>(ptr[pos + 3]);
    pos += 4;
    return static_cast<int32_t>(v);
  }

  int64_t readI64() {
    if (!canRead(8)) fail("unexpected EOF in NBT long");
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
      v = (v << 8) | static_cast<uint64_t>(ptr[pos + static_cast<size_t>(i)]);
    }
    pos += 8;
    return static_cast<int64_t>(v);
  }

  std::string_view readString() {
    const uint16_t len = readU16();
    if (!canRead(len)) fail("NBT string out of bounds");
    std::string_view sv(reinterpret_cast<const char*>(ptr + pos), len);
    pos += len;
    return sv;
  }

  void skip(size_t n) {
    if (!canRead(n)) fail("NBT skip out of bounds");
    pos += n;
  }

  static bool isIntType(uint8_t t) noexcept { return t >= 1u && t <= 4u; }

  int64_t readIntByType(uint8_t t) {
    switch (t) {
      case 1: return static_cast<int8_t>(readU8());
      case 2: return readI16();
      case 3: return readI32();
      case 4: return readI64();
      default: fail("expected integer NBT tag");
    }
  }

  // Iterative heap-stack skipper: zero nesting depth limit, zero C++ stack growth.
  void skipPayload(uint8_t initialTagType, int /*unusedDepth*/ = 0) {
    static constexpr size_t kFixedSizes[7] = {0, 1, 2, 4, 8, 4, 8};
    struct SkipFrame {
      uint8_t tagType = 0; // 9 = List, 10 = Compound
      uint8_t elemType = 0;
      uint32_t remaining = 0;
    };
    std::vector<SkipFrame> stack;

    auto handleLeafOrPush = [&](uint8_t t) {
      for (;;) {
        if (t == 0u) {
          return;
        }
        if (t >= 1u && t <= 6u) {
          skip(kFixedSizes[t]);
          return;
        }
        if (t == 7u) {
          const int32_t n = readI32();
          if (n < 0) fail("negative NBT ByteArray length");
          skip(static_cast<size_t>(n));
          return;
        }
        if (t == 8u) {
          const uint16_t n = readU16();
          skip(n);
          return;
        }
        if (t == 11u) {
          const int32_t n = readI32();
          if (n < 0) fail("negative NBT IntArray length");
          const uint64_t bytes = static_cast<uint64_t>(n) * 4ULL;
          if (bytes > size - pos) fail("NBT IntArray out of bounds");
          pos += static_cast<size_t>(bytes);
          return;
        }
        if (t == 12u) {
          const int32_t n = readI32();
          if (n < 0) fail("negative NBT LongArray length");
          const uint64_t bytes = static_cast<uint64_t>(n) * 8ULL;
          if (bytes > size - pos) fail("NBT LongArray out of bounds");
          pos += static_cast<size_t>(bytes);
          return;
        }
        if (t == 9u) {
          const uint8_t et = readU8();
          const int32_t n = readI32();
          if (n < 0) fail("negative NBT List length");
          if (n == 0) return;
          if (et >= 1u && et <= 6u) {
            const uint64_t totalBytes = static_cast<uint64_t>(n) * kFixedSizes[et];
            if (totalBytes > size - pos) fail("NBT fixed list out of bounds");
            pos += static_cast<size_t>(totalBytes);
            return;
          }
          stack.push_back({9u, et, static_cast<uint32_t>(n)});
          return;
        }
        if (t == 10u) {
          stack.push_back({10u, 0u, 0u});
          return;
        }
        fail("unknown NBT tag type");
      }
    };

    handleLeafOrPush(initialTagType);
    while (!stack.empty()) {
      SkipFrame& top = stack.back();
      if (top.tagType == 10u) {
        const uint8_t ft = readU8();
        if (ft == 0u) {
          stack.pop_back();
          continue;
        }
        const uint16_t kl = readU16();
        skip(kl);
        handleLeafOrPush(ft);
      } else {
        if (top.remaining == 0u) {
          stack.pop_back();
          continue;
        }
        --top.remaining;
        handleLeafOrPush(top.elemType);
      }
    }
  }
};

inline bool readVec3iNbtStream(StreamNbt& r, uint8_t tagType, int32_t& x, int32_t& y, int32_t& z) {
  if (tagType == 10u) {
    bool hx = false, hy = false, hz = false;
    while (true) {
      const uint8_t t = r.readU8();
      if (t == 0u) break;
      const std::string_view k = r.readString();
      if (StreamNbt::isIntType(t)) {
        const int32_t val = static_cast<int32_t>(r.readIntByType(t));
        if (k == "x") { x = val; hx = true; }
        else if (k == "y") { y = val; hy = true; }
        else if (k == "z") { z = val; hz = true; }
      } else {
        r.skipPayload(t);
      }
    }
    return hx && hy && hz;
  }
  if (tagType == 9u) {
    const uint8_t et = r.readU8();
    const int32_t n = r.readI32();
    if (n < 3 || !StreamNbt::isIntType(et)) {
      for (int32_t i = 0; i < n; ++i) r.skipPayload(et);
      return false;
    }
    x = static_cast<int32_t>(r.readIntByType(et));
    y = static_cast<int32_t>(r.readIntByType(et));
    z = static_cast<int32_t>(r.readIntByType(et));
    for (int32_t i = 3; i < n; ++i) r.skipPayload(et);
    return true;
  }
  if (tagType == 11u) {
    const int32_t n = r.readI32();
    if (n < 3) {
      if (n > 0) r.skip(static_cast<size_t>(n) * 4u);
      return false;
    }
    x = r.readI32();
    y = r.readI32();
    z = r.readI32();
    if (n > 3) r.skip(static_cast<size_t>(n - 3) * 4u);
    return true;
  }
  r.skipPayload(tagType);
  return false;
}

} // namespace tuff::vkc