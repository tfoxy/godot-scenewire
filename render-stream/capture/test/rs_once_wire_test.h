#ifndef GRC_RS_ONCE_WIRE_TEST_H
#define GRC_RS_ONCE_WIRE_TEST_H

#include "rs2_diff.h"
#include "rs2_codec.h"
#include "rs13_predict.h"

#include <algorithm>
#include <fstream>
#include <stdexcept>

namespace once_test {
using namespace grc::rs2;

inline void write_once_wire(const std::string &path, const std::vector<Snapshot> &snapshots) {

  for (bool patch : {false, true}) {
    Session session;
    session.session_id = std::string(32, '1');
    session.stream.stream_id = std::string(32, '2');
    session.stream.encoding = patch ? Encoding::Patch : Encoding::Full;
    session.viewports = ViewportsMode::On;
    if (std::any_of(snapshots.begin(), snapshots.end(), [](const auto &s) { return !s.particles.empty(); }))
      session.features.ops.push_back("add_particles");
    session.canvas2d = Canvas2dInfo{};
    session.canvas2d->version = 3;
    session.viewport.logical_size = session.viewport.presentation_size = session.viewport.host_window_size = {64, 64};
    session.host_visible_rect = {0, 0, 64, 64};
    std::vector<std::vector<std::uint8_t>> records{magic(session.version), encode_session(session)};
    TxMeta meta;
    grc::rs13::Predictor predictor;
    meta.version = session.version;
    for (std::size_t i = 0; i < snapshots.size(); ++i) {
      meta.seq = meta.frame = i + 1;
      meta.base_seq = patch ? i : 0;
      const auto tx = patch && i ? make_patch(snapshots[i - 1], snapshots[i], meta) :
                                  make_full(snapshots[i], meta);
      records.push_back(grc::rs13::encode_transaction(tx, &predictor));
    }
    End end;
    end.transactions = snapshots.size();
    end.stats.full_transactions = patch ? 1 : snapshots.size();
    end.stats.patch_transactions = patch ? snapshots.size() - 1 : 0;
    for (std::size_t i = 0; i < records.size(); ++i) {
      end.stats.bytes_total += records[i].size();
      if (i) end.stats.max_record_bytes = std::max<std::uint64_t>(end.stats.max_record_bytes, records[i].size());
    }
    records.push_back(encode_end(end));
    std::ofstream file(path + (patch ? "-patch.rs24" : "-full.rs24"), std::ios::binary);
    for (const auto &record : records) file.write(reinterpret_cast<const char *>(record.data()), record.size());
    if (!file.good()) throw std::runtime_error("could not write model recording");
  }
}

}  // namespace once_test
#endif
