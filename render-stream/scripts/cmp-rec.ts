#!/usr/bin/env -S pnpm exec tsx --conditions=development
// cmp-rec.ts -- compare two render-stream recordings record by record (PM1's byte-identity proof).
//
//   cmp-rec.ts [--allow-session <key,...>] [--json] <a> <b>
//   cmp-rec.ts --tree [--allow-session <key,...>] <dirA> <dirB>   every recording under dirA
//                                                                 (by relative path) against dirB
//   --allow-item-key <key>   UIT: a transaction that differs only by `key` on some items (equal
//                            metas and blocks once the key is deleted from every item, the same
//                            item entries in the same order) is tolerated and listed as allowed
//                            (`items[].<key>` with the count of items carrying it); the end
//                            record's bytes_total may then move by exactly the tolerated records'
//                            total length change, and its max_record_bytes may grow
//
// Two recordings of the same deterministic capture differ only where the run itself differs: the
// session record's `session_id` and `stream.stream_id`, and the end record's wall-clock stats
// (`encode_ns_total`, `snapshot_ns_total`). So a recording "is byte-identical" when every
// transaction, resource and other record has the same bytes (same sha256 over the record), the
// session record differs at most in those ids and the keys named by --allow-session (dotted
// paths), and the end record at most in its timing stats (and, LS1, in max_record_bytes by exactly
// the session's length change when the session is the largest record). --tree compares only file sinks
// (`recording*.rsN`): a live tap or a receiver's `received*.rsN` follows the host's pacing, so its
// transaction count is a timing fact, not a wire fact. Exit 0 when identical under those rules, 1 otherwise, 2 on usage errors.
import { lstatSync, readdirSync } from "node:fs";
import { join, relative } from "node:path";
import {
  type CmpResult,
  cmpRecJsonOutput,
  compareRecordingPair,
} from "./lib/cmp-rec-core";

export { type CmpResult, cmpRecordings } from "./lib/cmp-rec-core";

function walk(dir: string): string[] {
  const out: string[] = [];
  for (const name of readdirSync(dir)) {
    const p = join(dir, name);
    const s = lstatSync(p);
    if (s.isSymbolicLink()) continue; // gate runners link shared sources back into the tree
    if (s.isDirectory()) out.push(...walk(p));
    else if (/^recording[^/]*\.rs\d+$/.test(name) && !p.includes("/tap/"))
      out.push(p);
  }
  return out.sort();
}

function main(argv: string[]): number {
  let allow: string[] = [];
  let allowItemKey: string | undefined;
  let tree = false;
  let json = false;
  const rest: string[] = [];
  for (let i = 0; i < argv.length; i++) {
    if (argv[i] === "--allow-session")
      allow = (argv[++i] ?? "").split(",").filter(Boolean);
    else if (argv[i] === "--allow-item-key") allowItemKey = argv[++i];
    else if (argv[i] === "--tree") tree = true;
    else if (argv[i] === "--json") json = true;
    else rest.push(argv[i]);
  }
  if (rest.length !== 2) {
    console.error(
      "usage: cmp-rec.ts [--tree] [--allow-session k,...] [--allow-item-key k] [--json] <a> <b>",
    );
    return 2;
  }
  const pairs: [string, string][] = tree
    ? walk(rest[0]).map((p) => [p, join(rest[1], relative(rest[0], p))])
    : [[rest[0], rest[1]]];
  let bad = 0;
  const results: CmpResult[] = [];
  for (const [a, b] of pairs) {
    const r = compareRecordingPair(a, b, allow, allowItemKey);
    results.push(r);
    if (!r.identical) bad++;
    if (!json) {
      const tag = r.whole_file_identical
        ? "IDENTICAL(file)"
        : r.identical
          ? "IDENTICAL(records)"
          : "DIFFERENT";
      console.log(
        `${tag} ${tree ? relative(rest[0], a) : a}${r.records[0] ? ` records=${r.records[0]}/${r.records[1]}` : ""}`,
      );
      for (const d of r.allowed)
        console.log(`  allowed #${d.index} ${d.type}: ${d.paths.join(", ")}`);
      for (const d of r.differing.slice(0, 5))
        console.log(
          `  differs #${d.index} ${d.type}: ${d.paths.slice(0, 8).join(", ")}`,
        );
    }
  }
  if (json) console.log(cmpRecJsonOutput(results));
  else console.log(`cmp-rec: ${pairs.length - bad}/${pairs.length} identical`);
  return bad === 0 ? 0 : 1;
}

process.exit(main(process.argv.slice(2)));
