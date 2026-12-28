// render-stream/2 encoder: Session/Transaction/End/ResourceRecord structs (rs2_snapshot.h) to
// wire bytes.
//
// Pure: no I/O, engine types or global state. See render-stream.md "Magic and framing"
// for the record layout, canonical JSON and little-endian blocks.
#ifndef GRC_RS2_CODEC_H
#define GRC_RS2_CODEC_H

#include <cstdint>
#include <string>
#include <vector>

#include "rs2_snapshot.h"

namespace grc {
namespace rs::rigid3d { class WorldBlock; }
namespace rs2 {

// The 8-byte render-stream/24 file magic.
std::vector<std::uint8_t> magic(ProtocolVersion version);

// Each function returns one complete wire record, length prefix included. Encoding is
// deterministic: the same struct always yields the same bytes.
//
// encode_session() sorts `session.capture.hooks_planned`/`hooks_omitted` and
// `session.resources.permitted_formats` ascending by byte value; every other array is emitted in
// the order the struct holds it. Every string is re-encoded with any byte outside printable
// ASCII (0x20-0x7E) replaced by '?'.
std::vector<std::uint8_t> encode_session(const Session &session);
std::vector<std::uint8_t> encode_transaction(const Transaction &transaction,
                                             const rs::rigid3d::WorldBlock *world = nullptr);
struct TransactionForEncoding;
std::vector<std::uint8_t> encode_transaction(const TransactionForEncoding &transaction,
                                             const rs::rigid3d::WorldBlock *world = nullptr);

// W11b: an item's `commands` exactly as a
// transaction encodes them -- the JSON array into `json`, their floats and indices into fresh
// `cmd_f32` / `cmd_i32` blocks (offsets from 0). Equal lists give equal bytes, and the bytes
// differ whenever a JSON value or a float's bit pattern does: what content-version-stable compares.
void encode_command_list(const std::vector<Command> &commands, std::string *json,
                         std::vector<float> *cmd_f32, std::vector<std::int32_t> *cmd_i32);
std::vector<std::uint8_t> encode_end(const End &end);

// encode_resource() wraps an already-built render-stream-texture/1 payload (ResourceRecord::
// payload) in a "resource" record (render-stream.md "Resource record"). It computes no hash
// and performs no validation of the payload's contents; `record.hash` is written verbatim.
std::vector<std::uint8_t> encode_resource(const ResourceRecord &record);

// render-stream.md "Resource hint and unhint records": the two non-transaction records, canonical JSON with no
// blocks. Nothing is validated; the fields are written verbatim in the spec's key order.
std::vector<std::uint8_t> encode_resource_hint(const ResourceHint &hint);
std::vector<std::uint8_t> encode_resource_unhint(const std::string &hash);

// render-stream.md "Input echo": the zero-block ready record a viewer gets once per activated
// positive run. `stream_id` and `run` are written verbatim.
std::vector<std::uint8_t> encode_input_echo_ready(const std::string &stream_id, std::uint64_t run);
// The zero-block per-viewer `input_echo` record, keys in the spec's order. Nothing is validated.
std::vector<std::uint8_t> encode_input_echo(const InputEchoRecord &record);

}  // namespace rs2
}  // namespace grc

#endif  // GRC_RS2_CODEC_H
