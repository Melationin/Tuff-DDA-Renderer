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
inline int zInflate(ZStream* s, int flush) noexcept { return zng_inflate(s, flush); }
inline int zInflateEnd(ZStream* s) noexcept { return zng_inflateEnd(s); }
} // namespace tuff::vkc
#else
#include <zlib.h>
namespace tuff::vkc {
using ZStream = z_stream;
using ZAvail = uInt;
inline Bytef* zInPtr(const uint8_t* p) noexcept { return const_cast<Bytef*>(p); }
inline Bytef* zOutPtr(uint8_t* p) noexcept { return p; }
inline int zInflateInit2(ZStream* s, int windowBits) noexcept { return inflateInit2(s, windowBits); }
inline int zInflate(ZStream* s, int flush) noexcept { return inflate(s, flush); }
inline int zInflateEnd(ZStream* s) noexcept { return inflateEnd(s); }
} // namespace tuff::vkc
#endif
