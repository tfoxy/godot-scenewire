// The lazy encodes of generated variants (rs_texture_delivery.h): UASTC or ASTC, as
// BasisConfig::codec says.
//
// The jobs run on a separate capture-owned pool at nice +10. A UASTC encode can take seconds
// per megapixel, so this pool keeps that work out of the copy/decode queue. A job reads the
// cache and its immutable decoded payload. With GRC_TEXTURE_ENCODE_WORKERS=0, one worker
// verifies cached variants and completes misses without encoding.
#ifndef GRC_RS_TEXTURE_BASIS_H
#define GRC_RS_TEXTURE_BASIS_H

#include "rs_texture_delivery.h"
#include "rs_texture_worker.h"

namespace grc {
namespace rs {

// The process-wide encode pool (entry.cpp starts it for a /9 basis-uastc stream and stops it,
// discarding queued jobs, at stream end).
TextureWorkerPool &texture_encode_pool();

// One job on the calling thread: the decoded GRT1 payload's levels as RGBA8, encoded by the
// config's codec (a UASTC KTX2 at `uastc_level`, zstd 6, linear; or an ASTC_4x4 GRT1 payload, which a
// Reduced job makes of the image resized to 4096), then
// the SHA-256 of the body and, when asked, its opacity proof. The body and its proof go through the
// persisted cache; when another process stored this key first, its bytes are adopted and the proof
// is derived from them. Under `corrupt` (GRC_TEXTURE_ENCODE_FAULT=corrupt-ktx2, UASTC only) the
// first byte of level 0's Zstandard frame is flipped BEFORE hashing, so the hash matches the
// published bytes and the file passes every header check but Godot's transcoder refuses it (the
// cache is bypassed); under `perturb` (the perturb-ktx2 fault, either codec) one byte is flipped
// after hashing. Finishes the job exactly once.
// Lookup-only jobs verify the cached body, if present, and skip encoding.
void run_basis_job(BasisJob *job, const BasisConfig &config);

// Queues a Basis job. False if the pool is unavailable, with the job untouched.
bool submit_basis_job(const BasisJobPtr &job, const BasisConfig &config, std::size_t limit = 0);

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_TEXTURE_BASIS_H
