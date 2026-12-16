// Inspect native run-letterbox-pilot.sh evidence.
// Pixel differences are measurements, not a new acceptance tolerance.
import assert from "node:assert/strict";
import { readFile, writeFile } from "node:fs/promises";
import { join, resolve } from "node:path";

import sharp from "../../packages/browser-harness/src/sharp";

import { loadRecording } from "./lib/gate0-checks";

const out = resolve(process.argv[2]);
const resizeOnly = process.argv.includes("--resize-only");
async function json(path: string) {
  return JSON.parse(await readFile(path, "utf8"));
}

async function pixels(path: string) {
  const image = sharp(path);
  const { data, info } = await image
    .ensureAlpha()
    .raw()
    .toBuffer({ resolveWithObject: true });
  return { data, width: info.width, height: info.height };
}

async function compare(a: string, b: string) {
  const [left, right] = await Promise.all([pixels(a), pixels(b)]);
  assert.equal(left.width, right.width, `${a} / ${b} width`);
  assert.equal(left.height, right.height, `${a} / ${b} height`);
  let changed = 0;
  let above1 = 0;
  let max = 0;
  let absoluteError = 0;
  for (let i = 0; i < left.data.length; i += 4) {
    let d = 0;
    for (let c = 0; c < 4; c++) {
      d = Math.max(d, Math.abs(left.data[i + c] - right.data[i + c]));
      if (c < 3)
        absoluteError += Math.abs(left.data[i + c] - right.data[i + c]);
    }
    if (d > 0) changed++;
    if (d > 1) above1++;
    max = Math.max(max, d);
  }
  return {
    a,
    b,
    pixels: left.width * left.height,
    changed,
    above1,
    max_channel_delta: max,
    mean_absolute_rgb_delta: absoluteError / (left.width * left.height * 3),
  };
}

if (resizeOnly) {
  const dir = join(out, "resize/observe");
  const recording = await loadRecording(join(dir, "recording.rs2"));
  assert.deepEqual(recording.errors, []);
  assert.equal(recording.end?.reason, "shutdown");
  assert(recording.transactions.every((tx) => tx.meta.failures.length === 0));
  const probes = (await readFile(join(dir, "sizes.jsonl"), "utf8"))
    .trim()
    .split("\n")
    .map((line) => JSON.parse(line));
  const before = probes[0];
  const resized = probes.find((probe) => probe.window[0] === 1600);
  const final = probes.at(-1);
  assert(resized, "the OS window must actually resize");
  assert.deepEqual(before.window, [1920, 1080]);
  assert.deepEqual(final.window, [1600, 900]);
  assert.deepEqual(final.visible, [2520, 1080]);
  assert(final.ticks_usec - resized.ticks_usec >= 2_000_000);
  const after = recording.transactions.filter(
    (tx) => tx.meta.frame > resized.frame,
  );
  assert(after.length > 0, "transactions must continue after the resize");
  for (const tx of after) {
    assert.deepEqual(
      tx.meta.canvases.find((c) => c.role === "root")?.xform,
      [1, 0, 0, 1, 0, 0],
    );
  }
  const root = await json(join(dir, "evidence/root.json"));
  assert.equal(root.enforce.called, false);
  assert.equal(
    recording.session?.viewport?.host_size_status,
    "degenerate-window",
  );
  assert.deepEqual(
    recording.session?.viewport?.presentation_size,
    [2520, 1080],
  );
  const screenshot = join(dir, "window-resized.png");
  const image = await pixels(screenshot);
  assert.deepEqual([image.width, image.height], [1600, 900]);
  await writeFile(
    join(out, "resize.json"),
    JSON.stringify(
      {
        session: recording.session,
        session_blocks: recording.session_blocks,
        before,
        resized,
        final,
        end: recording.end,
        transactions: recording.transactions.length,
        frames_after_resize: after.length,
        first_frame_after_resize: after[0].meta.frame,
        final_frame: recording.transactions.at(-1)?.meta.frame,
        post_resize_duration_s:
          (final.ticks_usec - resized.ticks_usec) / 1_000_000,
        native_screenshot: screenshot,
      },
      null,
      2,
    ),
  );
  console.log(`letterbox-pilot: resize passed at ${out}/resize.json`);
  process.exit(0);
}

