#include "rs_http_coding.h"

#include <zlib.h>
// ZSTD_d_stableOutBuffer (experimental in 1.5.7; this is the vendored static copy, never a shared
// library whose ABI could move under it).
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

#include <algorithm>

namespace grc {
namespace rs {
namespace http_coding {

template <typename Buffer>
bool zstd_compress_buffer(const std::uint8_t *data, std::size_t size, Buffer *out, int level) {
  out->clear();
  out->resize(ZSTD_compressBound(size));
  const std::size_t n = ZSTD_compress(out->data(), out->size(), data, size, level);
  if (ZSTD_isError(n)) {
    out->clear();
    return false;
  }
  out->resize(n);
  return true;
}

template <typename Buffer>
bool zstd_decompress_buffer(const std::uint8_t *data, std::size_t size, Buffer *out) {
  out->clear();
  const unsigned long long known = ZSTD_getFrameContentSize(data, size);
  if (known == ZSTD_CONTENTSIZE_ERROR || known == ZSTD_CONTENTSIZE_UNKNOWN) {
    return false;  // the host always writes the content size
  }
  out->resize(static_cast<std::size_t>(known));
  const std::size_t n = ZSTD_decompress(out->data(), out->size(), data, size);
  if (ZSTD_isError(n) || n != out->size()) {
    out->clear();
    return false;
  }
  return true;
}

template <typename Buffer>
bool gzip_compress_buffer(const std::uint8_t *data, std::size_t size, Buffer *out) {
  out->clear();
  z_stream z = {};
  // windowBits 15 + 16: a gzip wrapper. memLevel 8 is zlib's default.
  if (deflateInit2(&z, kGzipLevel, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return false;
  }
  out->resize(deflateBound(&z, static_cast<uLong>(size)) + 32);
  z.next_in = const_cast<Bytef *>(data);
  z.avail_in = static_cast<uInt>(size);
  z.next_out = out->data();
  z.avail_out = static_cast<uInt>(out->size());
  const int rc = deflate(&z, Z_FINISH);
  const std::size_t produced = out->size() - z.avail_out;
  deflateEnd(&z);
  if (rc != Z_STREAM_END) {
    out->clear();
    return false;
  }
  out->resize(produced);
  return true;
}

template <typename Buffer>
bool gzip_decompress_buffer(const std::uint8_t *data, std::size_t size, Buffer *out) {
  out->clear();
  z_stream z = {};
  if (inflateInit2(&z, 15 + 16) != Z_OK) {
    return false;
  }
  z.next_in = const_cast<Bytef *>(data);
  z.avail_in = static_cast<uInt>(size);
  std::vector<std::uint8_t> chunk(1u << 16);
  int rc = Z_OK;
  while (rc == Z_OK) {
    z.next_out = chunk.data();
    z.avail_out = static_cast<uInt>(chunk.size());
    rc = inflate(&z, Z_NO_FLUSH);
    out->insert(out->end(), chunk.begin(), chunk.end() - z.avail_out);
  }
  inflateEnd(&z);
  if (rc != Z_STREAM_END) {
    out->clear();
    return false;
  }
  return true;
}

bool zstd_compress(const std::uint8_t *data, std::size_t size, std::vector<std::uint8_t> *out) {
  return zstd_compress_buffer(data, size, out, kZstdLevel);
}
bool zstd_compress(const std::uint8_t *data, std::size_t size, PageBytes *out) {
  return zstd_compress_buffer(data, size, out, kZstdLevel);
}
bool zstd_compress_grt1_at_rest(const std::uint8_t *data, std::size_t size, PageBytes *out) {
  return zstd_compress_buffer(data, size, out, 2);
}
bool gzip_compress(const std::uint8_t *data, std::size_t size, std::vector<std::uint8_t> *out) {
  return gzip_compress_buffer(data, size, out);
}
bool gzip_compress(const std::uint8_t *data, std::size_t size, PageBytes *out) {
  return gzip_compress_buffer(data, size, out);
}
bool zstd_decompress(const std::uint8_t *data, std::size_t size, std::vector<std::uint8_t> *out) {
  return zstd_decompress_buffer(data, size, out);
}
bool zstd_decompress(const std::uint8_t *data, std::size_t size, PageBytes *out) {
  return zstd_decompress_buffer(data, size, out);
}
bool gzip_decompress(const std::uint8_t *data, std::size_t size, std::vector<std::uint8_t> *out) {
  return gzip_decompress_buffer(data, size, out);
}
bool gzip_decompress(const std::uint8_t *data, std::size_t size, PageBytes *out) {
  return gzip_decompress_buffer(data, size, out);
}

bool zstd_decompress_progressive(const std::uint8_t *data, std::size_t size, std::uint8_t *out,
                                 std::size_t out_size, const std::function<bool(std::size_t)> &progress) {
  const unsigned long long known = ZSTD_getFrameContentSize(data, size);
  if (known == ZSTD_CONTENTSIZE_ERROR || known == ZSTD_CONTENTSIZE_UNKNOWN || known != out_size) {
    return false;
  }
  ZSTD_DCtx *ctx = ZSTD_createDCtx();
  if (ctx == nullptr) return false;
  // The output buffer never moves between steps, so zstd decodes straight into it instead of
  // through its own window buffer and a copy.
  ZSTD_DCtx_setParameter(ctx, ZSTD_d_stableOutBuffer, 1);
  // Input in small steps, so each step's output (about the ratio times this) reaches the reader soon.
  constexpr std::size_t kStep = 16u << 10;
  ZSTD_inBuffer in = {data, 0, 0};
  ZSTD_outBuffer o = {out, out_size, 0};
  bool ok = true;
  std::size_t rc = 1;
  while (rc != 0) {
    in.size = std::min(size, in.pos + kStep);
    const std::size_t before_in = in.pos, before_out = o.pos;
    rc = ZSTD_decompressStream(ctx, &o, &in);
    if (ZSTD_isError(rc) || (in.pos == before_in && o.pos == before_out && in.size == size)) {
      ok = false;  // an error, or no progress with all input given (truncated)
      break;
    }
    if (o.pos != before_out && !progress(o.pos)) {
      ok = false;
      break;
    }
  }
  ZSTD_freeDCtx(ctx);
  return ok && o.pos == out_size && in.pos == size;
}

bool zstd_frame_whole(const std::uint8_t *data, std::size_t size, std::size_t out_size) {
  return ZSTD_getFrameContentSize(data, size) == out_size &&
         ZSTD_findFrameCompressedSize(data, size) == size;
}

}  // namespace http_coding
}  // namespace rs
}  // namespace grc
