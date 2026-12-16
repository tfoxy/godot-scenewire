/** Make a replay control that differs from the captured stream only in its texture dimensions. */
import { readFileSync, writeFileSync } from "node:fs";
import { splitRecords, validateRecording } from "./lib/render-stream-2";

const [input, output] = process.argv.slice(2);
if (!input || !output)
  throw new Error("usage: gate8-size-override-control.ts <input> <output>");
const source = readFileSync(input);
const split = splitRecords(source, 24);
if (split.errors.length) throw new Error(split.errors[0]);

function recordWithMeta(meta: string, blocks: Buffer): Buffer {
  const header = Buffer.alloc(8);
  header.writeUInt32LE(4 + meta.length + blocks.length, 0);
  header.writeUInt32LE(meta.length, 4);
  return Buffer.concat([header, Buffer.from(meta, "ascii"), blocks]);
}

const records: Buffer[] = [];
let sourceBytes = 0;
let controlBytes = 0;
let maxBytes = 0;
let removed = 0;
for (const raw of split.records) {
  const record = source.subarray(raw.offset, raw.offset + raw.byte_length);
  const metaEnd = 8 + record.readUInt32LE(4);
  const original = record.toString("ascii", 8, metaEnd);
  const blocks = record.subarray(metaEnd);
  if (raw === split.records.at(-1)) {
    const end = JSON.parse(original);
    if (end.type !== "end") throw new Error("control source has no end record");
    end.stats.bytes_total += controlBytes - sourceBytes;
    end.stats.max_record_bytes = maxBytes;
    records.push(recordWithMeta(JSON.stringify(end), blocks));
    continue;
  }
  const meta = original.replace(/,"size_override":\[\d+,\d+\]/g, () => {
    removed++;
    return "";
  });
  const control = meta === original ? record : recordWithMeta(meta, blocks);
  sourceBytes += record.length;
  controlBytes += control.length;
  maxBytes = Math.max(maxBytes, control.length);
  records.push(control);
}

if (!removed) throw new Error("control source has no size overrides");
const control = Buffer.concat([
  source.subarray(0, split.records[0].offset),
  ...records,
]);
const errors = validateRecording(control, 24);
if (errors.length) throw new Error(errors[0]);
writeFileSync(output, control);
