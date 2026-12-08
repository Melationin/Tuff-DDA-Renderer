#pragma once

#include <cstdint>

#if defined(TUFF_USE_ZLIB_NG)
#include <zlib-ng.h>
namespace tuff::vkc {
using ZStream = zng_stream;
using ZAvail = uint32_t;
inline const uint8_t* zInPtr(const uint8_t* p) noexcept { return p; }
inline uint8_t* zOutPtr(uint8_t* p) noexcept { return p; }
inline int zInflateInit2(ZStream* s, int windowBits) noexcept { return zng_inflateInit2(s, windowBits); }
inline int zInflateReset(ZStream* s) noexcept { return zng_inflateReset(s); }
inline int zInflate(ZStream* s, int flush) noexcept { return zng_inflate(s, flush); }
inline int zInflateEnd(ZStream* s) noexcept { return zng_inflateEnd(s); }
inline size_t zCompressBound(size_t srcLen) noexcept { return static_cast<size_t>(zng_compressBound(srcLen)); }
inline int zCompress2(uint8_t* dst, size_t* dstLen, const uint8_t* src, size_t srcLen, int level) noexcept {
  size_t outLen = *dstLen;
  const int rc = zng_compress2(dst, &outLen, src, srcLen, level);
  *dstLen = outLen;
  return rc;
}
} // namespace tuff::vkc
#else
#include <zlib.h>
namespace tuff::vkc {
using ZStream = z_stream;
using ZAvail = uInt;
inline Bytef* zInPtr(const uint8_t* p) noexcept { return const_cast<Bytef*>(p); }
inline Bytef* zOutPtr(uint8_t* p) noexcept { return p; }
inline int zInflateInit2(ZStream* s, int windowBits) noexcept { return inflateInit2(s, windowBits); }
inline int zInflateReset(ZStream* s) noexcept { return inflateReset(s); }
inline int zInflate(ZStream* s, int flush) noexcept { return inflate(s, flush); }
inline int zInflateEnd(ZStream* s) noexcept { return inflateEnd(s); }
inline size_t zCompressBound(size_t srcLen) noexcept { return static_cast<size_t>(compressBound(static_cast<uLong>(srcLen))); }
inline int zCompress2(uint8_t* dst, size_t* dstLen, const uint8_t* src, size_t srcLen, int level) noexcept {
  uLongf outLen = static_cast<uLongf>(*dstLen);
  const int rc = compress2(dst, &outLen, src, static_cast<uLong>(srcLen), level);
  *dstLen = static_cast<size_t>(outLen);
  return rc;
}
} // namespace tuff::vkc
#endif