const cases = [];
for (const [name, window, presentation] of [
  ["wide", [1920, 1080], [2520, 1080]],
  ["downscale", [2560, 1440], [1920, 1080]],
] as const) {
  const dir = join(out, name);
  const observed = await loadRecording(join(dir, "observe/recording.rs2"));
  const baseline = await loadRecording(join(dir, "headless/recording.rs2"));
  assert.deepEqual(observed.errors, []);
  assert.deepEqual(baseline.errors, []);
  assert.deepEqual(observed.session?.viewport?.presentation_size, presentation);
  assert.deepEqual(observed.session?.viewport?.logical_size, presentation);
  assert.deepEqual(observed.session?.viewport?.host_window_size, window);
  assert.equal(observed.session?.viewport?.root_size_policy, "observe");
  assert.equal(observed.session?.viewport?.stretch.mode, "canvas_items");
  assert.equal(observed.session?.viewport?.stretch.aspect, "keep");
  assert.equal(
    observed.session?.viewport?.host_size_status,
    "degenerate-window",
  );
  const observedRoot = await json(join(dir, "observe/evidence/root.json"));
  assert.equal(observedRoot.enforce.called, false);
  assert.deepEqual(observedRoot.before.window_size, window);
  assert.deepEqual(observedRoot.after.window_size, window);
  assert.deepEqual(observedRoot.before.visible_rect, [0, 0, ...presentation]);
  assert.deepEqual(observedRoot.after.visible_rect, [0, 0, ...presentation]);
  assert(observed.transactions.length > 0);
  assert(observed.transactions.every((tx) => tx.meta.failures.length === 0));
  await writeFile(
    join(dir, "session.json"),
    JSON.stringify(
      {
        observed: observed.session,
        observed_blocks: observed.session_blocks,
        baseline: baseline.session,
        baseline_blocks: baseline.session_blocks,
      },
      null,
      2,
    ),
  );
  const finalState = (recording: typeof observed) => {
    const meta = recording.transactions.at(-1)?.meta;
    assert(meta);
    return {
      canvases: meta.canvases,
      items: meta.items.map(({ id, parent, xform }) => ({ id, parent, xform })),
    };
  };
  const transforms = {
    observed: finalState(observed),
    baseline: finalState(baseline),
  };
  await writeFile(
    join(dir, "transforms.json"),
    JSON.stringify(transforms, null, 2),
  );

  // Godot floors the keep-aspect content dimensions, then rounds the centred margins.
  const scale = Math.min(
    window[0] / presentation[0],
    window[1] / presentation[1],
  );
  const width = Math.floor(presentation[0] * scale);
  const height = Math.floor(presentation[1] * scale);
  const crop = {
    left: Math.round((window[0] - width) / 2),
    top: Math.round((window[1] - height) / 2),
    width,
    height,
  };
  const nativeContent = join(dir, "native-content.png");
  const nativeLogical = join(dir, "native-content-logical.png");
  const host = await pixels(join(dir, "observe/window.png"));
  assert.deepEqual([host.width, host.height], window);
  await sharp(join(dir, "observe/window.png"))
    .extract(crop)
    .png()
    .toFile(nativeContent);
  await sharp(nativeContent)
    .resize(presentation[0], presentation[1], { kernel: "nearest" })
    .png()
    .toFile(nativeLogical);

  const nativeApplied = await json(join(dir, "observe/receiver/applied.json"));
  assert.equal(nativeApplied.status, "ok");
  const nativeSeq = nativeApplied.shots.at(-1).seq;
  const nativeShot = join(
    dir,
    "observe/receiver/shots",
    `seq-${nativeSeq}.png`,
  );
  cases.push({
    name,
    window,
    presentation,
    content_rect: crop,
    scale,
    effective_scale: [width / presentation[0], height / presentation[1]],
    root: observedRoot,
    receiver_viewport: nativeApplied.viewport,
    logical_transforms_equal:
      JSON.stringify(transforms.observed) ===
      JSON.stringify(transforms.baseline),
    comparisons: {
      capture_vs_unarmed: await compare(
        join(dir, "observe/window.png"),
        join(dir, "reference/window.png"),
      ),
      viewport_vs_native_content: await compare(
        join(dir, "observe/shots/step-2.png"),
        nativeContent,
      ),
      native_receiver_vs_host_logical: await compare(nativeShot, nativeLogical),
    },
  });
}
await writeFile(join(out, "pilot.json"), JSON.stringify({ cases }, null, 2));
console.log(
  `letterbox-pilot: ${cases.length} cases recorded at ${out}/pilot.json`,
);
