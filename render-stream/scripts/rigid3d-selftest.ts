import assert from "node:assert/strict";
import { execFile } from "node:child_process";
import fs, { appendFileSync, readFileSync } from "node:fs";
import {
  copyFile,
  mkdir,
  mkdtemp,
  readFile,
  rename,
  rm,
  symlink,
  writeFile,
} from "node:fs/promises";
import { syncBuiltinESMExports } from "node:module";
import { dirname, join } from "node:path";
import { promisify } from "node:util";
import sharp from "../../packages/browser-harness/src/sharp";
import {
  type CameraArgument,
  type CheckReport,
  CLICK_POINTS,
  cameraPose,
  checkLeg,
  colorIndex,
  type DriverRecord,
  expectedWorld,
  HEIGHT,
  type HostRecord,
  type Leg,
  type LiveConnection,
  makeModel,
  modelRgba,
  type Picture,
  type PictureRef,
  PictureScoreCache,
  parseJsonl,
  type ReceiverRecord,
  type RelayRecord,
  readLeg,
  readPng,
  sceneIndex,
  scorePicture,
  type Transcript,
  type Verdict,
  WIDTH,
  type WorldValues,
} from "./lib/rigid3d-checks";
import {
  type DriverOptions,
  drive,
  FileJournal,
  type Journal,
  judgeGatePicture,
} from "./lib/rigid3d-driver";
import { TABLE } from "./lib/rigid3d-records";

// Limits that only end a hang, also on a loaded machine. A limit that a case is about, and one that
// a case expects to expire, is a number at its place.
const HANG_MS = 60_000;
/** A right suite takes under a minute on an idle machine. */
const SUITE_MS = 300_000;

const focus = process.argv[2];
// A focus that selects no case must not look like a passing run.
let matched = false;
const selected = (label: string) => {
  const chosen = !focus || label === focus || label.startsWith(`${focus}: `);
  matched ||= chosen;
  return chosen;
};
const focusedFailures: string[] = [];
async function focusedCheck(label: string, test: () => void | Promise<void>) {
  try {
    await test();
  } catch (error) {
    if (!focus) throw error;
    focusedFailures.push(label);
    console.error(String(error));
  }
}

/**
 * The guarded reader answers before a rule can read a missing field. Its text
 * stands for the expected one only when it names a gap that the same report's
 * records check lists. The control made that gap: the baselines have none.
 */
function assertReason(
  report: CheckReport,
  name: string,
  expected: RegExp,
  label: string,
): void {
  const reason = required(report.checks.find((c) => c.name === name)).reason;
  const gaps = report.checks.find((c) => c.name === "records")?.reason;
  if (!gaps?.split("; ").includes(reason))
    assert.match(reason, expected, label);
}

const PRELUDE = new Set<Leg>([
  "delay",
  "fault-none",
  "fault-submit",
  "fault-draw",
  "fault-malformed",
  "fault-disconnect",
  "late-ack-close",
  "late-ack-end",
]);
const FAULT = new Set<Leg>([
  "fault-submit",
  "fault-draw",
  "fault-malformed",
  "fault-disconnect",
  "late-ack-close",
  "late-ack-end",
]);
const EXAMPLE_POSE: CameraArgument = [0.25, -0.1, 0.3, 10, -4, 8];

class Pictures {
  private images = new Map<string, Picture>();
  private paths = new Map<string, string>();
  constructor(readonly directory: string) {}
  read = async (path: string) => this.images.get(path);
  async image(world: WorldValues, negativeDepth = false): Promise<string> {
    const key = JSON.stringify([world, negativeDepth]);
    const cached = this.paths.get(key);
    if (cached) return cached;
    const data = modelRgba(makeModel(world));
    if (negativeDepth)
      for (let i = 0; i < data.length; i += 4) {
        if (data[i] === 255 && data[i + 1] === 0 && data[i + 2] === 0) {
          data[i] = 0;
          data[i + 2] = 255;
        }
      }
    const path = await this.save(data);
    this.paths.set(key, path);
    return path;
  }
  async save(data: Uint8Array): Promise<string> {
    const path = join(this.directory, `picture-${this.images.size}.png`);
    const png = await sharp(data, {
      raw: { width: WIDTH, height: HEIGHT, channels: 4 },
    })
      .png()
      .toBuffer();
    await writeFile(path, png);
    const picture = await readPng(path);
    assert(picture);
    this.images.set(path, picture);
    return path;
  }
  hash(path: string): string {
    const image = this.images.get(path);
    assert(image);
    return image.sha256;
  }
}

function quadEvidence(
  half: number,
  invalid = false,
): NonNullable<HostRecord["front_mesh"]> {
  return {
    surface_count: 1,
    primitive: 3,
    vertices: [
      [-half, half, 0],
      [half, half, 0],
      [half, -half, 0],
      [-half, -half, invalid ? 1 : 0],
    ],
    indices: [0, 1, 2, 0, 2, 3],
  };
}

function meshEvidence(world: WorldValues, invalid = false) {
  return {
    front_mesh: world.front ? quadEvidence(0.5, invalid) : null,
    rear_mesh: quadEvidence(2),
  };
}

// Explicit journals with independently advancing host, receiver and driver ordinals.
class Builder {
  readonly host: HostRecord[] = [];
  readonly receiver: ReceiverRecord[] = [];
  readonly receiver2: ReceiverRecord[] = [];
  readonly driver: DriverRecord[] = [];
  readonly driver2: DriverRecord[] = [];
  readonly live: LiveConnection[] = [];
  readonly relay: RelayRecord[] = [];
  private primary = true;
  private generation = 1;
  private stream = "stream-1";
  private version = 0;
  private step = 0;
  private frame = 10;
  private seq = 0;
  private inputSeq = -1;
  private sourceOrdinal = 0;
  private current?: ReceiverRecord;
  private now = 1000;
  private state!: WorldValues;
  /** Further pictures delivered after each gesture's own, by gesture. */
  waits: number[] = [];
  // Press again, on a newer picture, before the first press is released.
  overlapPress = false;
  constructor(
    readonly leg: Leg,
    readonly pictures: Pictures,
    readonly pose = EXAMPLE_POSE,
  ) {}
  record(event: string, extra: Partial<HostRecord> = {}): HostRecord {
    const row: HostRecord = {
      event,
      ordinal: this.host.length + 1,
      process_frame: this.frame,
      physics_frame: this.frame,
      us: ++this.now,
      ...extra,
    };
    this.host.push(row);
    return row;
  }
  get rows(): ReceiverRecord[] {
    return this.primary ? this.receiver : this.receiver2;
  }
  obs(event: string, extra: Partial<ReceiverRecord> = {}): ReceiverRecord {
    const row: ReceiverRecord = {
      event,
      run: this.primary ? "receiver" : "receiver-2",
      ordinal: this.rows.length + 1,
      process_frame: this.rows.length + 10,
      observer_us: ++this.now,
      ...extra,
    };
    row.end_offset =
      (this.rows.at(-1)?.end_offset ?? 0) +
      Buffer.byteLength(`${JSON.stringify(row)}\n`);
    this.rows.push(row);
    return row;
  }
  private get offset(): number {
    return this.receiver.at(-1)?.end_offset ?? 0;
  }
  private ref(row: ReceiverRecord): PictureRef {
    assert(row.generation && row.stream_id && row.seq);
    return {
      run: row.run,
      generation: row.generation,
      stream_id: row.stream_id,
      seq: row.seq,
    };
  }
  driverEvent(event: string, extra: Partial<DriverRecord> = {}): DriverRecord {
    const row: DriverRecord = {
      event,
      ordinal: this.driver.length + 1,
      journal_offset: this.offset,
      ...(["send", "stopped", "resumed", "unresolved"].includes(event)
        ? { run: this.receiver.at(-1)?.run }
        : {}),
      ...extra,
    };
    this.driver.push(row);
    return row;
  }
  private get connection(): LiveConnection {
    const c = this.live.at(-1);
    assert(c);
    return c;
  }
  connect(second = false): void {
    if (second) {
      this.primary = this.leg !== "direct";
      this.generation = this.primary ? 2 : 1;
      this.stream = "stream-2";
      this.seq = 0;
      this.current = undefined;
    }
    if (!second || !this.primary)
      this.obs("policies", {
        parameters_only: true,
        reject_resource_redirects: true,
        replay_control:
          this.leg === "fault-submit"
            ? "send-failure"
            : this.leg === "fault-draw"
              ? "draw-failure"
              : this.leg === "late-ack-end" || this.leg === "late-ack-close"
                ? "submit-partial-peer-close"
                : "",
      });
    this.obs("session", {
      generation: this.generation,
      session_id: "session",
      stream_id: this.stream,
    });
    this.live.push({
      journalConnection: this.live.length + 1,
      summaryStreamId: this.stream,
      records: [
        {
          event: "open",
          frame: this.frame,
          t_us: ++this.now,
          connection: this.live.length + 1,
          stream_id: this.stream,
          version: 24,
        },
        {
          event: "hello",
          frame: this.frame,
          t_us: ++this.now,
          protocol: "render-stream/24",
        },
      ],
      acks_ignored: 0,
    });
  }
  async start(): Promise<void> {
    const off = this.leg === "unarmed-peer";
    this.record("start", {
      binary_version: "4.5.1-stable (official)",
      pose: this.leg === "pose" ? this.pose : [0, 0, 0, 0, 0, 0],
      options: {
        prelude: PRELUDE.has(this.leg),
        local_input: this.leg === "local-reference",
      },
      supports_parameters_only: true,
      // The two delivery signals exist on the singleton without the opt-in.
      capture_sample: true,
      capture_selected: true,
      capture_refused: !off,
      set_rigid3d_view: !off,
    });
    this.record("armed", {
      shader_mode: "parametersOnly",
      capture_frames: true,
    });
    this.connect();
    if (off) return;
    this.step = PRELUDE.has(this.leg) ? -1 : 0;
    await this.stateChange(this.step, this.step === -1 ? "prelude" : "initial");
  }
  async stateChange(
    step: number,
    cause: string,
    invalid = false,
    // The host writes a row between a state and its picture: the pick.
    after?: () => void,
  ): Promise<void> {
    this.step = step;
    this.version++;
    this.state = expectedWorld(
      step,
      this.leg === "pose" ? this.pose : undefined,
    );
    if (invalid) this.state = { ...this.state, hud: [255, 0, 255, 255] };
    this.record("state", {
      version: this.version,
      cause,
      ...this.state,
      ...meshEvidence(this.state, cause === "invalidate-geometry"),
      ...(cause === "invalidate-camera"
        ? { camera: null, reason: "missing camera" }
        : {}),
      ...(cause === "invalidate-geometry"
        ? { reason: "capture refused view (31)" }
        : {}),
      adapter_result: !invalid,
    });
    after?.();
    const path = await this.pictures.image(this.state);
    this.record("png", { version: this.version, frame: this.frame, path });
  }
  sample(): HostRecord {
    this.frame++;
    return this.record("sample", {
      session_id: "session",
      frame: this.frame,
      version: this.version,
      ...this.state,
      ...meshEvidence(this.state),
    });
  }
  async deliver(
    sample: HostRecord,
    mode: "ready" | "draw" | "accepted" | "malformed" = "ready",
    deliveryFrame = sample.frame,
  ): Promise<ReceiverRecord | undefined> {
    assert(
      sample.frame &&
        sample.version &&
        sample.camera &&
        sample.rear &&
        sample.hud,
    );
    this.frame = Math.max(this.frame, deliveryFrame ?? this.frame);
    deliveryFrame = this.frame;
    const seq = ++this.seq;
    const encoding = seq === 1 ? "full" : "patch";
    this.record("selected", {
      session_id: "session",
      frame: sample.frame,
      version: sample.version,
      connection: this.live.length,
      stream_id: this.stream,
      seq,
    });
    this.connection.records.push({
      frame: deliveryFrame ?? this.frame,
      t_us: ++this.now,
      state: "streaming",
      sent: {
        seq,
        encoding,
        bytes: 100,
        sample_frame: sample.frame,
        delivery_frame: deliveryFrame,
      },
    });
    if (mode === "malformed") return undefined;
    if (this.current)
      this.obs("invalidated", {
        ...this.current,
        next_seq: seq,
        reason: "replacement",
        event: "invalidated",
        ordinal: this.rows.length + 1,
        observer_us: ++this.now,
        end_offset: undefined,
      });
    const picture: Partial<ReceiverRecord> = {
      generation: this.generation,
      session_id: "session",
      stream_id: this.stream,
      seq,
      frame: sample.frame,
      encoding,
      record_sha256: `record-${this.stream}-${seq}`,
      viewport: [WIDTH, HEIGHT],
      camera: sample.camera,
      meshes: [
        ...(sample.front ? [{ color: 1 as const, pose: sample.front }] : []),
        { color: 2, pose: sample.rear },
      ],
    };
    const accepted = this.obs("accepted", picture);
    for (const stage of ["received", "applied"] as const) {
      this.obs("ack_sent", { ...picture, stage, sent_us: this.now });
      this.connection.records.push({
        event: "ack",
        frame: this.frame,
        t_us: ++this.now,
        stream_id: this.stream,
        seq,
        stage,
        credited: false,
        ignored: null,
      });
    }
    if (mode === "accepted") return accepted;
    const png = await this.pictures.image({
      camera: sample.camera,
      front: sample.front ?? null,
      rear: sample.rear,
      hud: sample.hud,
    });
    const draw = this.obs("draw", { ...picture, png });
    if (mode === "draw") return draw;
    this.obs("ack_sent", { ...picture, stage: "submitted", sent_us: this.now });
    this.connection.records.push({
      event: "ack",
      frame: this.frame,
      t_us: ++this.now,
      stream_id: this.stream,
      seq,
      stage: "submitted",
      credited: true,
      ignored: null,
    });
    this.current = this.obs("ready", { ...picture, png });
    return this.current;
  }
  // The driver judges a picture once for each step, at the offset of its row.
  private consider(ready: ReceiverRecord, step: number): void {
    if (
      this.driver.some(
        (r) =>
          r.event === "consider" &&
          r.step === step &&
          r.journal_offset === ready.end_offset,
      )
    )
      return;
    this.driverEvent("consider", {
      ready: this.ref(ready),
      step,
      journal_offset: ready.end_offset,
      png_sha256: this.pictures.hash(required(ready.png)),
      verdict: "pass",
    });
  }
  private track(
    kind: DriverRecord["kind"],
    position?: [number, number],
    ready?: ReceiverRecord,
  ): void {
    assert(kind);
    const source = 1,
      epoch = 19,
      seq = ++this.inputSeq,
      source_ordinal = ++this.sourceOrdinal;
    if (ready && kind !== "up") this.consider(ready, this.step);
    this.driverEvent("send", {
      kind,
      seq,
      epoch,
      position,
      step: kind === "up" ? this.step - 1 : this.step,
      ready: ready ? this.ref(ready) : undefined,
    });
    // In this transcript the injector callback runs first, as in the host.
    this.record("track_received", {
      source,
      source_ordinal,
      bytes: 80,
      result: "",
    });
    this.record("track_message", { source, source_ordinal, kind, epoch, seq });
  }
  async gesture(step: number): Promise<void> {
    let ready = this.current;
    assert(ready);
    const point: [number, number] = [...CLICK_POINTS[step]];
    if (this.leg === "center-stuck" && step === 2) point[0] = 320;
    if (this.leg !== "local-reference" && this.inputSeq < 0) {
      this.record("track_opened", { source: 1 });
      this.consider(ready, this.step);
      this.track("hello");
    }
    if (this.leg !== "local-reference") this.track("move", point, ready);
    this.record("ingress", {
      kind: "move",
      button: 0,
      pressed: false,
      position: point,
    });
    if (this.leg !== "local-reference") this.track("down", point, ready);
    this.record("ingress", {
      kind: "down",
      button: 1,
      pressed: true,
      position: point,
    });
    if (this.overlapPress && step === 0) {
      // The release then names the newer picture, so only the overlap is wrong.
      await this.deliver(this.sample());
      ready = required(this.current);
      this.track("down", point, ready);
    }
    await this.stateChange(step + 1, "pick", false, () =>
      this.record("pick", {
        recipient: step === 1 ? "rear" : "front",
        button: 1,
        pressed: true,
        position: point,
        transition: this.version,
      }),
    );
    if (this.leg !== "local-reference") this.track("up", point, ready);
    this.record("ingress", {
      kind: "up",
      button: 1,
      pressed: false,
      position: point,
    });
    this.frame++;
    this.record("closed", {
      neutral: true,
      release_seen: true,
      flushed: true,
      deferred: true,
      post_draw: true,
      ok: true,
    });
    await this.deliver(this.sample());
  }
  drained(): void {
    this.frame++;
    this.record("drained", {
      neutral: true,
      flushed: true,
      deferred: true,
      post_draw: true,
      ok: true,
    });
  }
  async invalidRegistration(): Promise<void> {
    assert(this.current);
    // Pause consumes the picture shown after gesture one.
    this.consider(this.current, 1);
    this.driverEvent("paused", { ready: this.ref(this.current), step: 1 });
    await this.stateChange(
      1,
      this.leg === "invalid-camera"
        ? "invalidate-camera"
        : "invalidate-geometry",
      true,
    );
    const invalidate = required(
      this.host.find((r) => r.cause?.startsWith("invalidate-")),
    );
    const refusalReason =
      this.leg === "invalid-camera"
        ? "missing camera"
        : "capture refused view (31)";
    const refusedWorld = {
      ...this.state,
      ...meshEvidence(this.state, this.leg === "invalid-geometry"),
      camera: invalidate.camera,
      adapter_reason: refusalReason,
    };
    for (let i = 0; i < 30; i++)
      this.record("refused", {
        ...refusedWorld,
        session_id: "session",
        frame: ++this.frame,
        reason: "rigid3d-invalid-view",
      });
    await this.stateChange(1, "restore", true);
    this.record("refused", {
      ...this.state,
      ...meshEvidence(this.state),
      adapter_reason: refusalReason,
      session_id: "session",
      frame: ++this.frame,
      reason: "rigid3d-invalid-view",
    });
    await this.stateChange(1, "register");
    const sample = this.sample();
    this.driverEvent("resumed", { step: 1 });
    await this.deliver(sample);
    await this.deliver(this.sample());
  }
  end(): void {
    this.record("end", { reason: "disarmed" });
    this.connection.records.push({
      event: "end",
      frame: this.frame,
      t_us: ++this.now,
      reason: "disarm",
    });
    if (this.current) {
      this.obs("end_read", {
        ...this.current,
        event: "end_read",
        ordinal: this.rows.length + 1,
        observer_us: ++this.now,
        end_offset: undefined,
      });
      this.obs("invalidated", {
        ...this.current,
        event: "invalidated",
        ordinal: this.rows.length + 1,
        observer_us: ++this.now,
        reason: "end",
        end_offset: undefined,
      });
    }
  }
  async run(): Promise<Transcript> {
    await this.start();
    if (this.leg === "unarmed-peer") {
      this.connection.records = this.connection.records.filter(
        (r) => r.event !== "hello",
      );
      this.connection.records.push(
        {
          event: "error",
          frame: this.frame,
          t_us: ++this.now,
          reason: "protocol",
          detail: 'bad control message: unknown key "rigid3d" for type hello',
        },
        {
          event: "close",
          frame: this.frame,
          t_us: ++this.now,
          code: 1002,
          closed_by: "host",
          reason: "protocol",
        },
      );
      this.rows.splice(
        this.rows.findIndex((row) => row.event === "session"),
        1,
      );
      this.obs("invalidated", {
        generation: 1,
        session_id: null as unknown as string,
        stream_id: "",
        reason: "host-error",
        detail: "protocol: the host closed with 1002",
      });
      this.rows.forEach((row, index) => {
        row.ordinal = index + 1;
      });
      this.record("end", { reason: "disarmed" });
      return this.transcript();
    }
    const first = this.sample();
    if (PRELUDE.has(this.leg)) {
      if (this.leg !== "delay") await this.deliver(first);
      await this.stateChange(0, "initial");
      const initial = this.sample();
      if (this.leg === "delay")
        await this.deliver(first, "ready", initial.frame! + 1);
      if (FAULT.has(this.leg)) {
        await this.fault(initial);
        return this.transcript();
      }
      await this.deliver(initial);
    } else await this.deliver(first);
    if (this.leg === "no-send" || this.leg === "pose") {
      assert(this.current);
      this.driverEvent(this.leg === "pose" ? "observed" : "consider", {
        ready: this.ref(this.current),
        step: 0,
        png_sha256: this.pictures.hash(this.current.png!),
        verdict: "pass",
      });
      // Only the no-send plan names the picture that completed it.
      this.driverEvent("complete", {
        step: 0,
        count: 0,
        ...(this.leg === "no-send" ? { ready: this.ref(this.current) } : {}),
      });
      if (this.leg === "no-send")
        for (let i = 0; i < 12; i++) await this.deliver(this.sample());
      this.drained();
      this.end();
      return this.transcript();
    }
    for (let step = 0; step < 3; step++) {
      await this.gesture(step);
      for (let i = 0; i < (this.waits[step] ?? 0); i++)
        await this.deliver(this.sample());
      if (
        step === 0 &&
        (this.leg === "invalid-camera" || this.leg === "invalid-geometry")
      )
        await this.invalidRegistration();
    }
    if (this.leg !== "local-reference") {
      this.consider(required(this.current), 3);
      this.track("bye");
    }
    this.driverEvent("complete", {
      // The observe plan, which the local reference runs, takes no step.
      step: this.leg === "local-reference" ? 0 : CLICK_POINTS.length,
      count: this.driver.filter((r) => r.event === "send").length,
    });
    this.drained();
    if (this.leg === "direct" || this.leg === "live") {
      assert(this.current);
      if (this.leg === "live")
        this.obs("invalidated", {
          ...this.current,
          event: "invalidated",
          ordinal: this.rows.length + 1,
          observer_us: ++this.now,
          reason: "disconnect",
          end_offset: undefined,
        });
      this.connection.records.push({
        event: "close",
        frame: this.frame,
        t_us: ++this.now,
        closed_by: "receiver",
        code: 1006,
        reason: "peer closed",
      });
      const firstStream = this.stream;
      const cutSeq = this.seq;
      this.connect(true);
      await this.deliver(this.sample());
      if (this.leg === "live")
        this.relay.push(
          { event: "cut-armed", ordinal: 1, t_us: ++this.now },
          {
            event: "frame",
            ordinal: 1,
            t_us: ++this.now,
            direction: "receiver-to-host",
            side: "forwarded",
            stream_id: firstStream,
            seq: cutSeq,
            stage: "submitted",
          },
          {
            event: "cut",
            ordinal: 2,
            t_us: ++this.now,
            seq: cutSeq,
            reason: "cut-file",
          },
          {
            event: "frame",
            ordinal: 3,
            t_us: ++this.now,
            direction: "host-to-receiver",
            side: "forwarded",
            record: "transaction",
            seq: 1,
          },
          {
            event: "frame",
            ordinal: 4,
            t_us: ++this.now,
            direction: "receiver-to-host",
            side: "forwarded",
            stream_id: this.stream,
            seq: 1,
            stage: "submitted",
          },
        );
      if (this.leg === "direct")
        this.driver2.push({
          event: "complete",
          ordinal: 1,
          step: 0,
          count: 0,
          journal_offset: this.receiver2.at(-1)?.end_offset,
        });
    }
    this.end();
    return this.transcript();
  }
  async fault(initial: HostRecord): Promise<void> {
    const late = this.leg === "late-ack-close" || this.leg === "late-ack-end";
    let pending: ReceiverRecord | undefined;
    if (this.leg !== "fault-disconnect")
      pending = await this.deliver(
        initial,
        this.leg === "fault-malformed"
          ? "malformed"
          : this.leg === "fault-draw"
            ? "accepted"
            : "draw",
      );
    if (this.leg === "fault-malformed") {
      for (const [seq, side, sha256] of [
        [1, "received", "transaction-1"],
        [1, "forwarded", "transaction-1"],
        [2, "received", "transaction-2"],
        [2, "marker", ""],
        [2, "forwarded", "changed-transaction-2"],
      ] as const) {
        const common = {
          ordinal: this.relay.length + 1,
          t_us: ++this.now,
        };
        this.relay.push(
          side === "marker"
            ? { ...common, event: "fault", kind: "malformed", transaction: 2 }
            : {
                ...common,
                event: "frame",
                direction: "host-to-receiver",
                side,
                opcode: 2,
                record: "transaction",
                seq,
                length: 100,
                sha256,
              },
        );
      }
      for (const side of ["received", "forwarded"] as const)
        this.relay.push({
          event: "frame",
          ordinal: this.relay.length + 1,
          t_us: ++this.now,
          direction: "receiver-to-host",
          side,
          opcode: 8,
          length: 2,
          sha256: "close",
          close_code: 1000,
        });
    }
    if (this.leg === "fault-disconnect") {
      const drop = {
        event: "fault",
        ordinal: 2,
        t_us: ++this.now,
        kind: "drop" as const,
        submitted: 1,
      };
      this.relay.push(
        {
          event: "frame",
          ordinal: 1,
          t_us: drop.t_us - 1,
          direction: "receiver-to-host",
          side: "forwarded",
          stream_id: this.stream,
          seq: 1,
          stage: "submitted",
        },
        drop,
      );
    }
    if (late) {
      assert(pending);
      const waiting = this.obs("submit_waiting", {
        ...pending,
        event: "submit_waiting",
        ordinal: this.rows.length + 1,
        observer_us: ++this.now,
        end_offset: undefined,
        queued_us: this.now,
        buffered: 80,
        filler_frames: 4,
        filler_wire_bytes: 65568,
      });
      const prefix = {
        event: "submit_prefix",
        ordinal: this.relay.length + 1,
        t_us: ++this.now,
        bytes_read: 65592,
        filler_wire_bytes: 65568,
        ack_prefix_bytes: 24,
        ack_frame_bytes: 86,
        complete_filler_frames: 4,
      };
      this.relay.push(prefix);
      const endTime = ++this.now;
      this.connection.records.push({
        event: "end",
        frame: this.frame,
        t_us: endTime,
        reason: "disarm",
      });
      for (const side of ["received", "forwarded"] as const)
        this.relay.push({
          event: "frame",
          ordinal: this.relay.length + 1,
          t_us: ++this.now,
          direction: "host-to-receiver",
          side,
          record: "end",
          opcode: 2,
          sha256: "end-hash",
          length: 20,
        });
      if (this.leg === "late-ack-close")
        this.relay.push({
          event: "frame",
          ordinal: this.relay.length + 1,
          t_us: ++this.now,
          direction: "host-to-receiver",
          side: "forwarded",
          opcode: 8,
          relay_made: true,
          close_code: 1000,
        });
      this.relay.push({
        event: "resume",
        ordinal: this.relay.length + 1,
        t_us: ++this.now,
      });
      // The receiver polls before it records the outcome, and its deadline runs
      // from the queue time.
      const enteredUs = ++this.now;
      const returnedUs = ++this.now;
      const poll = () =>
        this.obs("submit_race_poll", {
          ...pending,
          event: "submit_race_poll",
          ordinal: this.rows.length + 1,
          observer_us: ++this.now,
          end_offset: undefined,
          open: this.leg === "late-ack-end",
          packets: this.leg === "late-ack-end" ? 1 : 0,
          // Nothing is queued or polled between the waiting row and this poll.
          buffered_before: required(waiting.buffered),
          buffered_after: 0,
          entered_us: enteredUs,
          returned_us: returnedUs,
          deadline_us: required(waiting.queued_us) + 5_000_000,
        });
      if (this.leg === "late-ack-close") poll();
      const outcome =
        this.leg === "late-ack-end" ? "ack_sent" : "submit_unresolved";
      this.obs(outcome, {
        ...pending,
        event: outcome,
        ordinal: this.rows.length + 1,
        observer_us: ++this.now,
        end_offset: undefined,
        ...(outcome === "ack_sent"
          ? { stage: "submitted" as const, sent_us: this.now }
          : { socket_state: 3 }),
      });
      if (this.leg === "late-ack-end") poll();
      if (this.leg === "late-ack-end")
        this.obs("end_read", {
          ...pending,
          event: "end_read",
          ordinal: this.rows.length + 1,
          observer_us: ++this.now,
          end_offset: undefined,
        });
      for (const side of ["received", "forwarded"] as const)
        this.relay.push({
          event: "frame",
          ordinal: this.relay.length + 1,
          t_us: ++this.now,
          direction: "receiver-to-host",
          side,
          opcode: 1,
          length: 80,
          sha256: "ack-hash",
          stage: "submitted",
          stream_id: this.stream,
          seq: 2,
        });
      this.connection.records.push({
        event: "ack",
        frame: this.frame,
        t_us: ++this.now,
        stream_id: this.stream,
        seq: 2,
        stage: "submitted",
        credited: false,
        ignored: "closing",
      });
      this.connection.acks_ignored = 1;
    }
    const reason =
      this.leg === "fault-submit"
        ? "rigid3d-send"
        : this.leg === "fault-draw"
          ? "rigid3d-draw"
          : this.leg === "fault-malformed"
            ? "rigid3d-world"
            : this.leg === "late-ack-end"
              ? "end"
              : "disconnect";
    const current = pending ?? this.current;
    this.obs("invalidated", {
      ...(current ?? {}),
      stream_id: this.stream,
      generation: this.generation,
      event: "invalidated",
      ordinal: this.rows.length + 1,
      observer_us: ++this.now,
      end_offset: undefined,
      reason,
      ...(this.leg === "fault-submit"
        ? { detail: "submitted ACK: Connection error" }
        : this.leg === "fault-draw"
          ? { detail: "injected readback failure" }
          : {}),
      // A drained submit that finds the end read was sent, so it did not fail.
      ...(this.leg === "late-ack-end" ? {} : { failed_seq: this.seq }),
    });
    this.driverEvent("stopped", {
      reason:
        this.leg === "late-ack-close"
          ? "submit_unresolved"
          : this.leg === "late-ack-end"
            ? "end_read"
            : reason,
      count: 0,
    });
    this.drained();
    this.record("end", { reason: "disarmed" });
  }
  private relayEvidence(): RelayRecord[] {
    if (this.leg === "direct" || this.leg === "pose") return [];
    const rows: RelayRecord[] = [];
    const addPair = (row: RelayRecord) => {
      rows.push({ ...row, side: "received" }, { ...row, side: "forwarded" });
    };
    if (!this.live[0].records.some((r) => r.sent)) {
      const t_us = (this.relay[0]?.t_us ?? this.now) - 2;
      addPair({
        event: "frame",
        ordinal: 0,
        t_us,
        direction: "host-to-receiver",
        opcode: 8,
        length: 2,
        close_code: 1002,
        sha256: "close",
      });
    }
    for (const row of this.relay) {
      if (row.event !== "frame") {
        rows.push(row);
        continue;
      }
      const complete: RelayRecord = {
        opcode: row.stage ? 1 : 2,
        length: row.relay_made ? 2 : row.stage ? 80 : 100,
        sha256: row.record ?? row.stage ?? "close",
        ...row,
      };
      if (
        !complete.relay_made &&
        complete.side === "forwarded" &&
        !rows.some(
          (r) =>
            r.event === "frame" &&
            r.side === "received" &&
            r.direction === complete.direction &&
            r.seq === complete.seq &&
            r.stage === complete.stage &&
            r.record === complete.record &&
            r.opcode === complete.opcode &&
            r.close_code === complete.close_code,
        )
      )
        rows.push({ ...complete, side: "received" });
      rows.push(complete);
    }
    // A transaction pair for every host send, in send order and in its own
    // connection's part of the journal. Each cut marker ends one part.
    let start = 0;
    for (const connection of this.live) {
      const cut = rows.findIndex((r, i) => i >= start && r.event === "cut");
      let end = cut < 0 ? rows.length : cut;
      let after = start;
      for (const { sent } of connection.records) {
        if (!sent) continue;
        const found = rows.findIndex(
          (r, i) =>
            i >= start &&
            i < end &&
            r.side === "forwarded" &&
            r.record === "transaction" &&
            r.seq === sent.seq,
        );
        if (found >= 0) {
          after = found + 1;
          continue;
        }
        const row: RelayRecord = {
          event: "frame",
          ordinal: 0,
          t_us: rows[after - 1]?.t_us ?? (rows[after]?.t_us ?? this.now) - 2,
          direction: "host-to-receiver",
          opcode: 2,
          record: "transaction",
          seq: sent.seq,
          length: sent.bytes,
          sha256: "transaction",
        };
        rows.splice(
          after,
          0,
          { ...row, side: "received" },
          { ...row, side: "forwarded" },
        );
        after += 2;
        end += 2;
      }
      // The relay reads the end of a stream like any other host frame. The
      // late-ACK legs write theirs where they happen.
      const ends = rows.some(
        (r, i) => i >= start && i < end && r.record === "end",
      );
      if (connection.records.some((r) => r.event === "end") && !ends) {
        const row: RelayRecord = {
          event: "frame",
          ordinal: 0,
          t_us: rows[after - 1]?.t_us ?? (rows[after]?.t_us ?? this.now) - 2,
          direction: "host-to-receiver",
          opcode: 2,
          record: "end",
          length: 20,
          sha256: "end-hash",
        };
        rows.splice(
          after,
          0,
          { ...row, side: "received" },
          { ...row, side: "forwarded" },
        );
        end += 2;
      }
      // Every ACK the receiver recorded on this connection, where the relay
      // read it: after the frame it answers and the ACK before it.
      const stream = connection.records.find(
        (r) => r.event === "open",
      )?.stream_id;
      let next = start;
      for (const row of this.receiver) {
        if (row.stream_id !== stream) continue;
        const stage =
          row.event === "ack_sent"
            ? row.stage
            : row.event === "submit_unresolved"
              ? ("submitted" as const)
              : undefined;
        if (!stage) continue;
        let found = rows.findIndex(
          (r, i) =>
            i >= start &&
            i < end &&
            r.side === "forwarded" &&
            r.direction === "receiver-to-host" &&
            r.seq === row.seq &&
            r.stage === stage,
        );
        if (found < 0) {
          const answered = rows.findIndex(
            (r, i) =>
              i >= start &&
              i < end &&
              r.side === "forwarded" &&
              r.record === "transaction" &&
              r.seq === row.seq,
          );
          found = Math.max(next, answered + 1);
          const ack: RelayRecord = {
            event: "frame",
            ordinal: 0,
            t_us: rows[found - 1]?.t_us ?? required(rows[found]).t_us - 1,
            direction: "receiver-to-host",
            opcode: 1,
            length: 80,
            sha256: `ack-${stage}-${row.seq}`,
            stream_id: stream,
            seq: row.seq,
            stage,
          };
          rows.splice(
            found,
            0,
            { ...ack, side: "received" },
            { ...ack, side: "forwarded" },
          );
          found++;
          end += 2;
        }
        next = found + 1;
      }
      if (cut < 0) break;
      start = end + 1;
    }
    return rows.map((row, i) => ({ ...row, ordinal: i + 1 }));
  }
  transcript(): Transcript {
    for (const connection of this.live) {
      let close = connection.records.find((row) => row.event === "close");
      if (!close) {
        // The receiver's own close frame carries 1000 and its reason. A socket
        // that only drops is what the host names "peer closed", with 1006.
        const spoken = {
          "late-ack-close": "",
          "late-ack-end": "end seen",
          "fault-draw": "replay-failure",
          "fault-malformed": "replay-failure",
          "fault-submit": "replay submit send failure",
        }[this.leg as string];
        close = {
          event: "close",
          frame: required(connection.records.at(-1)).frame,
          t_us: ++this.now,
          code: spoken === undefined ? 1006 : 1000,
          closed_by: "receiver",
          reason: spoken ?? "peer closed",
        };
        connection.records.push(close);
      }
      connection.summaryClose = {
        code: close.code,
        closedBy: close.closed_by,
        reason: close.reason,
      };
    }
    const relay = this.relayEvidence();
    return {
      host: this.host,
      receiver: this.receiver,
      ...(this.receiver2.length ? { receiver2: this.receiver2 } : {}),
      driver: this.driver,
      ...(this.driver2.length ? { driver2: this.driver2 } : {}),
      live: this.live,
      ...(relay.length ? { relay } : {}),
      readPicture: this.pictures.read,
    };
  }
}

function copy(transcript: Transcript): Transcript {
  const { readPicture, relayedLive, ...data } = transcript;
  return { ...structuredClone(data), readPicture, relayedLive };
}
function required<T>(value: T | undefined): T {
  assert(value !== undefined);
  return value;
}

/**
 * Pose cameras that put a quad's edge next to the picture border. Each picture
 * stands for every host or every receiver picture of the pose leg's one state.
 */
async function borderCases(pictures: Pictures, scores: PictureScoreCache) {
  // The camera that draws the rear quad's edge at a given screen coordinate.
  // Beside x = 4.7 the front quad is off screen.
  const bottomAt = (y: number, roll = 0): CameraArgument => [
    4.7,
    (y - 180) / 45 - 2,
    0,
    0,
    0,
    roll,
  ];
  const topAt = (y: number): CameraArgument => [
    4.7,
    2 + (y - 180) / 45,
    0,
    0,
    0,
    0,
  ];
  const leftAt = (x: number): CameraArgument => [
    (320 - x) / 45 - 2,
    0,
    0,
    0,
    0,
    0,
  ];
  const rightAt = (x: number): CameraArgument => [
    2 - (x - 320) / 45,
    0,
    0,
    0,
    0,
    0,
  ];
  // Here the front quad's top edge is at y = 359.45, over the rear quad.
  const frontSliver: CameraArgument = [0, 0.5 + 179.45 / 90, 0, 0, 0, 0];

  type Draw = (world: WorldValues) => Uint8Array;
  const right: Draw = (world) => modelRgba(makeModel(world));
  const from = (camera: CameraArgument): Draw => {
    return () => right(expectedWorld(0, camera));
  };
  const without = (quad: "front" | "rear"): Draw => {
    return (world) => right({ ...world, [quad]: null } as WorldValues);
  };
  const fill = (
    data: Uint8Array,
    [x0, y0, x1, y1]: number[],
    rgb: number[],
    where: (x: number, y: number) => boolean = () => true,
  ) => {
    for (let y = y0; y < y1; y++)
      for (let x = x0; x < x1; x++)
        if (where(x, y)) data.set([...rgb, 255], (y * WIDTH + x) * 4);
  };
  // Draw the color change of one rear edge at a whole pixel row or column.
  const change = (
    edge: "bottom" | "left" | "right",
    at: number,
  ): ((world: WorldValues) => Uint8Array) => {
    return (world) => {
      const model = makeModel(world);
      const data = modelRgba(model);
      const rear = (x: number, y: number) => model.pixels[y * WIDTH + x] === 2;
      if (edge === "bottom")
        fill(data, [0, at, WIDTH, HEIGHT], [0, 0, 0], (x) => rear(x, at - 10));
      else if (edge === "left")
        fill(data, [0, 0, at, HEIGHT], [0, 0, 0], (_, y) => rear(at + 10, y));
      else
        fill(data, [at, 0, WIDTH, HEIGHT], [0, 0, 0], (_, y) =>
          rear(at - 10, y),
        );
      return data;
    };
  };

  const match = /pictures match interiors and visible edges/;
  const mismatch = /mismatches/;
  // Only the edge check can see these.
  const edgesOnly = /"interior":0,"edges":[1-9]\d*,/;
  const openFront = /the front quad shows only within 2 pixels/;
  const openRear = /the rear quad shows only within 2 pixels/;
  const cases: [string, CameraArgument, Draw, Verdict, RegExp][] = [
    ["edge shifted out", bottomAt(359.4), from(bottomAt(359.9)), "pass", match],
    [
      "edge crossing at a small angle",
      [4.7, 2.03, 0, 0, 0, 0.5],
      from([4.7, 2.03 + 0.5 / 45, 0, 0, 0, 0.5]),
      "pass",
      match,
    ],
    ["left edge shifted out", leftAt(0.6), from(leftAt(0.1)), "pass", match],
    [
      "right edge shifted out",
      rightAt(639.4),
      from(rightAt(639.9)),
      "pass",
      match,
    ],
    [
      "edge shifted in",
      bottomAt(359.4),
      change("bottom", 356),
      "fail",
      mismatch,
    ],
    ["left edge shifted in", leftAt(0.6), change("left", 4), "fail", mismatch],
    [
      "right edge shifted in",
      rightAt(639.4),
      change("right", 636),
      "fail",
      mismatch,
    ],
    [
      "shift past the border shows the wrong side",
      bottomAt(358.2),
      change("bottom", 356),
      "fail",
      edgesOnly,
    ],
    [
      "edge too far in to leave the picture",
      bottomAt(357.3),
      change("bottom", 355),
      "fail",
      edgesOnly,
    ],
    [
      "left shift past the border shows the wrong side",
      leftAt(1.8),
      change("left", 4),
      "fail",
      edgesOnly,
    ],
    [
      "right shift past the border shows the wrong side",
      rightAt(638.2),
      change("right", 636),
      "fail",
      edgesOnly,
    ],
    [
      "interior edge shifted",
      bottomAt(300.3),
      change("bottom", 298),
      "fail",
      edgesOnly,
    ],
    ["half a pixel of rear", topAt(359.45), right, "unknown", openRear],
    [
      "half a pixel missing",
      topAt(359.45),
      without("rear"),
      "unknown",
      openRear,
    ],
    ["rear between centers", topAt(359.6), right, "unknown", openRear],
    ["2.2 pixels of rear", topAt(357.8), right, "unknown", openRear],
    // Every permitted shift leaves the last row of this quad visible, so the
    // picture without it is refused; the right one stays unknown because the
    // quad lies in the band where one is not judged.
    ["2.2 pixels missing", topAt(357.8), without("rear"), "fail", edgesOnly],
    ["half a pixel of front", frontSliver, right, "unknown", openFront],
    [
      "half a pixel of front missing",
      frontSliver,
      without("front"),
      "unknown",
      openFront,
    ],
    [
      "open front with an interior fault",
      frontSliver,
      (world) => {
        const data = right(world);
        fill(data, [245, 245, 256, 256], [0, 0, 0]);
        return data;
      },
      "fail",
      mismatch,
    ],
    [
      // The rear quad's top edge, at y = 202.2, drawn at y = 200.
      "open front with an edge fault",
      frontSliver,
      (world) => {
        const data = right(world);
        fill(data, [240, 200, 270, 202], [0, 0, 255]);
        return data;
      },
      "fail",
      edgesOnly,
    ],
    ["3 pixels of rear", topAt(357), right, "pass", match],
    ["3 pixels missing", topAt(357), without("rear"), "fail", mismatch],
    ["4 pixels of rear", topAt(356), right, "pass", match],
    ["4 pixels missing", topAt(356), without("rear"), "fail", mismatch],
  ];

  const built = new Map<string, Transcript>();
  let count = 0;
  for (const [name, camera, draw, verdict, reason] of cases) {
    const label = `border: ${name}`;
    if (!selected(label)) continue;
    const key = JSON.stringify(camera);
    const base =
      built.get(key) ?? (await new Builder("pose", pictures, camera).run());
    built.set(key, base);
    const path = await pictures.save(draw(expectedWorld(0, camera)));
    await focusedCheck(label, async () => {
      for (const side of ["host", "receiver"] as const) {
        const t = copy(base);
        if (side === "host") {
          for (const row of t.host) if (row.event === "png") row.path = path;
        } else {
          for (const row of t.receiver) if (row.png) row.png = path;
          for (const row of t.driver)
            if (row.png_sha256) row.png_sha256 = pictures.hash(path);
        }
        const report = await checkLeg("pose", t, scores);
        const checked = required(
          report.checks.find((c) => c.name === `${side}-pixels`),
        );
        const context = `${label} ${side}: ${JSON.stringify(report.checks.filter((c) => c.verdict !== "pass"))}`;
        assert.equal(checked.verdict, verdict, context);
        assert.match(checked.reason, reason, context);
        assert.equal(report.verdict, verdict, context);
        if (focus) console.log(`${label} ${side}: ${checked.reason}`);
      }
      count++;
    });
  }
  console.log(`${count} border picture cases passed`);
}

/** The leg's own folders name its receivers; the folders above it do not. */
async function receiverFolderCases(
  baseline: Map<Leg, Transcript>,
  directory: string,
) {
  for (const leg of ["pose", "direct"] as const) {
    const label = `receiver-folder: ${leg} leg below receiver-2`;
    if (!selected(label)) continue;
    const transcript = required(baseline.get(leg));
    const root = join(directory, `below-${leg}`, "receiver-2", leg);
    const receivers = [
      ["receiver", transcript.receiver],
      ...(leg === "direct"
        ? ([["receiver-2", required(transcript.receiver2)]] as const)
        : []),
    ] as const;
    for (const [folder, rows] of receivers) {
      await mkdir(join(root, folder), { recursive: true });
      await writeFile(
        join(root, folder, "observations.jsonl"),
        rows.map(({ png, ...row }) => `${JSON.stringify(row)}\n`).join(""),
      );
    }
    const loaded = await readLeg(root, leg);
    const runs = (rows: ReceiverRecord[] | undefined) =>
      rows && [...new Set(rows.map((r) => r.run))];
    await focusedCheck(label, () => {
      assert.deepEqual(
        [runs(loaded.receiver), runs(loaded.receiver2)],
        [["receiver"], leg === "direct" ? ["receiver-2"] : undefined],
        label,
      );
    });
    console.log(`read ${label}`);
  }
}

/**
 * A transaction the receiver never took: the host sampled a newer frame, sent
 * it on the connection and journaled the selection. Returns the added rows.
 */
function unacceptedSend(t: Transcript, connectionIndex: number) {
  const records = t.live[connectionIndex].records;
  const stream = required(records.find((r) => r.event === "open")?.stream_id);
  const prior = required(
    t.host
      .filter((r) => r.event === "selected" && r.stream_id === stream)
      .at(-1),
  );
  const seq = required(prior.seq) + 1;
  const last = required(t.host.filter((r) => r.event === "sample").at(-1));
  const state = required(t.host.filter((r) => r.event === "state").at(-1));
  const frame = 1 + Math.max(...t.host.map((r) => r.process_frame));
  const end = t.host.findIndex((r) => r.event === "end");
  assert(end >= 0);
  const { us } = t.host[end];
  const at = { process_frame: frame, physics_frame: frame, us };
  const { camera, front, rear, front_mesh, rear_mesh, hud } = state;
  const sample: HostRecord = {
    ...last,
    ...{ camera, front, rear, front_mesh, rear_mesh, hud },
    ...at,
    version: state.version,
    frame,
  };
  const selection: HostRecord = {
    ...prior,
    ...at,
    version: state.version,
    frame,
    seq,
  };
  t.host.splice(end, 0, sample, selection);
  for (const row of t.host.slice(end + 2)) Object.assign(row, at);
  t.host.forEach((r, i) => {
    r.ordinal = i + 1;
  });
  const index = records.findIndex(
    (r) => r.event === "end" || r.event === "close",
  );
  const before = required(records[index - 1]);
  const delivery = Math.max(before.frame, frame);
  const send = {
    frame: delivery,
    t_us: (before.t_us + records[index].t_us) / 2,
    state: "streaming",
    sent: {
      seq,
      encoding: "patch",
      bytes: 100,
      sample_frame: frame,
      delivery_frame: delivery,
    },
  };
  for (const row of records.slice(index))
    row.frame = Math.max(row.frame, delivery);
  records.splice(index, 0, send);
  return { sample, selection, send, records };
}

/**
 * What a whole leg has to hold beyond its single rows: the host's state
 * history, the capture's picture numbers, the input track, the connections and
 * the PNG names, one rule a control. The baselines are the right neighbours.
 */
async function historyControls(
  baseline: Map<Leg, Transcript>,
  scores: PictureScoreCache,
  directory: string,
): Promise<number> {
  let passed = 0;
  async function control(
    label: string,
    leg: Leg,
    name: string,
    change: (t: Transcript) => void,
    verdict: Verdict,
    reason: RegExp,
    overall = verdict,
  ): Promise<void> {
    if (!selected(label)) return;
    const transcript = copy(required(baseline.get(leg)));
    change(transcript);
    const report = await checkLeg(leg, transcript, scores);
    const checked = report.checks.find((c) => c.name === name);
    const failures = focusedFailures.length;
    await focusedCheck(label, () => {
      const found = JSON.stringify(
        report.checks.filter((c) => c.verdict !== "pass"),
      );
      assert.equal(checked?.verdict, verdict, `${label}: ${found}`);
      assert.equal(report.verdict, overall, `${label}: ${found}`);
      assertReason(report, name, reason, label);
    });
    if (focusedFailures.length !== failures) return;
    passed++;
    console.log(`${verdict} ${label} -> ${name}: ${checked?.reason}`);
  }
  const states = (t: Transcript) => t.host.filter((r) => r.event === "state");
  const renumber = (t: Transcript) => {
    t.host.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  };
  // Copies of state rows and their pictures as further versions, written
  // before the row at `index`. Rows from there on move up to later versions.
  const repeat = (
    t: Transcript,
    index: number,
    rows: HostRecord[],
    cause?: string,
  ) => {
    const neighbour = required(t.host[index]);
    const { process_frame, physics_frame, us } = neighbour;
    const before = t.host.slice(0, index).filter((r) => r.event === "state");
    let version = required(before.at(-1)?.version);
    const added = rows.flatMap((row) => {
      const png = required(
        t.host.find((r) => r.event === "png" && r.version === row.version),
      );
      version++;
      return [
        { ...row, ...(cause ? { cause } : {}) },
        { ...png, frame: process_frame },
      ].map((r) => ({ ...r, version, process_frame, physics_frame, us }));
    });
    for (const row of t.host.slice(index)) {
      if (row.version !== undefined) row.version += rows.length;
      if (row.event === "pick" && typeof row.transition === "number")
        row.transition += rows.length;
    }
    t.host.splice(index, 0, ...added);
    renumber(t);
  };

  await control(
    "history: a state with a cause the leg does not write",
    "live",
    "transitions",
    (t) => {
      required(states(t).find((r) => r.cause === "pick")).cause = "advance";
    },
    "fail",
    /^unlisted state 2, cause advance$/,
  );
  for (const [leg, cause] of [
    ["live", "register"],
    ["pose", "restore"],
    ["invalid-camera", "register"],
    ["invalid-geometry", "restore"],
  ] as const)
    await control(
      `history: ${leg} extra ${cause}`,
      leg,
      "transitions",
      (t) => {
        const end = t.host.findIndex((r) => r.event === "end");
        repeat(t, end, [required(states(t).at(-1))], cause);
      },
      "fail",
      new RegExp(`^unlisted state \\d+, cause ${cause}$`),
    );
  for (const leg of ["invalid-camera", "invalid-geometry"] as const)
    await control(
      `history: ${leg} second invalidation window`,
      leg,
      "transitions",
      (t) => {
        const window = states(t).filter((r) =>
          /^(invalidate-|restore|register)/.test(required(r.cause)),
        );
        assert.equal(window.length, 3);
        // The second window stands before the next pick, as the first one did.
        const register = window[2];
        const next = t.host.findIndex(
          (r) => r.event === "state" && r.ordinal > register.ordinal,
        );
        assert(next >= 0);
        repeat(t, next, window);
      },
      "fail",
      /^unlisted state 6, cause invalidate-(camera|geometry)$/,
    );
  await control(
    "history: the unarmed host registers a view",
    "unarmed-peer",
    "refusal",
    (t) => {
      const end = t.host.findIndex((r) => r.event === "end");
      const { process_frame, physics_frame, us } = t.host[end];
      t.host.splice(end, 0, {
        event: "state",
        ordinal: 0,
        process_frame,
        physics_frame,
        us,
        version: 1,
        cause: "initial",
        ...expectedWorld(0),
        ...meshEvidence(expectedWorld(0)),
      });
      renumber(t);
    },
    "fail",
    /^unarmed host registered a view$/,
  );
  // The relay drops the connection before the initial state's picture, so no
  // other row of this journal needs that state.
  await control(
    "history: a fault leg that ends before its initial state",
    "fault-disconnect",
    "sample-join",
    (t) => {
      const initial = t.host.findIndex((r) => r.cause === "initial");
      assert(initial >= 0);
      t.host = t.host.filter((r, i) => i < initial || r.event === "end");
      renumber(t);
    },
    "unknown",
    /^missing host state initial$/,
  );

  const picture = "live-delivery";
  await control(
    "history: a picture number that was never sent",
    "live",
    picture,
    (t) => {
      const added = unacceptedSend(t, 1);
      added.send.sent.seq++;
      added.selection.seq = added.send.sent.seq;
    },
    "fail",
    /^capture send \d+ follows \d+$/,
  );
  type Records = Transcript["live"][number]["records"];
  // The tap lacks the row of send 1. Without the open row, its stream or the
  // number of that selection, nothing tells that number 1 was ever selected.
  for (const [what, lose] of [
    [
      "the open row",
      (_t: Transcript, records: Records) => {
        records.splice(
          records.findIndex((r) => r.event === "open"),
          1,
        );
      },
    ],
    [
      "the connection's stream id",
      (_t: Transcript, records: Records) => {
        Object.assign(required(records.find((r) => r.event === "open")), {
          stream_id: null,
        });
      },
    ],
    [
      "the event of its selection",
      (t: Transcript, records: Records) => {
        const stream = records.find((r) => r.event === "open")?.stream_id;
        const selection = t.host.find(
          (r) => r.event === "selected" && r.stream_id === stream,
        );
        Object.assign(required(selection), { event: "" });
      },
    ],
    [
      "the number of its selection",
      (t: Transcript, records: Records) => {
        const stream = records.find((r) => r.event === "open")?.stream_id;
        const selection = t.host.find(
          (r) => r.event === "selected" && r.stream_id === stream,
        );
        Object.assign(required(selection), { seq: null });
      },
    ],
  ] as const)
    await control(
      `history: a lost send row, without ${what}`,
      "live",
      picture,
      (t) => {
        const { records } = unacceptedSend(t, 1);
        const sends = records.filter((r) => r.sent?.seq === 1);
        assert.equal(sends.length, 1);
        records.splice(records.indexOf(sends[0]), 1);
        lose(t, records);
      },
      "unknown",
      /^missing capture send 1$/,
      // Without the open row the relay's ACKs also name an unknown stream,
      // which the relay rule calls a contradiction.
      what === "the open row" ? "fail" : "unknown",
    );
  // One further send on the live leg's second connection. Its last send was
  // credited, so the host's window of one lets it make this one.
  const oneSend = (t: Transcript) => {
    const added = unacceptedSend(t, 1);
    const prior = required(
      t.host
        .filter(
          (r) =>
            r.event === "selected" && r.stream_id === added.selection.stream_id,
        )
        .at(-2),
    );
    const of = (frame: number) => {
      added.send.sent.sample_frame = frame;
      added.selection.frame = frame;
    };
    return { added, last: required(prior.frame), of };
  };
  await control(
    "history: one further send of a newer sample",
    "live",
    picture,
    (t) => {
      oneSend(t);
    },
    "pass",
    /agree with each delivery callback$/,
  );
  // The same further send, with the row of the credited send 1 damaged.
  const firstSend = (t: Transcript) => {
    const { records } = oneSend(t).added;
    const sends = records.filter((r) => r.sent?.seq === 1);
    assert.equal(sends.length, 1);
    return { records, send: sends[0] };
  };
  await control(
    "history: the tap lost the row of a selected send",
    "live",
    picture,
    (t) => {
      const { records, send } = firstSend(t);
      records.splice(records.indexOf(send), 1);
    },
    "unknown",
    /^missing capture send 1$/,
  );
  await control(
    "history: a send row without its send",
    "live",
    picture,
    (t) => {
      Object.assign(firstSend(t).send, { sent: null });
    },
    "unknown",
    /^missing capture send 1$/,
  );
  // The row still took its number, so the send after it follows without a gap.
  await control(
    "history: a send whose number is not a number",
    "live",
    picture,
    (t) => {
      Object.assign(required(firstSend(t).send.sent ?? undefined), {
        seq: "1",
      });
    },
    "unknown",
    /^missing capture send number$/,
  );
  await control(
    "history: one sample frame sent twice",
    "live",
    picture,
    (t) => {
      const { last, of } = oneSend(t);
      of(last);
    },
    "fail",
    /^capture send of sample frame (\d+) follows one of \1$/,
  );
  // The older sample is one of the same state that the host took and did not
  // select.
  await control(
    "history: a send of an older sample than the one before",
    "live",
    picture,
    (t) => {
      const { last, of } = oneSend(t);
      const at = t.host.findIndex(
        (r) => r.event === "sample" && r.frame === last,
      );
      const frame = last - 1;
      assert(!t.host.some((r) => r.event === "sample" && r.frame === frame));
      t.host.splice(at, 0, {
        ...required(t.host[at]),
        frame,
        process_frame: frame,
        physics_frame: frame,
      });
      renumber(t);
      of(frame);
    },
    "fail",
    /^capture send of sample frame \d+ follows one of \d+$/,
  );
  // A transport that ends a send leaves the number taken and selected without a
  // row, and no row follows on that connection.
  await control(
    "history: the connection ends on its last send",
    "live",
    picture,
    (t) => {
      const added = unacceptedSend(t, 1);
      added.records.splice(added.records.indexOf(added.send), 1);
    },
    "pass",
    /agree with each delivery callback$/,
    "unknown",
  );

  // Legs without input messages have no track rows, so both rows are added.
  for (const leg of ["live", "fault-submit", "pose", "unarmed-peer"] as const)
    for (const event of ["track_opened", "track_closed"] as const)
      await control(
        `history: ${leg} doubled ${event}`,
        leg,
        picture,
        (t) => {
          const end = t.host.findIndex((r) => r.event === "end");
          const { process_frame, physics_frame, us } = t.host[end];
          const at = { process_frame, physics_frame, us };
          const written = (name: typeof event): HostRecord => ({
            event: name,
            ordinal: 0,
            ...at,
            source: 1,
            ...(name === "track_closed" ? { reason: "closed" } : {}),
          });
          const found = t.host.find((r) => r.event === event);
          const rows = found ? [found] : [written(event), written(event)];
          // The host closes only a track it opened.
          if (
            event === "track_closed" &&
            !t.host.some((r) => r.event === "track_opened")
          )
            rows.unshift(written("track_opened"));
          t.host.splice(end, 0, ...rows.map((r) => ({ ...r, ...at })));
          renumber(t);
        },
        "fail",
        new RegExp(`^duplicate ${event}$`),
      );

  // A second tap journal beside the refused one, with or without a send.
  const connection = (t: Transcript, sends: boolean) => {
    const [first] = t.live;
    const rows = (event: string) =>
      required(first.records.find((r) => r.event === event));
    const open = { ...rows("open"), connection: 2, stream_id: "second" };
    const { frame, t_us } = open;
    const sent = {
      seq: 1,
      encoding: "full",
      bytes: 100,
      sample_frame: frame,
      delivery_frame: frame,
    };
    return {
      ...first,
      journalConnection: 2,
      summaryStreamId: "second",
      records: [
        open,
        // A connection sends only after its hello.
        ...(sends
          ? [
              { event: "hello", frame, t_us, protocol: "render-stream/24" },
              { frame, t_us, state: "streaming", sent },
            ]
          : []),
        { ...rows("close") },
      ],
    };
  };
  for (const [where, place] of [
    ["after", "push"],
    ["before", "unshift"],
  ] as const)
    await control(
      `history: a sending connection ${where} the refused one`,
      "unarmed-peer",
      "refusal",
      (t) => {
        t.live[place](connection(t, true));
      },
      "fail",
      /^unarmed peer received a picture$/,
    );
  // Capture writes a send only on a frame row and numbers each one, so a value
  // without a number says nothing about a picture.
  for (const [what, event, sent] of [
    ["a number on its open row", "open", 7],
    ["an object without a number on its open row", "open", { toString: null }],
  ] as const)
    await control(
      `history: a silent connection with ${what} as send`,
      "unarmed-peer",
      "refusal",
      (t) => {
        const added = connection(t, false);
        const row = required(
          added.records.find((r) => "event" in r && r.event === event),
        );
        Object.assign(row, { sent });
        t.live.push(added);
      },
      "unknown",
      /^unreadable capture send$/,
    );
  // A list is no send, on the refused connection's own open row as well, and
  // the send of a second connection beside it still counts.
  for (const [what, second] of [
    ["alone", false],
    ["beside a sending connection", true],
  ] as const)
    await control(
      `history: a list with null as send on the refused open row, ${what}`,
      "unarmed-peer",
      "refusal",
      (t) => {
        const open = t.live[0].records.find((r) => r.event === "open");
        Object.assign(required(open), { sent: [null] });
        if (second) t.live.push(connection(t, true));
      },
      "fail",
      /^unarmed peer received a picture$/,
    );
  for (const [what, sent] of [
    ["a list with null", [null]],
    ["a list with a numbered send", [{ seq: 1 }]],
  ] as const)
    await control(
      `history: a silent connection with ${what} on its open row`,
      "unarmed-peer",
      "refusal",
      (t) => {
        const added = connection(t, false);
        const open = added.records.find(
          (r) => "event" in r && r.event === "open",
        );
        Object.assign(required(open), { sent });
        t.live.push(added);
      },
      "unknown",
      /^unreadable capture send$/,
    );
  await control(
    "history: a silent connection beside the refused one",
    "unarmed-peer",
    "refusal",
    (t) => {
      t.live.push(connection(t, false));
    },
    "pass",
    /refused actual rigid3d hello/,
  );

  // The command line over the same journals, saved with each PNG under the
  // name its row's numbers give. The runs are saved first and started together.
  const commands: {
    label: string;
    leg: Leg;
    root: string;
    code: number;
    line: RegExp;
  }[] = [];
  async function command(
    label: string,
    leg: Leg,
    change: (t: Transcript) => void,
    code: 0 | 1 | 2,
    line: RegExp,
    unlogged: number[] = [],
  ): Promise<void> {
    if (!selected(label)) return;
    const t = copy(required(baseline.get(leg)));
    const root = join(directory, label.replace(/\W+/g, "-"));
    const host = join(root, "host");
    const receiver = join(root, "receiver");
    await mkdir(host, { recursive: true });
    await mkdir(receiver, { recursive: true });
    for (const row of t.host)
      if (row.path) {
        const name = `host-${String(row.version).padStart(4, "0")}.png`;
        await copyFile(row.path, join(host, name));
        row.path = join(host, name);
      }
    for (const row of t.receiver)
      if (row.png) {
        const name = `draw-${row.generation}-${row.seq}.png`;
        await copyFile(row.png, join(receiver, name));
        row.png = join(receiver, name);
      }
    change(t);
    const journal = (rows: object[]) =>
      rows.map((row) => `${JSON.stringify(row)}\n`).join("");
    // The saved paths move the row boundaries the driver recorded.
    const moves = new Map<number | undefined, number>();
    let boundary = 0;
    for (const row of t.receiver) {
      boundary += Buffer.byteLength(journal([row]));
      moves.set(row.end_offset, boundary);
    }
    for (const row of t.driver)
      row.journal_offset = moves.get(row.journal_offset) ?? row.journal_offset;
    await writeFile(join(host, "host.jsonl"), journal(t.host));
    await writeFile(join(receiver, "observations.jsonl"), journal(t.receiver));
    if (t.driver.length)
      await writeFile(join(root, "driver.jsonl"), journal(t.driver));
    if (t.relay) await writeFile(join(root, "relay.jsonl"), journal(t.relay));
    for (const [i, { records }] of t.live.entries())
      await writeFile(join(root, `live-${i + 1}.jsonl`), journal(records));
    await writeFile(
      join(root, "live-summary.json"),
      JSON.stringify({
        connections: [
          ...t.live.map((c, i) => ({
            connection: i + 1,
            acks_ignored: c.acks_ignored,
            stream_id: c.summaryStreamId,
            close_code: c.summaryClose?.code,
            closed_by: c.summaryClose?.closedBy,
            close_reason: c.summaryClose?.reason,
          })),
          ...unlogged.map((number) => ({ connection: number })),
        ],
      }),
    );
    commands.push({ label, leg, root, code, line });
  }
  async function runCommands() {
    // Four at a time: each is a program of its own that reads its pictures.
    for (let first = 0; first < commands.length; first += 4) {
      const batch = commands.slice(first, first + 4);
      const results = await Promise.all(
        batch.map(
          ({ leg, root }) =>
            new Promise<{ code: unknown; stdout: string }>((resolve) => {
              execFile(
                process.execPath,
                [
                  ...process.execArgv,
                  join(import.meta.dirname, "lib/rigid3d-checks.ts"),
                  "check",
                  leg,
                  root,
                ],
                { encoding: "utf8", timeout: 120_000 },
                (error, stdout) =>
                  resolve({ code: error ? error.code : 0, stdout }),
              );
            }),
        ),
      );
      for (const [i, { label, root, code, line }] of batch.entries()) {
        const { stdout, ...result } = results[i];
        const failures = focusedFailures.length;
        await focusedCheck(label, () => {
          assert.equal(result.code, code, `${label}: ${stdout}`);
          assert.match(stdout, line, `${label}: ${stdout}`);
        });
        await rm(root, { recursive: true });
        if (focusedFailures.length !== failures) continue;
        passed++;
        console.log(`exit ${code} ${label}`);
      }
    }
  }
  const draw = (t: Transcript) =>
    required(t.receiver.find((r) => r.event === "draw"));
  const hostPng = (t: Transcript) =>
    required(t.host.find((r) => r.event === "png"));
  const hostError = (t: Transcript) => {
    const end = t.host.findIndex((r) => r.event === "end");
    const { process_frame, physics_frame, us } = t.host[end];
    t.host.splice(end, 0, {
      event: "error",
      reason: "host watchdog",
      ordinal: 0,
      process_frame,
      physics_frame,
      us,
    });
    renumber(t);
  };
  const reported = /^fail host-lifecycle: host reported an error$/m;

  await command(
    "history: command: a saved pose leg",
    "pose",
    () => {},
    0,
    /^pass receiver-pixels: /m,
  );
  for (const [what, name] of [
    ["a wrong draw PNG name", "draw-9-9.png"],
    ["a draw PNG outside its folder", "../receiver/draw-1-1.png"],
  ] as const)
    await command(
      `history: command: ${what}`,
      "pose",
      (t) => {
        draw(t).png = name;
      },
      1,
      /^fail png-names: invalid PNG name \S+; expected draw-1-1\.png$/m,
    );
  await command(
    "history: command: a wrong host PNG name",
    "pose",
    (t) => {
      hostPng(t).path = "host-0002.png";
    },
    1,
    /^fail png-names: invalid PNG name host-0002\.png; expected host-0001\.png$/m,
  );
  const damaged: [string, (t: Transcript) => void, RegExp][] = [
    [
      "a draw row without its seq",
      (t) => {
        Object.assign(draw(t), { seq: undefined });
      },
      /^unknown png-names: missing picture numbers for PNG /m,
    ],
    [
      "a draw row without its generation",
      (t) => {
        Object.assign(draw(t), { generation: null });
      },
      /^unknown png-names: missing picture numbers for PNG /m,
    ],
    [
      "a host PNG row without its version",
      (t) => {
        Object.assign(hostPng(t), { version: undefined });
      },
      /^unknown png-names: missing picture numbers for PNG /m,
    ],
    [
      "a host PNG version that cannot become text",
      (t) => {
        Object.assign(hostPng(t), { version: { toString: null } });
      },
      /^unknown png-names: missing picture numbers for PNG /m,
    ],
    [
      "a draw PNG path that is a number",
      (t) => {
        Object.assign(draw(t), { png: 7 });
      },
      /^unknown png-names: a PNG path that is not a string$/m,
    ],
    [
      "a host PNG path that is an object",
      (t) => {
        Object.assign(hostPng(t), { path: { toString: null } });
      },
      /^unknown png-names: a PNG path that is not a string$/m,
    ],
  ];
  for (const [what, change, line] of damaged) {
    await command(`history: command: ${what}`, "pose", change, 2, line);
    await command(
      `history: command: a host error beside ${what}`,
      "pose",
      (t) => {
        change(t);
        hostError(t);
      },
      1,
      reported,
    );
  }
  // Only draw and ready rows carry a PNG. A value on another row of a picture
  // is compared with theirs only when it is a path.
  const revoked = (t: Transcript, png: unknown) => {
    const row = required(t.receiver.find((r) => r.event === "invalidated"));
    row.png = png as string;
  };
  for (const [what, png] of [
    ["a number", 7],
    ["an object", { toString: null }],
  ] as const) {
    const label = `a revocation with ${what} as PNG path`;
    await command(
      `history: command: ${label}`,
      "pose",
      (t) => revoked(t, png),
      2,
      /^unknown png-names: a PNG path that is not a string$/m,
    );
    await command(
      `history: command: a host error beside ${label}`,
      "pose",
      (t) => {
        revoked(t, png);
        hostError(t);
      },
      1,
      reported,
    );
  }
  await command(
    "history: command: a saved unarmed leg",
    "unarmed-peer",
    () => {},
    0,
    /^pass refusal: /m,
  );
  await command(
    "history: command: a listed connection without its tap journal",
    "unarmed-peer",
    () => {},
    2,
    /^unknown refusal: missing tap journal of a connection the capture summary lists$/m,
    [2],
  );
  await runCommands();

  // A direct leg takes its live sibling as reference, unless that leg's own
  // picture names are in doubt.
  for (const [label, name, referenced] of [
    ["history: a live sibling is a reference", "host-0001.png", true],
    ["history: a live sibling with a wrong name", "host-0002.png", false],
  ] as const) {
    if (!selected(label)) continue;
    const root = join(directory, `sibling-${name}`);
    await mkdir(join(root, "live"), { recursive: true });
    await mkdir(join(root, "direct"), { recursive: true });
    await writeFile(
      join(root, "live/host.jsonl"),
      `${JSON.stringify({ event: "png", version: 1, path: name })}\n`,
    );
    const { relayedLive } = await readLeg(join(root, "direct"), "direct");
    const failures = focusedFailures.length;
    await focusedCheck(label, () => {
      assert.equal(!!relayedLive, referenced, label);
    });
    await rm(root, { recursive: true });
    if (focusedFailures.length !== failures) continue;
    passed++;
    console.log(`read ${label}`);
  }

  // Edge pixels: what a renderer's rounding of a pixel center may change.
  const rendered = (world: WorldValues, dx = 0, dy = 0): Picture => {
    const pixels = new Uint8Array(WIDTH * HEIGHT);
    for (let i = 0; i < pixels.length; i++)
      pixels[i] = colorIndex(
        world,
        (i % WIDTH) + 0.5 + dx,
        Math.floor(i / WIDTH) + 0.5 - dy,
      );
    return {
      width: WIDTH,
      height: HEIGHT,
      data: modelRgba({ pixels }),
      sha256: "",
    };
  };
  const quads = (camera: CameraArgument, front: number[], rear: number[]) => {
    const at = (position: number[]) =>
      cameraPose([0, 0, 0, 0, 0, 0]).map((v, i) => (i === 3 ? position : v));
    return {
      camera: cameraPose(camera),
      front: at(front),
      rear: at(rear),
      hud: [0, 255, 0, 255],
    } as unknown as WorldValues;
  };
  async function edgeCase(label: string, check: () => void): Promise<void> {
    if (!selected(label)) return;
    const failures = focusedFailures.length;
    await focusedCheck(label, check);
    if (focusedFailures.length !== failures) return;
    passed++;
    console.log(`scored ${label}`);
  }

  // The front quad seen almost edge on: its edge runs through the rounding
  // square of pixel centers between the center and the four corners.
  const lean = 0.0014;
  const yaw = 90 + (Math.atan((12.505 - lean * 22.6) / 180) * 180) / Math.PI;
  const edgeOn = quads(
    [8, 0, -2 + lean, yaw, 0, 0],
    [0, 1.156, -2],
    [0, 0, 100],
  );
  await edgeCase(
    "history: an edge crossing a center square between its five points",
    () => {
      const model = makeModel(edgeOn);
      const still = rendered(edgeOn);
      const moved = rendered(edgeOn, 0.005);
      const between = [];
      for (let i = 0; i < WIDTH * HEIGHT; i++) {
        if (still.data[i * 4] === moved.data[i * 4]) continue;
        const x = (i % WIDTH) + 0.5;
        const y = Math.floor(i / WIDTH) + 0.5;
        const five = new Set([colorIndex(edgeOn, x, y)]);
        for (const dx of [-0.01, 0.01])
          for (const dy of [-0.01, 0.01])
            five.add(colorIndex(edgeOn, x + dx, y + dy));
        if (five.size === 1) between.push(i);
      }
      assert(between.length > 0, "no pixel differs between the five points");
      // Beside the HUD's right side, the green and black points whose pixels
      // that edge ties are not asked of a picture. Those above it still are.
      const beside = model.samples.filter(
        ({ point, edge }) =>
          Math.abs(point[0] - 332) < 0.01 &&
          [edge.left, edge.right].sort().join() === "0,3",
      );
      assert.deepEqual(
        beside.map(({ point }) => point[1]).filter((y) => y > 150 && y < 158),
        [],
      );
      assert(beside.length > 0, "no point is left beside the HUD");
      for (const right of [still, moved]) {
        const score = scorePicture(right, model, 0);
        assert.equal(score.edges, 0, JSON.stringify(score));
        assert.equal(score.interior, 0, JSON.stringify(score));
      }
    },
  );

  const failed = (score: ReturnType<typeof scorePicture>) =>
    score.interior + score.edges > 0;

  // The rear quad as a thin ring around the front one. A lower limit leaves
  // fewer of its edge points to judge.
  const ring = quads([0, 0, 0, 0, 0, 0], [0, 0, -4], [0, 0, -360 / 24.5]);
  const bare = quads([0, 0, 0, 0, 0, 0], [0, 0, -4], [0, 0, 100]);
  for (const [label, limit, judged] of [
    ["history: every edge point within the coloring limit", undefined, true],
    ["history: a quad with some edge points over the limit", 64, true],
    ["history: a quad with every edge point over the limit", 32, false],
  ] as const)
    await edgeCase(label, () => {
      const model = makeModel(ring, limit);
      const points = model.samples.filter(
        (s) => s.edge.left === 2 || s.edge.right === 2,
      ).length;
      assert.equal(points > 0, judged, `${points} points`);
      // Over the limit for some and not for all, at 64.
      if (limit) assert(points < 100, `${points} points`);
      const right = scorePicture(rendered(ring), model, 0);
      const missing = scorePicture(rendered(bare), model, 0);
      assert.equal(right.edges, 0, JSON.stringify(right));
      if (judged) {
        assert.equal(right.unresolved, undefined, label);
        assert.equal(missing.unresolved, undefined, label);
        assert(missing.edges > 0, "a missing quad passed");
      } else {
        for (const score of [right, missing])
          assert.match(
            score.unresolved ?? "",
            /the rear quad has no edge point and no interior pixel/,
          );
        // With no point to count, only the picture as a whole refuses it.
        assert(!failed(right), JSON.stringify(right));
        assert(failed(missing), "a missing quad passed");
      }
    });

  // Where a quad shows at a screen point, at a depth, for a camera rolled so far.
  const seen = (roll: number, sx: number, sy: number, z: number) => {
    const basis = cameraPose([0, 0, 0, 0, 0, roll]);
    const x = ((sx - 320) * z) / 180;
    const y = ((180 - sy) * z) / 180;
    return [0, 1, 2].map(
      (i) => x * basis[0][i] + y * basis[1][i] - z * basis[2][i],
    );
  };

  // The rear quad ends a pixel or two inside one side of the picture, and the
  // front quad crosses that edge. A shift toward the side removes the background
  // between edge and border.
  for (const [side, out, rear, front] of [
    ["bottom", [0, 1], [320, 313.5], [320, 350]],
    ["top", [0, -1], [320, 46.5], [320, 10]],
    ["left", [-1, 0], [46.5, 180], [10, 180]],
    ["right", [1, 0], [593.5, 180], [630, 180]],
  ] as const) {
    const world = (f: readonly number[] | null, r: readonly number[] | null) =>
      quads(
        [0, 0, 0, 0, 0, 0],
        f ? seen(0, f[0], f[1], 4) : [0, 0, 100],
        r ? seen(0, r[0], r[1], 8) : [0, 0, 100],
      );
    await edgeCase(`history: edges crossing near the ${side} border`, () => {
      const right = world(front, rear);
      const model = makeModel(right);
      for (const [out1, along] of [
        [0, 0],
        [1.3, 0],
        [0.9, 0.9],
        [0.9, -0.9],
      ]) {
        // How far the content moves: toward the side and along it.
        const x = out[0] * out1 + out[1] * along;
        const y = out[1] * out1 + out[0] * along;
        const score = scorePicture(rendered(right, -x, y), model, 0);
        assert(
          !failed(score) && !score.unresolved,
          `${out1} ${along}: ${JSON.stringify(score)}`,
        );
      }
      for (const [what, wrong] of [
        ["no front", world(null, rear)],
        ["no rear", world(front, null)],
        ["front moved", world([front[0] + 5, front[1] + 5], rear)],
        ["rear moved", world(front, [rear[0] + 5, rear[1] + 5])],
      ] as const)
        assert(failed(scorePicture(rendered(wrong), model, 0)), what);
    });
  }

  // The rear quad turned 45 degrees: one side cuts off the top left corner of
  // the picture at x + y = reach.
  for (const [label, reach, tiny] of [
    ["history: a quad showing only as a tiny corner", 4.4, true],
    ["history: a corner a permitted shift cannot remove", 5.5, false],
  ] as const)
    await edgeCase(label, () => {
      const c = reach / 2 - 45 / Math.SQRT2;
      const world = (rear: number[]) =>
        quads([0, 0, 0, 0, 0, 45], seen(45, 320, 180, 4), rear);
      const right = world(seen(45, c, c, 8));
      const model = makeModel(right);
      const there = scorePicture(rendered(right), model, 0);
      const gone = scorePicture(rendered(world([0, 0, 100])), model, 0);
      assert(!failed(there), JSON.stringify(there));
      if (!tiny) {
        assert.equal(there.unresolved, undefined, label);
        assert(failed(gone), JSON.stringify(gone));
        return;
      }
      for (const score of [there, gone])
        assert.match(score.unresolved ?? "", /the rear quad shows only within/);
      assert(!failed(there), JSON.stringify(there));
      // No permitted shift draws what is left without the quad.
      assert(failed(gone), JSON.stringify(gone));
      // Only what is left without the quad is excused at its pixels.
      const wrong = rendered(right);
      wrong.data.set(modelRgba({ pixels: Uint8Array.of(1) }), 0);
      assert(failed(scorePicture(wrong, model, 0)), "a wrong corner pixel");
    });
  return passed;
}

/**
 * Pictures with the 3D content drawn shifted, and pictures without, or with a
 * wrong, quad whose edge points a shift could hide one by one.
 */
async function shiftControls(): Promise<number> {
  let passed = 0;
  // A picture drawn point by point.
  const picture = (color: (x: number, y: number) => number): Picture => {
    const pixels = new Uint8Array(WIDTH * HEIGHT);
    for (let i = 0; i < pixels.length; i++)
      pixels[i] = color((i % WIDTH) + 0.5, Math.floor(i / WIDTH) + 0.5);
    return {
      width: WIDTH,
      height: HEIGHT,
      data: modelRgba({ pixels }),
      sha256: "",
    };
  };
  const inHud = (x: number, y: number) =>
    x >= 308 && x < 332 && y >= 148 && y < 160;
  // The 3D content shifted left by dx, with the HUD left in place.
  const right = (world: WorldValues, dx = 0) =>
    picture((x, y) =>
      inHud(x, y) ? colorIndex(world, x, y) : sceneIndex(world, x + dx, y),
    );
  // The same content with the HUD moved along with it.
  const along = (world: WorldValues, dx: number) =>
    picture((x, y) => colorIndex(world, x + dx, y));
  // The same content with the HUD both left in place and moved along.
  const twice = (world: WorldValues, dx: number) =>
    picture((x, y) =>
      inHud(x, y) || inHud(x + dx, y)
        ? colorIndex(world, 320, 154)
        : sceneIndex(world, x + dx, y),
    );
  // The front quad alone 0.7 pixels left and 1 down, the rest in place.
  const apart = (world: WorldValues) =>
    picture((x, y) =>
      inHud(x, y)
        ? colorIndex(world, x, y)
        : sceneIndex(
              { ...world, rear: null } as unknown as WorldValues,
              x + 0.7,
              y - 1,
            ) === 1
          ? 1
          : sceneIndex({ ...world, front: null }, x, y),
    );
  const without = (world: WorldValues, quad: "front" | "rear") =>
    right({ ...world, [quad]: null } as WorldValues);
  const blue = (world: WorldValues) =>
    picture((x, y) => {
      const color = colorIndex(world, x, y);
      return color === 1 ? 2 : color;
    });
  const moved = (world: WorldValues, quad: "front" | "rear", by = 0.3) => {
    const mesh = required(world[quad] ?? undefined).map((v, i) =>
      i === 3 ? [v[0] + by, v[1], v[2]] : v,
    );
    return right({ ...world, [quad]: mesh } as WorldValues);
  };
  // The front quad alone, 5 pixels to the right, over the rest.
  const slid = (world: WorldValues) =>
    picture((x, y) =>
      colorIndex(
        { ...world, rear: null } as unknown as WorldValues,
        x - 5,
        y,
      ) === 1
        ? 1
        : colorIndex({ ...world, front: null }, x, y),
    );
  // The 3D content sampled at (cx, cy) from each pixel center, and the HUD at
  // (hx, hy): zero leaves it in place.
  const offset =
    (cx: number, cy: number, hx = 0, hy = 0): ((w: WorldValues) => Picture) =>
    (world) =>
      picture((x, y) =>
        inHud(x + hx, y + hy)
          ? colorIndex(world, 320, 154)
          : sceneIndex(world, x + cx, y + cy),
      );
  // The 3D content alone, shifted `length` pixels toward one direction.
  const toward = (length: number) =>
    offset(
      length * Math.cos(5.833225893269106),
      length * Math.sin(5.833225893269106),
    );
  // One quad alone moved (dx, dy) pixels in the picture, the rest in place.
  const alone =
    (quad: "front" | "rear", dx: number, dy: number): Draw =>
    (world) => {
      const front = { ...world, rear: null } as unknown as WorldValues;
      const rear = { ...world, front: null };
      const [fx, fy, rx, ry] =
        quad === "front" ? [dx, dy, 0, 0] : [0, 0, dx, dy];
      return picture((x, y) => {
        if (inHud(x, y)) return colorIndex(world, x, y);
        return sceneIndex(front, x - fx, y - fy) === 1
          ? 1
          : sceneIndex(rear, x - rx, y - ry);
      });
    };
  // The HUD a column too wide on the right, the rest right.
  const wideHud: Draw = (world) =>
    picture((x, y) =>
      inHud(x, y) || inHud(x - 1, y)
        ? colorIndex(world, 320, 154)
        : sceneIndex(world, x, y),
    );
  // A picture with one of its pixels red.
  const stray =
    (column: number, row: number, draw: Draw): Draw =>
    (world) => {
      const drawn = draw(world);
      drawn.data.set([255, 0, 0, 255], (row * WIDTH + column) * 4);
      return drawn;
    };
  // The content shifted 0.1 pixels, but for six pixels along the quads' right
  // sides, which are drawn unshifted.
  const partly: Draw = (world) => {
    const shifted = offset(0.1, 0)(world);
    const unshifted = offset(0, 0)(world);
    for (const [column, row] of [
      [259, 297],
      [250, 313],
      [246, 320],
      [237, 336],
      [233, 343],
      [229, 350],
    ]) {
      const i = (row * WIDTH + column) * 4;
      shifted.data.set(unshifted.data.subarray(i, i + 4), i);
    }
    return shifted;
  };
  // The yaw that draws two edges of camera x 0.999999 at column 184.5003,
  // next to a pixel center.
  const turned =
    ((Math.atan((184.5003 - 320) / 180) - Math.atan((-2 - 0.999999) / 4)) *
      180) /
    Math.PI;
  type Draw = (world: WorldValues) => Picture;
  const open = (quad: string) =>
    new RegExp(`the ${quad} quad can be left out without a mismatch`);
  const poses: [string, CameraArgument, [string, Draw, Verdict, RegExp?][]][] =
    [
      [
        "a front quad partly outside the picture",
        [5, 0, -1.94, 28.820120719742043, 0, 0],
        [
          ["right", (w) => right(w), "pass"],
          ["no front", (w) => without(w, "front"), "fail"],
        ],
      ],
      [
        "a front quad at a turned border",
        [
          -0.5076904858032663, 2.6362798952666484, 1.3501774684294023,
          52.22104740898173, 2.8143763601846885, -30.20046751257054,
        ],
        [
          ["right", (w) => right(w), "pass"],
          ["no front", (w) => without(w, "front"), "fail"],
          ["front blue", blue, "fail"],
          ["front moved", (w) => moved(w, "front"), "fail"],
        ],
      ],
      [
        "a rear quad at the border",
        [
          -5.734154364901666, 0, 5.231991655301298, 39.58924065324908,
          -8.328186393868265, 0,
        ],
        [
          ["right", (w) => right(w), "pass"],
          ["no rear", (w) => without(w, "rear"), "fail"],
          ["rear moved", (w) => moved(w, "rear"), "fail"],
        ],
      ],
      [
        "a front quad showing as a corner at the top",
        [
          -0.9882088345420588, -2.914326089860092, 4.385980908938675,
          -24.207261616460634, -24.019758875490986, 0,
        ],
        [
          ["right", (w) => right(w), "pass"],
          ["no front", (w) => without(w, "front"), "fail"],
          ["front blue", blue, "fail"],
        ],
      ],
      [
        "a rear quad showing as a tiny corner at the side",
        [
          6.664213038358936, 0, -2.8719892738722215, 9.410145519957936,
          -22.83626826146444, 0,
        ],
        [
          ["right", (w) => right(w), "unknown", open("rear")],
          ["no rear", (w) => without(w, "rear"), "unknown", open("rear")],
        ],
      ],
      // The quads' left edges lie 0.45 pixels apart.
      [
        "two edges that nearly coincide",
        [0.99, 0, 0, 0, 0, 0],
        [
          ["right", (w) => right(w), "pass"],
          ["right shifted 0.1", (w) => right(w, 0.1), "pass"],
          ["right shifted 0.4", (w) => right(w, 0.4), "pass"],
          ["right shifted -0.4", (w) => right(w, -0.4), "pass"],
          ["no front", (w) => without(w, "front"), "fail"],
          ["no rear", (w) => without(w, "rear"), "fail"],
          ["front moved 5 px", slid, "fail"],
        ],
      ],
      // No one shift draws these, though a shift per pixel would.
      [
        "one quad drawn apart from the other",
        [0.991, 0, 0.0011, 0, 0, 0],
        [
          ["right", (w) => right(w), "pass"],
          ["front apart", apart, "fail"],
        ],
      ],
      [
        "quads shifted about as far as permitted",
        [0.991, 0, 0, 0, 0, 0],
        [
          ["right shifted 1.29", (w) => right(w, 1.29), "pass"],
          ["shifted 1.32", (w) => right(w, 1.32), "fail"],
        ],
      ],
      [
        "a front quad cutting a narrow strip",
        [5, 0, -1.964, 149.91688176361785, 0, 0],
        [
          ["right", (w) => right(w), "pass"],
          ["no front", (w) => without(w, "front"), "fail"],
        ],
      ],
      [
        "a front quad cutting a slightly wider strip",
        [5, 0, -1.963, 149.9064648079661, 0, 0],
        [
          ["right", (w) => right(w), "pass"],
          ["no front", (w) => without(w, "front"), "fail"],
        ],
      ],
      [
        "a HUD left in place or moved along",
        [0.993, 0, 0, 0, 0, 0],
        [
          ["right, HUD in place", (w) => right(w, 1.25), "pass"],
          ["right, HUD moved along", (w) => along(w, 1.25), "pass"],
          ["HUD in both places", (w) => twice(w, 1.25), "fail"],
          // Each side of the HUD alone lies within the rounding of a center.
          ["HUD a column wider", (w) => twice(w, 0.5046), "fail"],
        ],
      ],
      // No permitted shift draws the second picture: it needs at least 1.2931
      // pixels with all the rounding of a center, where 1.2929 are permitted.
      [
        "a shift just past the permitted length",
        [0.9921111111111112, 0.01102, 0, 0, 0, 0],
        [
          ["right shifted 1.2, 0.47", offset(1.2, 0.47), "pass"],
          ["shifted 1.211, 0.493", offset(1.211, 0.493), "fail"],
        ],
      ],
      [
        "a slanted shift just past the permitted length",
        [
          0.987538133252412, 0.007711967232171445, 0.001245222581550479, 0, 0,
          -0.5658869221806526,
        ],
        [
          ["right shifted 1.29", toward(1.29), "pass"],
          ["shifted 1.308", toward(1.3080585818774884), "fail"],
        ],
      ],
      // The HUD is one rectangle with a rounding of its own.
      [
        "a moved HUD rounded apart from the content",
        [-0.010977777777777777, 0.991, 0, 0, 0, 0],
        [
          ["right, rounded alike", offset(0.487, 0.6, 0.487, 0.6), "pass"],
          ["right, rounded apart", offset(0.487, 0.6, 0.501, 0.6), "pass"],
        ],
      ],
      // A front and a rear edge 0.00005 pixels apart: each side of an edge
      // takes its color from within that strip, not from beyond it.
      [
        "two quad edges almost on one line",
        [-0.999999, 0, 0, 0, 0, 0],
        [
          ["right shifted -0.6", (w) => right(w, -0.6), "pass"],
          ["one pixel off the quads red", stray(455, 110, right), "fail"],
        ],
      ],
      [
        "two turned quad edges almost on one line",
        [0.999999, 0, 0, turned, 0, 0],
        [["right shifted 0.001", (w) => right(w, 0.001), "pass"]],
      ],
      // A front and a rear edge about 5e-9 pixels apart and not quite parallel:
      // the front one does not cut the rear one, so it bounds the strip from
      // which the rear one takes its color.
      [
        "two quad edges billionths of a pixel apart",
        [-0.9999999999, 0, 0, 0, 15, 0],
        [
          ["right shifted -0.6", offset(-0.6, 0), "pass"],
          [
            "one pixel below the front quad red",
            stray(476, 317, offset(0.59, 0)),
            "fail",
          ],
        ],
      ],
      // The right sides of the two quads are thousands of pixels long and on
      // one line but for rounding, which turns them enough to seem to cross.
      [
        "two quad sides on one line but for rounding",
        [-0.203125000000002, 0, -1.0625, -33, 64, 33],
        [
          ["right shifted 0.6", offset(0.6, 0), "pass"],
          ["six pixels of the sides unshifted", partly, "fail"],
        ],
      ],
      // The content and the HUD rounded almost 0.01 pixels in opposite
      // directions: on each axis moved, the shifts that draw both span about
      // 0.000001 pixels.
      [
        "a moved HUD with a sliver of shifts left in x and y",
        [-0.00044442, 0.00044442, 0, 0, 0, 0],
        [
          [
            "right, rounded apart",
            offset(-0.480001, -0.480001, -0.5000005, -0.5000005),
            "pass",
          ],
        ],
      ],
      [
        "a moved HUD with a sliver of shifts left in x",
        [-0.00044442, 0, 0, 0, 0, 0],
        [["right, rounded apart", offset(-0.480001, 0, -0.5000005, 0), "pass"]],
      ],
      // Every edge of this pose lies between two pixels, so the HUD's sides
      // and the quads' edges change pixels at the same shifts.
      [
        "a HUD at the default camera",
        [0, 0, 0, 0, 0, 0],
        [
          ["HUD a column wider", wideHud, "fail"],
          ["HUD alone moved a column", offset(0, 0, -1, 0), "pass"],
          [
            "right, shifted 0.495 with the HUD 0.501",
            offset(0.495, 0, 0.501, 0),
            "pass",
          ],
        ],
      ],
    ];
  // A right picture, and the same with a quad alone moved 5 pixels both ways.
  const five = (
    quad: "front" | "rear",
    axis: "x" | "y",
    verdict: Verdict,
  ): [string, Draw, Verdict][] => [
    ["right", (w) => right(w), "pass"],
    ...[5, -5].map((by): [string, Draw, Verdict] => [
      `${quad} ${by} px in ${axis}`,
      alone(quad, axis === "x" ? by : 0, axis === "y" ? by : 0),
      verdict,
    ]),
  ];
  // These may name the state they are drawn in.
  const stated: [...(typeof poses)[number], number?][] = [
    [
      "an ordinary pose drawn wrong by a pixel or two",
      [1.7, -0.6, 0.4, 14, -9, 7],
      [
        ["right shifted 1.29, HUD in place", toward(1.29), "pass"],
        ["right shifted 1.29, HUD moved along", (w) => along(w, 1.29), "pass"],
        ["front alone moved 1 px", alone("front", 0, 1), "fail"],
        ["both shifted 1.6 px", offset(1.1314, 1.1314), "fail"],
        ["HUD a pixel wider", wideHud, "fail"],
      ],
    ],
    // In the pictures from here on every edge point shows its color change
    // within EDGE_TOLERANCE, so only the picture as a whole can refuse them. A
    // wrong one that one permitted shift draws cannot be told from a right one.
    [
      "a rear quad moved along y that one shift draws",
      [
        3.390427673417342, -0.3804436979724297, -2.011836212366743,
        -27.1222102419111, -7.164887153620313, 0,
      ],
      five("rear", "y", "pass"),
      1,
    ],
    [
      "a front quad moved in the world that no shift draws",
      [
        -4.0659276149542665, 0, -1.7702852637834314, -54.22311645896319,
        6.908718744250351, -26.49540807422968,
      ],
      [
        ["right", (w) => right(w), "pass"],
        ["front moved -0.3", (w) => moved(w, "front", -0.3), "fail"],
      ],
    ],
    [
      "a front quad moved along y that no shift draws",
      [
        3.7265762047500246, -0.2514402923413739, -0.6157505126277685,
        4.620063993902903, 5.687469104625038, -26.62797252956218,
      ],
      five("front", "y", "fail"),
    ],
    [
      "a rear quad moved along x that no shift draws",
      [
        0.3262506841338464, 0, -1.8658683788338064, -33.420778298015136,
        11.322803686523251, -8.590050623095618,
      ],
      five("rear", "x", "fail"),
    ],
    [
      "a rear quad moved along y that no shift draws",
      [
        3.096071386754547, 0, 3.2956332479583255, -48.367489224005254, 0,
        16.67056499825351,
      ],
      five("rear", "y", "fail"),
      2,
    ],
    [
      "a small front quad moved in the world that no shift draws",
      [6.647148269064328, 0, -1.7997062736189489, 46.956620631719304, 0, 0],
      [
        ["right", (w) => right(w), "pass"],
        ["front moved -0.3", (w) => moved(w, "front", -0.3), "fail"],
      ],
    ],
    [
      "a rear quad moved along x that one shift draws",
      [
        -2.3890709967301564, -2.7691903779139695, -2.177149290767102,
        -5.4794833019745965, -28.04251686345903, 8.445341870396092,
      ],
      five("rear", "x", "pass"),
      1,
    ],
    [
      "a larger rear quad moved along x that one shift draws",
      [
        0.4761165610869025, -3.072845585212505, -2.422569437149246,
        24.597285948506226, -15.354167730712408, 28.94180822602557,
      ],
      five("rear", "x", "pass"),
      1,
    ],
    [
      "a rear quad over most of the picture that one shift draws",
      [
        1.2041980410945587, -0.08934761401701152, -2.4995557682120966,
        2.5042811443583446, 0, 5.783931820552766,
      ],
      [
        ["right", (w) => right(w), "pass"],
        ["rear 5 px in y", alone("rear", 0, 5), "pass"],
      ],
    ],
    [
      "a tiny front quad moved in the world that no shift draws",
      [
        -6.147560798166115, -2.8041647294555627, -1.3620924678920268,
        -42.90669856029875, -8.60491504129251, -21.04887086015608,
      ],
      [
        ["right", (w) => right(w), "pass"],
        ["front moved 0.3", (w) => moved(w, "front"), "fail"],
      ],
      2,
    ],
  ];
  for (const [what, pose, pictures, step = 0] of [...poses, ...stated]) {
    const label = `history: ${what}`;
    if (!selected(label)) continue;
    const world = expectedWorld(step, pose);
    const model = makeModel(world);
    const failures = focusedFailures.length;
    for (const [name, draw, verdict, reason] of pictures)
      await focusedCheck(label, () => {
        const score = scorePicture(draw(world), model, step);
        const found: Verdict =
          score.interior || score.edges
            ? "fail"
            : score.unresolved
              ? "unknown"
              : "pass";
        assert.equal(
          found,
          verdict,
          `${label}: ${name} ${JSON.stringify(score)}`,
        );
        if (reason) assert.match(score.unresolved ?? "", reason, name);
      });
    if (focusedFailures.length !== failures) continue;
    passed++;
    console.log(`scored ${label}`);
  }
  return passed;
}

/**
 * Records altered so that evidence is contradicting or missing, one rule each.
 * The order neighbours that a right run can write must still pass.
 */
async function evidenceRuleControls(
  baseline: Map<Leg, Transcript>,
  scores: PictureScoreCache,
  deliveries: Pictures,
): Promise<number> {
  let passed = 0;
  async function control(
    label: string,
    leg: Leg,
    name: string,
    change: (t: Transcript) => void,
    verdict: Verdict,
    reason: RegExp,
    {
      overall = verdict,
      base = required(baseline.get(leg)),
      failing,
    }: { overall?: Verdict; base?: Transcript; failing?: string[] } = {},
  ): Promise<void> {
    if (!selected(label)) return;
    const transcript = copy(base);
    change(transcript);
    const report = await checkLeg(leg, transcript, scores);
    const checked = report.checks.find((c) => c.name === name);
    if (focus)
      console.log(`${label}: ${report.verdict}; ${JSON.stringify(checked)}`);
    const failures = focusedFailures.length;
    await focusedCheck(label, () => {
      assert.equal(
        checked?.verdict,
        verdict,
        `${label}: ${JSON.stringify(checked ?? report)}`,
      );
      assert.equal(
        report.verdict,
        overall,
        `${label}: ${JSON.stringify(report.checks.filter((c) => c.verdict !== "pass"))}`,
      );
      if (failing)
        assert.deepEqual(
          report.checks.filter((c) => c.verdict === "fail").map((c) => c.name),
          failing,
          label,
        );
      assertReason(report, name, reason, label);
    });
    if (focusedFailures.length !== failures) return;
    passed++;
    console.log(`${verdict} ${label} -> ${name}: ${checked?.reason}`);
  }
  const renumber = (t: Transcript) => {
    t.host.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  };
  const at = (t: Transcript, find: (r: HostRecord) => boolean) => {
    const index = t.host.findIndex(find);
    assert(index >= 0);
    return index;
  };
  // A row written where `before` stands, within the same engine frame.
  const insert = (
    t: Transcript,
    before: number,
    row: Partial<HostRecord> & { event: string },
  ) => {
    const neighbour = required(t.host[Math.min(before, t.host.length - 1)]);
    const { process_frame, physics_frame, us } = neighbour;
    t.host.splice(before, 0, {
      ordinal: 0,
      process_frame,
      physics_frame,
      us,
      ...row,
    });
    renumber(t);
  };
  const end = (r: HostRecord) => r.event === "end";

  for (const leg of baseline.keys())
    await control(
      `evidence: ${leg} host error row`,
      leg,
      "host-lifecycle",
      (t) => insert(t, at(t, end), { event: "error", reason: "host watchdog" }),
      "fail",
      /^host reported an error$/,
    );
  for (const [where, place] of [
    ["first", () => 0],
    ["after the end", (t: Transcript) => t.host.length],
  ] as const)
    await control(
      `evidence: host error row ${where}`,
      "live",
      "host-lifecycle",
      (t) => insert(t, place(t), { event: "error", reason: "host watchdog" }),
      "fail",
      /^host reported an error$/,
    );
  // The host's own failure path quits without an end row.
  await control(
    "evidence: host error row in place of the end",
    "no-send",
    "host-lifecycle",
    (t) => {
      const index = at(t, end);
      t.host.splice(index, 1);
      insert(t, index, { event: "error", reason: "host watchdog" });
    },
    "fail",
    /^host reported an error$/,
  );

  const attempt = (extra: Partial<HostRecord> = {}) => ({
    event: "refused",
    // The host reads the scene into every refusal row.
    ...expectedWorld(0),
    ...meshEvidence(expectedWorld(0)),
    adapter_reason: "missing camera",
    session_id: "session",
    frame: 10_000,
    reason: "rigid3d-invalid-view",
    ...extra,
  });
  const beforeInvalidation = (r: HostRecord) =>
    !!r.cause?.startsWith("invalidate-");
  for (const [leg, where, find] of [
    ["live", "before the end", end],
    ["unarmed-peer", "before the end", end],
    ["invalid-camera", "before the invalidation", beforeInvalidation],
    ["invalid-geometry", "before the invalidation", beforeInvalidation],
  ] as const)
    await control(
      `evidence: ${leg} invalid-view refusal ${where}`,
      leg,
      "host-lifecycle",
      (t) => {
        // The unarmed host registers nothing until a state row says otherwise.
        if (leg === "unarmed-peer")
          insert(t, at(t, end), { event: "state", cause: "initial" });
        insert(t, at(t, find), attempt());
      },
      "fail",
      /^capture refused the registered view as invalid$/,
    );
  await control(
    "evidence: invalid-view refusal before the first registration",
    "live",
    "host-lifecycle",
    (t) =>
      insert(
        t,
        at(t, (r) => r.event === "state"),
        attempt(),
      ),
    "pass",
    /completed disarm/,
  );
  const failed = (extra: Partial<HostRecord> = {}) =>
    attempt({ reason: "capture-failure", ...extra });
  const lastSend = (t: Transcript) =>
    required(
      t.live
        .flatMap((c) => c.records)
        .filter((r) => r.sent)
        .at(-1),
    );
  // Moves the last send's delivery callback, and every later row of its
  // connection with it, to the frame of the failed attempt.
  const deliverLate = (t: Transcript) => {
    const send = lastSend(t);
    const records = required(
      t.live.find((c) => c.records.includes(send)),
    ).records;
    for (const row of records.slice(records.indexOf(send))) {
      row.frame = 10_000;
      if (row.sent) row.sent.delivery_frame = 10_000;
    }
    assert(send.sent);
    return send.sent;
  };
  await control(
    "evidence: capture failure with the view registered",
    "live",
    "host-lifecycle",
    (t) => insert(t, at(t, end), failed()),
    "pass",
    /completed disarm/,
  );
  // An older picture may go out on the callback of the failed attempt.
  await control(
    "evidence: capture failure on an older picture's delivery frame",
    "live",
    "host-lifecycle",
    (t) => {
      deliverLate(t);
      insert(t, at(t, end), failed());
    },
    "pass",
    /completed disarm/,
  );
  for (const event of ["sample", "selected"] as const)
    await control(
      `evidence: capture failure for a ${event} attempt`,
      "live",
      "host-lifecycle",
      (t) => {
        const row = structuredClone(
          required(t.host.find((r) => r.event === event)),
        );
        insert(t, at(t, end), { ...row, frame: 10_000 });
        insert(t, at(t, end), failed());
      },
      "fail",
      /^capture failure for an attempt that was sampled or selected$/,
    );
  for (const event of ["sample", "selected", "sample_dropped"] as const)
    for (const session_id of ["session", "wrong"])
      await control(
        `evidence: capture failure for an unsent ${event} frame, session ${session_id}`,
        "live",
        "host-lifecycle",
        (t) => {
          const row = structuredClone(
            required(t.host.find((r) => r.event === "sample")),
          );
          insert(t, at(t, end), { ...row, event, frame: 10_000 });
          insert(t, at(t, end), failed({ session_id }));
        },
        "fail",
        /^capture failure for an attempt that was sampled or selected$/,
      );
  for (const session_id of ["session", "wrong"])
    await control(
      `evidence: two capture failures on one frame, session ${session_id}`,
      "live",
      "host-lifecycle",
      (t) => {
        insert(t, at(t, end), failed());
        insert(t, at(t, end), failed({ session_id }));
      },
      "fail",
      /^capture failure for an attempt with another refusal$/,
    );
  await control(
    "evidence: capture failure for a sent attempt",
    "live",
    "host-lifecycle",
    (t) => {
      deliverLate(t).sample_frame = 10_000;
      insert(t, at(t, end), failed());
    },
    "fail",
    /^capture failure for an attempt that was sent$/,
  );
  await control(
    "evidence: capture failure with an unattributed send",
    "live",
    "host-lifecycle",
    (t) => {
      const { sent } = lastSend(t);
      assert(sent);
      delete sent.sample_frame;
      insert(t, at(t, end), failed());
    },
    "unknown",
    /^missing live send sample frame$/,
  );
  await control(
    "evidence: capture failure before the first registration",
    "live",
    "host-lifecycle",
    (t) =>
      insert(
        t,
        at(t, (r) => r.event === "state"),
        failed(),
      ),
    "fail",
    /^capture failure with no view registered$/,
  );
  await control(
    "evidence: capture failure on a host that registers no view",
    "unarmed-peer",
    "host-lifecycle",
    (t) => insert(t, at(t, end), failed()),
    "fail",
    /^capture failure with no view registered$/,
  );
  await control(
    "evidence: unexpected refusal reason",
    "live",
    "host-lifecycle",
    (t) => insert(t, at(t, end), attempt({ reason: "device-lost" })),
    "fail",
    /^unexpected capture refusal reason device-lost$/,
  );
  await control(
    "evidence: unexpected refusal reason before the first registration",
    "live",
    "host-lifecycle",
    (t) =>
      insert(
        t,
        at(t, (r) => r.event === "state"),
        attempt({ reason: "device-lost" }),
      ),
    "fail",
    /^unexpected capture refusal reason device-lost$/,
  );
  for (const field of ["reason", "frame", "session_id"] as const)
    await control(
      `evidence: refusal without ${field}`,
      "live",
      "host-lifecycle",
      (t) => {
        const row = attempt({ reason: "capture-failure" });
        delete (row as Partial<HostRecord>)[field];
        insert(t, at(t, end), row);
      },
      "unknown",
      /^refused row \d+ lacks reason, frame or session$/,
    );

  for (const [what, extra] of [
    ["no transition", {}],
    ["a none transition", { transition: "none" }],
    ["a text pressed", { pressed: "false" as unknown as boolean }],
  ] as const)
    await control(
      `evidence: pick row without pressed, ${what}`,
      "live",
      "host-lifecycle",
      (t) =>
        insert(t, at(t, end), {
          event: "pick",
          recipient: "front",
          button: 1,
          position: [320, 180],
          ...extra,
        }),
      "unknown",
      /^pick row \d+ lacks a boolean pressed$/,
    );
  const picks = (t: Transcript) =>
    t.host.filter((r) => r.event === "pick" && r.pressed === true);
  const unclassify = (t: Transcript, n = 0) => {
    delete required(picks(t)[n]).pressed;
  };
  const extraPick = (t: Transcript, extra: Partial<HostRecord>) =>
    insert(t, at(t, end), {
      event: "pick",
      recipient: "front",
      button: 1,
      position: [320, 180],
      ...extra,
    });
  const without = /^pick row \d+ lacks a boolean pressed$/;
  const pickChecks = [
    "pick-coordinates",
    "recipients",
    "one-transition-per-press",
  ];
  // The recorded press keeps its transition and loses only its button state.
  for (const name of ["host-lifecycle", ...pickChecks])
    await control(
      `evidence: pick row without pressed, a state transition, ${name}`,
      "live",
      name,
      (t) => unclassify(t),
      "unknown",
      without,
      { failing: [] },
    );
  const ordered =
    /^classified presses are not an ordered part of the scripted three$/;
  const faults: [string, (press: HostRecord) => void][] = [
    [
      "recipient",
      (r) => {
        r.recipient = "front";
      },
    ],
    [
      "point",
      (r) => {
        r.position = [340, 180];
      },
    ],
    [
      "button",
      (r) => {
        r.button = 2;
      },
    ],
    [
      "state version",
      (r) => {
        r.transition = Number(required(r.transition)) + 1;
      },
    ],
    [
      "callback frame",
      (r) => {
        r.physics_frame++;
      },
    ],
  ];
  for (const [what, fault] of faults)
    for (const name of pickChecks)
      await control(
        `evidence: pick row without pressed, a classified press with a wrong ${what}, ${name}`,
        "live",
        name,
        (t) => {
          unclassify(t);
          fault(required(picks(t)[0]));
        },
        "fail",
        ordered,
      );
  for (const [what, position] of [
    ["a text position", "bad"],
    ["a one-number position", [340]],
    ["a three-number position", [180, 180, 0]],
  ] as const)
    for (const name of pickChecks)
      await control(
        `evidence: pick row without pressed, a classified press with ${what}, ${name}`,
        "live",
        name,
        (t) => {
          unclassify(t);
          required(picks(t)[0]).position =
            position as unknown as HostRecord["position"];
        },
        "unknown",
        without,
        { failing: [] },
      );
  for (const [what, fault] of faults.filter(
    ([what]) => what === "recipient" || what === "button",
  ))
    for (const name of pickChecks)
      await control(
        `evidence: pick row without pressed, a classified press with a text position and a wrong ${what}, ${name}`,
        "live",
        name,
        (t) => {
          unclassify(t);
          const press = required(picks(t)[0]);
          press.position = "bad" as unknown as HostRecord["position"];
          fault(press);
        },
        "fail",
        ordered,
      );
  // A transition of "none" says the pick changed nothing; an absent one says
  // nothing.
  const tooFew = /^fewer than 3 picks for 3 scripted presses$/;
  for (const name of pickChecks) {
    await control(
      `evidence: pick row without pressed, a classified press with a none transition, ${name}`,
      "live",
      name,
      (t) => {
        unclassify(t);
        required(picks(t)[0]).transition = "none";
      },
      "fail",
      ordered,
    );
    await control(
      `evidence: pick row without pressed and a none transition among three picks, ${name}`,
      "live",
      name,
      (t) => {
        const row = required(picks(t)[0]);
        delete row.pressed;
        row.transition = "none";
      },
      "fail",
      tooFew,
    );
    await control(
      `evidence: pick row without pressed and a none transition beside three presses, ${name}`,
      "live",
      name,
      (t) => extraPick(t, { transition: "none" }),
      "unknown",
      without,
      { failing: [] },
    );
  }
  for (const [what, spoil] of [
    ["", () => {}],
    [
      ", another without its button",
      (t: Transcript) => {
        delete required(picks(t)[0]).button;
      },
    ],
  ] as const)
    await control(
      `evidence: a press with a none transition${what}`,
      "live",
      "one-transition-per-press",
      (t) => {
        required(picks(t)[1]).transition = "none";
        spoil(t);
      },
      "fail",
      /^press 2 changed no state$/,
    );
  await control(
    "evidence: a press without its transition",
    "live",
    "one-transition-per-press",
    (t) => {
      delete required(picks(t)[1]).transition;
    },
    "unknown",
    /^press 2 lacks transition version$/,
    { failing: [] },
  );
  // Frames that both rows carry hold a press to its state row, with or without
  // the transition. A press that lacks its transition, its recipient or a
  // callback frame contradicts nothing: it is unknown, as where all presses are
  // classified and the guarded reader answers.
  const untransitioned = (t: Transcript) => {
    unclassify(t);
    const press = required(picks(t)[0]);
    delete press.transition;
    return press;
  };
  for (const name of pickChecks) {
    await control(
      `evidence: pick row without pressed, a classified press without its transition, ${name}`,
      "live",
      name,
      (t) => {
        untransitioned(t);
      },
      "unknown",
      without,
      { failing: [] },
    );
    for (const field of ["process_frame", "physics_frame"] as const) {
      await control(
        `evidence: pick row without pressed, a classified press without its transition, another ${field}, ${name}`,
        "live",
        name,
        (t) => {
          untransitioned(t)[field] += 5;
        },
        "fail",
        ordered,
      );
      await control(
        `evidence: pick row without pressed, a classified press without its transition or ${field}, ${name}`,
        "live",
        name,
        (t) => {
          delete (untransitioned(t) as Partial<HostRecord>)[field];
        },
        "unknown",
        without,
        { failing: [] },
      );
    }
    for (const field of [
      "recipient",
      "process_frame",
      "physics_frame",
    ] as const)
      await control(
        `evidence: pick row without pressed, a classified press without its ${field}, ${name}`,
        "live",
        name,
        (t) => {
          unclassify(t);
          delete (required(picks(t)[0]) as Partial<HostRecord>)[field];
        },
        "unknown",
        without,
        { failing: [] },
      );
  }
  for (const name of pickChecks) {
    await control(
      `evidence: pick row without pressed beside four classified presses, ${name}`,
      "live",
      name,
      (t) => {
        extraPick(t, {});
        extraPick(t, { pressed: true });
      },
      "fail",
      /^more than 3 picks are presses or changed state$/,
    );
    await control(
      `evidence: pick row without pressed, too few picks, ${name}`,
      "live",
      name,
      (t) => {
        unclassify(t);
        t.host.splice(t.host.indexOf(required(picks(t)[0])), 1);
        renumber(t);
      },
      "fail",
      tooFew,
    );
    await control(
      `evidence: pick row without pressed changing state beside three presses, ${name}`,
      "live",
      name,
      (t) => extraPick(t, { transition: 99 }),
      "fail",
      /^more than 3 picks are presses or changed state$/,
    );
  }
  await control(
    "evidence: pick row without pressed beside a release that changed state",
    "live",
    "one-transition-per-press",
    (t) => {
      extraPick(t, {});
      extraPick(t, { pressed: false, transition: 99 });
    },
    "fail",
    /^non-press pick changed state$/,
  );
  // The sabotage leg presses its third point at the centre.
  for (const name of ["recipients", "one-transition-per-press"])
    await control(
      `evidence: center-stuck pick row without pressed, ${name}`,
      "center-stuck",
      name,
      (t) => unclassify(t),
      "unknown",
      without,
    );

  // Moves rows, in their order, to just before or after the row `find` names.
  const move = (
    t: Transcript,
    rows: HostRecord[],
    find: (r: HostRecord) => boolean,
    side: "before" | "after",
  ) => {
    for (const row of rows) t.host.splice(t.host.indexOf(row), 1);
    t.host.splice(at(t, find) + (side === "after" ? 1 : 0), 0, ...rows);
    renumber(t);
  };
  // A driver moves or presses only after the sample of the picture it names was
  // written. Callbacks moved to an earlier place bring that sample with them,
  // and the samples taken before it. They are written before the first of the
  // rows, or before `next` when that row has to stay right ahead of them.
  const samplesFirst = (
    t: Transcript,
    rows: HostRecord[],
    next?: HostRecord,
  ) => {
    let last = -1;
    for (const message of rows) {
      if (message.kind !== "move" && message.kind !== "down") continue;
      if (message.event !== "track_message") continue;
      const send = required(
        t.driver.find((r) => r.event === "send" && r.seq === message.seq),
      );
      const ready = required(
        t.receiver.find(
          (r) => r.event === "ready" && r.seq === required(send.ready).seq,
        ),
      );
      last = Math.max(
        last,
        t.host.findIndex(
          (r) => r.event === "sample" && r.frame === ready.frame,
        ),
      );
    }
    const first = Math.min(...rows.map((r) => t.host.indexOf(r)));
    const crossed = t.host.slice(first, last + 1);
    // A sample carries its state's version, so it cannot cross a state change.
    if (crossed.some((r) => r.event === "state")) return;
    const taken = crossed.filter((r) => r.event === "sample");
    if (!taken.length) return;
    for (const sample of taken) t.host.splice(t.host.indexOf(sample), 1);
    const to = t.host.indexOf(next ?? rows[0]);
    // No physics step ran in their new place. The capture frame stays tied to
    // the process frame.
    for (const sample of taken)
      sample.physics_frame = required(t.host[to - 1]).physics_frame;
    t.host.splice(to, 0, ...taken);
    // A host's rows never go back a process frame.
    if (next)
      next.process_frame = Math.max(
        next.process_frame,
        ...taken.map((sample) => sample.process_frame),
      );
    renumber(t);
  };
  const nth = (t: Transcript, find: (r: HostRecord) => boolean, n: number) =>
    required(t.host.filter(find)[n]);
  const closed = (r: HostRecord) => r.event === "closed";

  for (const leg of ["invalid-camera", "invalid-geometry"] as const) {
    const first = (t: Transcript) => nth(t, closed, 0);
    await control(
      `evidence: ${leg} first closure after the invalidation`,
      leg,
      "refusal",
      (t) => move(t, [first(t)], beforeInvalidation, "after"),
      "fail",
      /^first gesture closure followed the invalidation$/,
    );
    await control(
      `evidence: ${leg} first closure right before the invalidation`,
      leg,
      "refusal",
      (t) => move(t, [first(t)], beforeInvalidation, "before"),
      "pass",
      /refused attempts before restore/,
    );
    await control(
      `evidence: ${leg} first closure missing`,
      leg,
      "refusal",
      (t) => {
        t.host.splice(t.host.indexOf(first(t)), 1);
        renumber(t);
      },
      "unknown",
      /^missing first gesture closure before invalidation$/,
    );
    await control(
      `evidence: ${leg} first closure incomplete`,
      leg,
      "refusal",
      (t) => {
        delete first(t).flushed;
      },
      "unknown",
      /^incomplete barrier evidence at ordinal \d+$/,
    );
    await control(
      `evidence: ${leg} first closure not ok`,
      leg,
      "refusal",
      (t) => {
        first(t).ok = false;
      },
      "fail",
      /^failed closure barrier at ordinal \d+$/,
    );
  }

  const ingressMove = (r: HostRecord) =>
    r.event === "ingress" && r.kind === "move";
  const trackMove = (r: HostRecord) =>
    r.event === "track_message" && r.kind === "move";
  const received = (t: Transcript, message: HostRecord) =>
    required(
      t.host.find(
        (r) =>
          r.event === "track_received" &&
          r.source === message.source &&
          r.source_ordinal === message.source_ordinal,
      ),
    );
  for (const leg of [
    "live",
    "direct",
    "local-reference",
    "delay",
    "fault-none",
    "invalid-camera",
    "invalid-geometry",
    "center-stuck",
  ] as const)
    for (const gesture of [1, 2]) {
      const previous = (t: Transcript) => nth(t, closed, gesture - 1);
      const ingress = (t: Transcript) => [nth(t, ingressMove, gesture)];
      const callbacks = (t: Transcript) => {
        const message = nth(t, trackMove, gesture);
        return [message, received(t, message)];
      };
      const move_ = `evidence: ${leg} move ${gesture + 1}`;
      await control(
        `${move_} ingress before closure ${gesture}`,
        leg,
        "closure",
        (t) => {
          const close = previous(t);
          move(t, ingress(t), (r) => r === close, "before");
        },
        "fail",
        new RegExp(`^move ${gesture + 1} preceded closure ${gesture}$`),
      );
      // The local reference has no track.
      if (leg === "local-reference") {
        await control(
          `${move_} right after closure ${gesture}`,
          leg,
          "closure",
          (t) => {
            const close = previous(t);
            move(t, ingress(t), (r) => r === close, "after");
          },
          "pass",
          /closures$/,
        );
        continue;
      }
      for (const [what, rows] of [
        ["callbacks", callbacks],
        ["message", (t: Transcript) => [callbacks(t)[0]]],
        ["received result", (t: Transcript) => [callbacks(t)[1]]],
      ] as const)
        await control(
          `${move_} ${what} before closure ${gesture}`,
          leg,
          "closure",
          (t) => {
            const close = previous(t);
            move(t, rows(t), (r) => r === close, "before");
          },
          "fail",
          new RegExp(
            `^move callbacks of gesture ${gesture + 1} preceded closure ${gesture}$`,
          ),
        );
      // An invalid leg's driver pauses after gesture 1 and is resumed only after
      // the invalidation, restore and registration. So no right run has move 2
      // here, ahead of the sample of the picture it names, and that sample
      // cannot cross the invalidation to come with it.
      const afterPause =
        (leg === "invalid-camera" || leg === "invalid-geometry") &&
        gesture === 1;
      await control(
        `${move_} right after closure ${gesture}`,
        leg,
        "closure",
        (t) => {
          const close = previous(t);
          const moved = [...callbacks(t), ...ingress(t)];
          move(t, moved, (r) => r === close, "after");
          samplesFirst(t, moved, close);
          if (!afterPause)
            assert.equal(t.host.indexOf(moved[0]), t.host.indexOf(close) + 1);
        },
        afterPause ? "fail" : "pass",
        afterPause
          ? /^a move reached the host before the sample of the picture it names$/
          : /closures$/,
      );
    }

  const unjudged = /: missing evidence to judge the order$/;
  for (const [what, find] of [
    ["move 2 ingress", (t: Transcript) => nth(t, ingressMove, 1)],
    ["move 2 message", (t: Transcript) => nth(t, trackMove, 1)],
    [
      "move 2 received result",
      (t: Transcript) => received(t, nth(t, trackMove, 1)),
    ],
    [
      "move 1 received result",
      (t: Transcript) => received(t, nth(t, trackMove, 0)),
    ],
    ["closure 3", (t: Transcript) => nth(t, closed, 2)],
    [
      "release 1",
      (t: Transcript) =>
        nth(t, (r) => r.event === "ingress" && r.kind === "up", 0),
    ],
  ] as const)
    await control(
      `evidence: ${what} without its ordinal`,
      "live",
      "closure",
      (t) => {
        delete (find(t) as Partial<HostRecord>).ordinal;
      },
      "unknown",
      unjudged,
    );
  await control(
    "evidence: press 2 ingress without its ordinal",
    "live",
    "closure",
    (t) => {
      delete (
        nth(
          t,
          (r) => r.event === "ingress" && r.kind === "down",
          1,
        ) as Partial<HostRecord>
      ).ordinal;
    },
    "unknown",
    unjudged,
  );
  for (const [what, find] of [
    [
      "release 1",
      (t: Transcript) =>
        nth(t, (r) => r.event === "ingress" && r.kind === "up", 0),
    ],
    ["closure 1", (t: Transcript) => nth(t, closed, 0)],
  ] as const) {
    const unframe = (t: Transcript) => {
      delete (find(t) as Partial<HostRecord>).physics_frame;
    };
    await control(
      `evidence: ${what} without its physics frame`,
      "live",
      "closure",
      unframe,
      "unknown",
      unjudged,
    );
    await control(
      `evidence: ${what} without its physics frame, release not seen`,
      "live",
      "closure",
      (t) => {
        unframe(t);
        nth(t, closed, 0).release_seen = false;
      },
      "fail",
      /^closure 1 did not follow release and a full physics frame$/,
    );
  }
  await control(
    "evidence: direct drain without its ordinal",
    "direct",
    "closure",
    (t) => {
      delete (nth(t, (r) => r.event === "drained", 0) as Partial<HostRecord>)
        .ordinal;
    },
    "unknown",
    /^closure 3 and the drain: missing evidence to judge the order$/,
  );
  await control(
    "evidence: direct drain without its ordinal and not ok",
    "direct",
    "closure",
    (t) => {
      const row = nth(t, (r) => r.event === "drained", 0);
      row.ok = false;
      delete (row as Partial<HostRecord>).ordinal;
    },
    "fail",
    /^failed closure barrier at ordinal undefined$/,
  );
  for (const leg of ["invalid-camera", "invalid-geometry"] as const)
    await control(
      `evidence: ${leg} first closure without its ordinal`,
      leg,
      "refusal",
      (t) => {
        delete (nth(t, closed, 0) as Partial<HostRecord>).ordinal;
      },
      "unknown",
      /^missing order evidence for the first gesture closure$/,
    );

  {
    // A next gesture that stands before the previous closure is a fault, unless
    // the driver waited and the host got the release too late to close first.
    const ingressOf = (kind: string) => (r: HostRecord) =>
      r.event === "ingress" && r.kind === kind;
    const release = (t: Transcript, g: number) => nth(t, ingressOf("up"), g);
    const closure = (t: Transcript, g: number) => nth(t, closed, g);
    const moveIn = (t: Transcript, g: number) =>
      nth(t, ingressOf("move"), g + 1);
    const downIn = (t: Transcript, g: number) =>
      nth(t, ingressOf("down"), g + 1);
    const callbacksOf = (t: Transcript, kind: string, g: number) => {
      const message = nth(
        t,
        (r) => r.event === "track_message" && r.kind === kind,
        g + 1,
      );
      return [received(t, message), message];
    };
    const send = (t: Transcript, index: number) =>
      required(
        t.driver.filter(
          (r) =>
            r.event === "send" &&
            (r.kind === "move" || r.kind === "down" || r.kind === "up"),
        )[index],
      );
    // The driver waits over complete deliveries before its next move; a
    // gesture delivers one picture of its own.
    const waited = (...waits: number[]) => {
      const builder = new Builder("live", deliveries);
      builder.waits = waits;
      return builder.run();
    };
    const ten = { base: await waited(9) };
    const nine = { base: await waited(8) };
    const tenBeforeThird = { base: await waited(0, 9) };
    // The ready pictures between the release send of gesture `g` and the next move.
    const between = (t: Transcript, g = 0) => {
      const from = required(send(t, 3 * g + 2).journal_offset);
      const to = required(send(t, 3 * g + 3).journal_offset);
      return t.receiver.filter(
        (r) =>
          r.event === "ready" &&
          required(r.end_offset) > from &&
          required(r.end_offset) <= to,
      );
    };
    // A frame position relative to the release of gesture `g`. Its process frame
    // is raised where a sample ahead of the closure is later than that: a host's
    // rows never go back a process frame.
    const stamp = (
      t: Transcript,
      rows: HostRecord[],
      process: number,
      physics: number,
      g = 0,
    ) => {
      const from = release(t, g);
      const sampled = t.host
        .slice(t.host.indexOf(from), t.host.indexOf(closure(t, g)))
        .filter((r) => r.event === "sample")
        .at(-1);
      const base = Math.max(
        from.process_frame,
        (sampled?.process_frame ?? 0) - 1,
      );
      for (const row of rows) {
        row.process_frame = base + process;
        row.physics_frame = from.physics_frame + physics;
      }
    };
    // Puts `rows` before closure `g`, in the same frames as the closure.
    const early = (t: Transcript, rows: HostRecord[], g = 0) => {
      const close = closure(t, g);
      move(t, rows, (r) => r === close, "before");
      samplesFirst(t, rows);
      stamp(t, [...rows, close], 1, 1, g);
      // A selection is delivered late, here after the closure.
      for (const row of t.host.slice(t.host.indexOf(close) + 1))
        if (row.event === "selected")
          row.process_frame = Math.max(row.process_frame, close.process_frame);
    };
    const framesInOrder = (t: Transcript) => {
      for (const [i, row] of t.host.entries())
        assert(
          i === 0 || row.process_frame >= t.host[i - 1].process_frame,
          `process frame goes back at ordinal ${row.ordinal}`,
        );
    };
    const tooLate = ": the release arrived too late to judge the order$";
    const unproven = ": missing evidence to judge the order$";
    const due = ", which had its frames to be written$";
    const rules = [
      {
        what: "move ingress",
        label: "^move 2 preceded closure 1",
        rows: (t: Transcript) => [moveIn(t, 0)],
      },
      {
        what: "move callbacks",
        label: "^move callbacks of gesture 2 preceded closure 1",
        rows: (t: Transcript) => callbacksOf(t, "move", 0),
      },
      {
        what: "press",
        label: "^press 2 preceded closure 1",
        // What a right host writes when the whole next gesture overtakes it.
        rows: (t: Transcript) => {
          Object.assign(closure(t, 0), { neutral: false, ok: false });
          return [
            ...callbacksOf(t, "move", 0),
            moveIn(t, 0),
            ...callbacksOf(t, "down", 0),
            downIn(t, 0),
          ];
        },
      },
    ];
    for (const [name, options, g, count] of [
      ["ten pictures", ten, 0, 10],
      ["nine pictures", nine, 0, 9],
      ["ten pictures before the third gesture", tenBeforeThird, 1, 10],
    ] as const)
      await control(
        `late-release: live ${name} in the order a right run writes`,
        "live",
        "closure",
        (t) =>
          assert.equal(new Set(between(t, g).map((r) => r.seq)).size, count),
        "pass",
        /closures$/,
        options,
      );
    for (const { what, label, rows } of rules) {
      // Track callbacks follow their iteration's draw; ingress can precede it.
      const callbacks = what === "move callbacks";
      const track = (r: HostRecord) => r.event.startsWith("track_");
      // The press case isolates the press rule: its callbacks ran in an
      // iteration in which the closure was not yet due.
      const place = (
        t: Transcript,
        moved: HostRecord[],
        process: number,
        physics: number,
      ) => {
        stamp(t, moved, process, physics);
        if (what === "press") stamp(t, moved.filter(track), 1, 1);
      };
      const inTime = callbacks
        ? (["fail", due] as const)
        : (["unknown", tooLate] as const);
      const cases: [
        string,
        (t: Transcript, moved: HostRecord[]) => void,
        Verdict,
        string,
        { overall?: Verdict; base?: Transcript }?,
      ][] = [
        ["release late", framesInOrder, "unknown", tooLate],
        ["driver did not wait", () => {}, "fail", "$", nine],
        [
          "driver saw one picture twice",
          (t) => {
            const [first, second] = between(t);
            second.seq = first.seq;
          },
          "fail",
          "$",
        ],
        [
          "a picture before the release",
          (t) => {
            between(t)[0].end_offset =
              required(send(t, 2).journal_offset) - 0.5;
          },
          "fail",
          "$",
        ],
        [
          "a picture after the next move",
          (t) => {
            between(t)[0].end_offset =
              required(send(t, 3).journal_offset) + 0.5;
          },
          "fail",
          "$",
        ],
        [
          "picture offset missing",
          (t) => {
            delete (between(t)[0] as Partial<ReceiverRecord>).end_offset;
          },
          "unknown",
          unproven,
        ],
        [
          "release send of another kind",
          (t) => {
            send(t, 2).kind = "down";
          },
          "unknown",
          unproven,
          { ...ten, overall: "fail" },
        ],
        [
          "move send missing",
          (t) => {
            t.driver.splice(t.driver.indexOf(send(t, 3)), 1);
          },
          "unknown",
          unproven,
          { ...ten, overall: "fail" },
        ],
        [
          "move offset missing",
          (t) => {
            delete send(t, 3).journal_offset;
          },
          "unknown",
          unproven,
        ],
        [
          "steps of one iteration",
          (t, moved) => {
            place(t, moved, 9, 9);
            stamp(t, [closure(t, 0)], 10, 10);
          },
          ...inTime,
        ],
        [
          "more steps than one iteration",
          (t, moved) => {
            place(t, moved, 10, 10);
            stamp(t, [closure(t, 0)], 11, 11);
          },
          "fail",
          due,
        ],
        [
          "closure in an earlier iteration",
          (t, moved) => place(t, moved, 2, 2),
          "fail",
          due,
        ],
        ...(
          [
            ["an earlier iteration ran the step", 1, 2, "fail", due],
            ["an earlier iteration ran no step", 1, 1, ...inTime],
            ["the step ran in the same iteration", 2, 2, ...inTime],
          ] as const
        ).map(
          ([name, process, physics, verdict, tail]) =>
            [
              name,
              (t: Transcript, moved: HostRecord[]) => {
                place(t, moved, 2, 3);
                stamp(t, [closure(t, 0)], 3, 4);
                insert(t, t.host.indexOf(moved[0]), { event: "probe" });
                const probe = required(t.host.find((r) => r.event === "probe"));
                stamp(t, [probe], process, physics);
              },
              verdict,
              tail,
            ] satisfies (typeof cases)[number],
        ),
        [
          "two steps after the release, in the closure's iteration",
          (t, moved) => {
            place(t, moved, 1, 2);
            stamp(t, [closure(t, 0)], 1, 2);
          },
          ...inTime,
        ],
        [
          "release offset missing",
          (t) => {
            delete send(t, 2).journal_offset;
          },
          "unknown",
          unproven,
        ],
        [
          "picture identity missing",
          (t) => {
            delete between(t)[0].stream_id;
          },
          "unknown",
          unproven,
        ],
        [
          "host frames missing",
          (_t, moved) => {
            for (const row of moved)
              delete (row as Partial<HostRecord>).physics_frame;
          },
          "unknown",
          unproven,
        ],
        [
          "release offset missing, closure due",
          (t, moved) => {
            delete send(t, 2).journal_offset;
            place(t, moved, 10, 10);
            stamp(t, [closure(t, 0)], 11, 11);
          },
          "fail",
          due,
        ],
        [
          "driver did not wait, host frames missing",
          (_t, moved) => {
            for (const row of moved)
              delete (row as Partial<HostRecord>).physics_frame;
          },
          "fail",
          "$",
          nine,
        ],
      ];
      for (const [name, change, verdict, tail, options = ten] of cases)
        await control(
          `late-release: live ${what}, ${name}`,
          "live",
          "closure",
          (t) => {
            const moved = rows(t);
            early(t, moved);
            change(t, moved);
          },
          verdict,
          new RegExp(label + tail),
          options,
        );
    }
    // Each proof reads only its own frames. Both move callbacks, then the
    // closure, stand two physics steps after the release.
    const framed = (
      label: string,
      moved: (t: Transcript) => HostRecord[],
      spoil: (t: Transcript, rows: HostRecord[]) => void,
      verdict: Verdict,
      reason: RegExp,
    ) =>
      control(
        `late-release: live ${label}`,
        "live",
        "closure",
        (t) => {
          const rows = moved(t);
          early(t, rows);
          stamp(t, rows, 1, 2);
          stamp(t, [closure(t, 0)], 1, 2);
          spoil(t, rows);
        },
        verdict,
        reason,
        ten,
      );
    const callbacks = (t: Transcript) => callbacksOf(t, "move", 0);
    const proven = new RegExp(
      `^move callbacks of gesture 2 preceded closure 1${due}`,
    );
    const unframed = new RegExp(
      `^move callbacks of gesture 2 preceded closure 1${unproven}`,
    );
    const drop = (
      rows: HostRecord[],
      field: "process_frame" | "physics_frame",
    ) => {
      for (const row of rows) delete (row as Partial<HostRecord>)[field];
    };
    for (const [what, spoil] of [
      [
        "release process frame",
        (t: Transcript) => drop([release(t, 0)], "process_frame"),
      ],
      [
        "closure process frame",
        (t: Transcript) => drop([closure(t, 0)], "process_frame"),
      ],
      [
        "closure physics frame",
        (t: Transcript) => drop([closure(t, 0)], "physics_frame"),
      ],
      [
        "callback process frames",
        (_t: Transcript, rows: HostRecord[]) => drop(rows, "process_frame"),
      ],
    ] as const)
      await framed(
        `move callbacks due, without the ${what}`,
        callbacks,
        spoil,
        "fail",
        proven,
      );
    // The closure's own order with its release reads that frame first.
    await framed(
      "move callbacks due, without the release physics frame",
      callbacks,
      (t) => drop([release(t, 0)], "physics_frame"),
      "unknown",
      /^closure 1 and its release: missing evidence to judge the order$/,
    );
    await framed(
      "move callbacks due, without the callback physics frames",
      callbacks,
      (_t, rows) => drop(rows, "physics_frame"),
      "unknown",
      unframed,
    );
    // Ingress can precede its iteration's draw, so only the other proofs remain.
    const proofs: [string, (t: Transcript, rows: HostRecord[]) => void][] = [
      [
        "from an earlier iteration of the closure, without its physics frame",
        (t, rows) => {
          stamp(t, rows, 2, 1);
          stamp(t, [closure(t, 0)], 1, 1);
          drop([closure(t, 0)], "physics_frame");
        },
      ],
      [
        "after more steps than one iteration, without the closure process frame",
        (t, rows) => {
          stamp(t, rows, 10, 10);
          stamp(t, [closure(t, 0)], 11, 11);
          drop([closure(t, 0)], "process_frame");
        },
      ],
      [
        "after an iteration that ran the step, without the closure process frame",
        (t, rows) => {
          stamp(t, rows, 2, 3);
          stamp(t, [closure(t, 0)], 3, 4);
          drop([closure(t, 0)], "process_frame");
          insert(t, t.host.indexOf(rows[0]), { event: "probe" });
          stamp(t, [required(t.host.find((r) => r.event === "probe"))], 1, 2);
        },
      ],
    ];
    for (const [what, spoil] of proofs)
      await framed(
        `move ingress due ${what}`,
        (t) => [moveIn(t, 0)],
        spoil,
        "fail",
        new RegExp(`^move 2 preceded closure 1${due}`),
      );
    // A null frame is missing too, not an iteration before the row's.
    await framed(
      "move ingress, a null closure process frame",
      (t) => [moveIn(t, 0)],
      (t) => {
        closure(t, 0).process_frame = null as unknown as number;
      },
      "unknown",
      new RegExp(`^move 2 preceded closure 1${unproven}`),
    );
    await control(
      "late-release: live move ingress, third gesture",
      "live",
      "closure",
      (t) => early(t, [moveIn(t, 1)], 1),
      "unknown",
      new RegExp(`^move 3 preceded closure 2${tooLate}`),
      tenBeforeThird,
    );
    await control(
      "late-release: live move ingress ahead of the release",
      "live",
      "closure",
      (t) => {
        const row = moveIn(t, 0);
        const up = release(t, 0);
        move(t, [row], (r) => r === up, "before");
        stamp(t, [row], 0, 0);
      },
      "fail",
      /^move 2 preceded closure 1$/,
      ten,
    );
    await control(
      "late-release: local-reference move ingress in the closure's frames",
      "local-reference",
      "closure",
      (t) => early(t, [moveIn(t, 0)]),
      "fail",
      /^move 2 preceded closure 1$/,
    );
    const overtaken = (t: Transcript) => {
      early(t, required(rules.at(-1)).rows(t));
    };
    // The same overtaken record with one of its order fields gone.
    for (const [name, gone] of [
      [
        "the press ordinal",
        (t: Transcript) => {
          delete (downIn(t, 0) as Partial<HostRecord>).ordinal;
        },
      ],
      [
        "the closure ordinal",
        (t: Transcript) => {
          delete (closure(t, 0) as Partial<HostRecord>).ordinal;
        },
      ],
    ] as const)
      for (const [what, options, verdict, tail] of [
        [
          "driver waited",
          ten,
          "unknown",
          ": missing evidence to judge the order$",
        ],
        ["driver did not wait", nine, "fail", "$"],
      ] as const)
        await control(
          `late-release: live overtaken closure without ${name}, ${what}`,
          "live",
          "closure",
          (t) => {
            overtaken(t);
            gone(t);
          },
          verdict,
          new RegExp(
            verdict === "unknown" && name === "the closure ordinal"
              ? `^closure 1 and its release${tail}`
              : `^press 2 preceded closure 1${tail}`,
          ),
          options,
        );
    await control(
      "late-release: live move ingress without the release ordinal",
      "live",
      "closure",
      (t) => {
        early(t, [moveIn(t, 0)]);
        delete (release(t, 0) as Partial<HostRecord>).ordinal;
      },
      "unknown",
      /^closure 1 and its release: missing evidence to judge the order$/,
      ten,
    );
    for (const [what, find] of [
      ["release", (t: Transcript) => release(t, 0)],
      ["closure", (t: Transcript) => closure(t, 0)],
    ] as const)
      await control(
        `late-release: live move ingress without the ${what} physics frame`,
        "live",
        "closure",
        (t) => {
          early(t, [moveIn(t, 0)]);
          delete (find(t) as Partial<HostRecord>).physics_frame;
        },
        "unknown",
        /^closure 1 and its release: missing evidence to judge the order$/,
        ten,
      );
    await control(
      "late-release: live press before an ok closure",
      "live",
      "closure",
      (t) => {
        overtaken(t);
        Object.assign(closure(t, 0), { neutral: true, ok: true });
      },
      "fail",
      /^press 2 preceded closure 1$/,
      ten,
    );
    for (const [neutral, ok] of [
      [false, true],
      [true, false],
    ])
      await control(
        `late-release: live overtaken closure, neutral ${neutral} and ok ${ok}`,
        "live",
        "closure",
        (t) => {
          overtaken(t);
          Object.assign(closure(t, 0), { neutral, ok });
        },
        "fail",
        /^failed closure barrier at ordinal \d+$/,
        ten,
      );
    await control(
      "late-release: live fourth press before the last closure",
      "live",
      "closure",
      (t) => {
        const last = closure(t, 2);
        Object.assign(last, { neutral: false, ok: false });
        insert(t, t.host.indexOf(last), {
          ...nth(t, ingressOf("down"), 2),
        });
      },
      "fail",
      /^failed closure barrier at ordinal \d+$/,
    );
    for (const flag of ["release_seen", "flushed", "post_draw"] as const)
      await control(
        `late-release: live overtaken closure without ${flag}`,
        "live",
        "closure",
        (t) => {
          overtaken(t);
          closure(t, 0)[flag] = false;
        },
        "fail",
        flag === "release_seen"
          ? /^closure 1 did not follow release and a full physics frame$/
          : /^failed closure barrier at ordinal \d+$/,
        ten,
      );
    await control(
      "late-release: live closure not ok without an early press",
      "live",
      "closure",
      (t) => {
        Object.assign(closure(t, 0), { neutral: false, ok: false });
      },
      "fail",
      /^failed closure barrier at ordinal \d+$/,
    );
    await control(
      "late-release: local-reference press before a closure not ok",
      "local-reference",
      "closure",
      (t) => {
        early(t, [moveIn(t, 0), downIn(t, 0)]);
        Object.assign(closure(t, 0), { neutral: false, ok: false });
      },
      "fail",
      /^failed closure barrier at ordinal \d+$/,
    );
    await control(
      "late-release: live late order and a later closure fault",
      "live",
      "closure",
      (t) => {
        overtaken(t);
        closure(t, 2).post_draw = false;
      },
      "fail",
      /^failed closure barrier at ordinal \d+$/,
      ten,
    );
    // The click's effects are judged whatever the order looks like.
    const effects: [string, (t: Transcript) => void, string, RegExp][] = [
      [
        "wrong recipient",
        (t) => {
          nth(t, (r) => r.event === "pick" && !!r.pressed, 1).recipient =
            "front";
        },
        "recipients",
        /^collision order front,front,front$/,
      ],
      [
        "wrong state change",
        (t) => {
          const pick = nth(t, (r) => r.event === "pick" && !!r.pressed, 1);
          pick.transition = Number(required(pick.transition)) + 1;
        },
        "one-transition-per-press",
        /^press 2 changed wrong state version$/,
      ],
    ];
    for (const [name, change, check, reason] of effects) {
      const both = (t: Transcript) => {
        overtaken(t);
        change(t);
      };
      await control(
        `late-release: live late order and ${name}`,
        "live",
        check,
        both,
        "fail",
        reason,
        { ...ten, failing: [check] },
      );
      await control(
        `late-release: live ${name} leaves the order unjudged`,
        "live",
        "closure",
        both,
        "unknown",
        new RegExp(`^press 2 preceded closure 1${tooLate}`),
        { ...ten, overall: "fail", failing: [check] },
      );
    }
  }

  const drained = (r: HostRecord) => r.event === "drained";
  const isSelected = (r: HostRecord) => r.event === "selected";
  const sample = (r: HostRecord) => r.event === "sample";
  const drain = (t: Transcript) => [nth(t, drained, 0)];
  // Advances the completion record to the end of the named receiver row.
  const completeAt = (t: Transcript, event: string, n: number) => {
    required(t.driver.find((r) => r.event === "complete")).journal_offset =
      required(t.receiver.filter((r) => r.event === event).at(n)).end_offset;
  };
  const early = /^no-send drain precedes the selection of an observed picture$/;
  const bounded = /^no gestures, ingress or pick-caused state changes$/;
  const noSend = (
    label: string,
    change: (t: Transcript) => void,
    verdict: Verdict,
    reason: RegExp,
  ) =>
    control(
      `evidence: no-send ${label}`,
      "no-send",
      "no-send-effects",
      change,
      verdict,
      reason,
    );
  await noSend(
    "drain without its ordinal",
    (t) => {
      delete (nth(t, drained, 0) as Partial<HostRecord>).ordinal;
    },
    "unknown",
    /^missing no-send drain ordinal$/,
  );
  await control(
    "evidence: no-send first selection without its ordinal",
    "no-send",
    "no-send-effects",
    (t) => {
      delete (nth(t, isSelected, 0) as Partial<HostRecord>).ordinal;
    },
    "unknown",
    /^missing selection ordinal$/,
  );
  const unplace = (t: Transcript) => {
    delete (nth(t, drained, 0) as Partial<HostRecord>).ordinal;
  };
  await noSend(
    "drain without its ordinal and not ok",
    (t) => {
      nth(t, drained, 0).ok = false;
      unplace(t);
    },
    "fail",
    /^failed closure barrier at ordinal undefined$/,
  );
  await noSend(
    "drain without its ordinal, another first picture verdict",
    (t) => {
      unplace(t);
      required(t.driver.find((r) => r.event === "consider")).png_sha256 = "no";
    },
    "fail",
    /^no-send verdict does not match the first picture$/,
  );
  await noSend(
    "drain before the first sample",
    (t) => move(t, drain(t), sample, "before"),
    "fail",
    early,
  );
  await noSend(
    "drain right before the first selection",
    (t) => move(t, drain(t), isSelected, "before"),
    "fail",
    early,
  );
  await noSend(
    "drain right after the first selection",
    (t) => move(t, drain(t), isSelected, "after"),
    "pass",
    bounded,
  );
  await noSend(
    "first selection after the drain, a later picture read",
    (t) => {
      completeAt(t, "ready", -1);
      move(t, [nth(t, isSelected, 0)], drained, "after");
    },
    "fail",
    early,
  );
  for (const [what, event, n] of [
    ["ready", "ready", -1],
    ["accepted", "accepted", 1],
  ] as const) {
    await noSend(
      `drain before the selection of a later ${what} picture read`,
      (t) => {
        completeAt(t, event, n);
        move(t, drain(t), isSelected, "after");
      },
      "fail",
      early,
    );
    await noSend(
      `drain after every selection, a later ${what} picture read`,
      (t) => completeAt(t, event, n),
      "pass",
      bounded,
    );
  }
  for (const ok of [true, false])
    await noSend(
      `${ok ? "complete" : "failed"} early drain beside the right one`,
      (t) => insert(t, at(t, sample), { ...nth(t, drained, 0), ok }),
      "pass",
      bounded,
    );
  await noSend(
    "first picture without a selection",
    (t) => {
      t.host.splice(at(t, isSelected), 1);
      renumber(t);
    },
    "unknown",
    /^missing selection for /,
  );
  await noSend(
    "completion without an offset",
    (t) => {
      delete required(t.driver.find((r) => r.event === "complete"))
        .journal_offset;
    },
    "unknown",
    /^missing observation prefix for driver ordinal \d+$/,
  );
  await noSend(
    "completion record missing",
    (t) => {
      t.driver = t.driver.filter((r) => r.event !== "complete");
    },
    "unknown",
    /^missing no-send completion record$/,
  );
  // A missing join for one picture hides nothing that the other bound, or the
  // drain's own barrier, already contradicts.
  const unjoin = (t: Transcript) => {
    delete required(t.driver.find((r) => r.event === "complete"))
      .journal_offset;
  };
  const uncomplete = (t: Transcript) => {
    t.driver = t.driver.filter((r) => r.event !== "complete");
  };
  const barred = /^failed closure barrier at ordinal \d+$/;
  for (const [what, gap] of [
    ["offset", unjoin],
    ["record", uncomplete],
  ] as const) {
    const unjoined = (
      label: string,
      change: (t: Transcript) => void,
      reason: RegExp,
    ) =>
      noSend(
        `${label}, without the completion ${what}`,
        (t) => {
          change(t);
          gap(t);
        },
        "fail",
        reason,
      );
    await unjoined(
      "failed drain",
      (t) => {
        nth(t, drained, 0).ok = false;
      },
      barred,
    );
    await unjoined(
      "drain before the first sample",
      (t) => move(t, drain(t), sample, "before"),
      early,
    );
  }
  await noSend(
    "drain before the selection of the last picture, the first unselected",
    (t) => {
      completeAt(t, "ready", -1);
      move(t, drain(t), isSelected, "after");
      t.host.splice(at(t, isSelected), 1);
      renumber(t);
    },
    "fail",
    early,
  );
  const another = (t: Transcript) => {
    required(t.driver.find((r) => r.event === "consider")).png_sha256 = "no";
  };
  const unmatched = /^no-send verdict does not match the first picture$/;
  for (const [what, gap] of [
    ["without the completion offset", unjoin],
    ["without the completion record", uncomplete],
    [
      "beside an incomplete drain",
      (t: Transcript) => {
        delete (nth(t, drained, 0) as Partial<HostRecord>).ok;
      },
    ],
    [
      "without a drain",
      (t: Transcript) => {
        t.host.splice(at(t, drained), 1);
        renumber(t);
      },
    ],
  ] as const)
    await noSend(
      `another first picture verdict, ${what}`,
      (t) => {
        another(t);
        gap(t);
      },
      "fail",
      unmatched,
    );
  await noSend(
    "without a first picture verdict",
    (t) => {
      t.driver = t.driver.filter((r) => r.event !== "consider");
    },
    "unknown",
    /^missing no-send first picture verdict$/,
  );
  await noSend(
    "incomplete drain, without a first picture verdict",
    (t) => {
      delete (nth(t, drained, 0) as Partial<HostRecord>).ok;
      t.driver = t.driver.filter((r) => r.event !== "consider");
    },
    "unknown",
    /^incomplete barrier evidence at ordinal \d+$/,
  );
  // While the bound is open, a drain that did not pass may be an earlier one.
  const unselect = (t: Transcript) => {
    delete (nth(t, isSelected, 0) as Partial<HostRecord>).ordinal;
  };
  for (const [what, flags] of [
    ["failed", { ok: false }],
    ["non-neutral", { neutral: false }],
  ] as const) {
    // After both pictures' selections, so that neither bound drops it.
    const beside = (t: Transcript) =>
      insert(t, at(t, drained), { ...nth(t, drained, 0), ...flags });
    await noSend(
      `${what} early drain beside the right one, without the completion offset`,
      (t) => {
        beside(t);
        unjoin(t);
      },
      "unknown",
      /^missing observation prefix for driver ordinal \d+$/,
    );
    await control(
      `evidence: no-send ${what} early drain beside the right one, a selection without its ordinal`,
      "no-send",
      "no-send-effects",
      (t) => {
        beside(t);
        unselect(t);
      },
      "unknown",
      /^missing selection ordinal$/,
    );
  }
  await noSend(
    "incomplete drain beside a failed early one, without the completion offset",
    (t) => {
      const row = nth(t, drained, 0);
      insert(t, at(t, drained), { ...row, ok: false });
      delete (row as Partial<HostRecord>).ok;
      unjoin(t);
    },
    "unknown",
    /^incomplete barrier evidence at ordinal \d+$/,
  );

  const strip = (t: Transcript) => {
    for (const row of t.host) {
      delete row.front_mesh;
      delete row.rear_mesh;
    }
  };
  // The unarmed host judges no world.
  for (const leg of baseline.keys()) {
    if (leg === "unarmed-peer") continue;
    await control(
      `evidence: ${leg} journal without mesh geometry`,
      leg,
      "world-binding",
      strip,
      "unknown",
      /^missing state front geometry$/,
    );
  }
  await control(
    "evidence: wrong accepted camera without mesh geometry",
    "live",
    "world-binding",
    (t) => {
      strip(t);
      const row = required(t.receiver.find((r) => r.event === "accepted"));
      // The builder shares this array with the host rows.
      const camera = structuredClone(required(row.camera));
      camera[3][0] += 1;
      row.camera = camera;
    },
    "fail",
    /^accepted world differs from actual sample /,
  );

  const watchdogRow = (extra: Partial<HostRecord> = {}) => ({
    event: "error",
    reason: "five minute watchdog",
    us: 300_000_000,
    ...extra,
  });
  const otherError = { event: "error", reason: "capture arm failed" };
  const endDriver = (
    t: Transcript,
    event: "timeout" | "inconclusive",
    rows = t.driver,
  ) => {
    rows.push({ event, ordinal: required(rows.at(-1)).ordinal + 1 });
  };
  const hostError = /^host reported an error$/;
  const tooEarly = /^host watchdog row is earlier than its five minutes$/;
  const watchdogExpired = /^host five minute watchdog expired$/;
  for (const [leg, event] of [
    ["live", "timeout"],
    ["live", "inconclusive"],
    ["direct", "timeout"],
    ["center-stuck", "timeout"],
  ] as const)
    await control(
      `evidence: ${leg} host error row with driver ${event}`,
      leg,
      "host-lifecycle",
      (t) => {
        insert(t, at(t, end), otherError);
        endDriver(t, event, leg === "direct" ? required(t.driver2) : t.driver);
      },
      "fail",
      hostError,
    );
  for (const leg of ["live", "unarmed-peer", "center-stuck"] as const)
    await control(
      `evidence: ${leg} host watchdog row`,
      leg,
      "host-lifecycle",
      (t) => insert(t, at(t, end), watchdogRow()),
      "unknown",
      watchdogExpired,
    );
  await control(
    "evidence: host watchdog row with driver timeout",
    "live",
    "host-lifecycle",
    (t) => {
      insert(t, at(t, end), watchdogRow());
      endDriver(t, "timeout");
    },
    "unknown",
    watchdogExpired,
  );
  // The host quits on its watchdog without an end row.
  await control(
    "evidence: host watchdog row in place of the end",
    "live",
    "host-lifecycle",
    (t) => {
      const index = at(t, end);
      t.host.splice(index, 1);
      insert(t, index, watchdogRow());
    },
    "unknown",
    /^missing host end record$/,
  );
  for (const timedOut of [false, true])
    await control(
      `evidence: early host watchdog row${timedOut ? " with driver timeout" : ""}`,
      "live",
      "host-lifecycle",
      (t) => {
        insert(t, at(t, end), watchdogRow({ us: 299_999_999 }));
        if (timedOut) endDriver(t, "timeout");
      },
      "fail",
      tooEarly,
    );
  await control(
    "evidence: host watchdog row without process time",
    "live",
    "host-lifecycle",
    (t) => insert(t, at(t, end), watchdogRow({ us: undefined })),
    "unknown",
    /^host watchdog row lacks its process time$/,
  );
  // The last rows a lifecycle rule reads are the picks and what follows the end.
  await control(
    "evidence: host watchdog row beside a state row after the end",
    "live",
    "host-lifecycle",
    (t) => {
      insert(t, at(t, end), watchdogRow());
      const state = required(t.host.find((r) => r.event === "state"));
      insert(t, t.host.length, structuredClone(state));
    },
    "fail",
    /^state recorded after host end$/,
  );
  for (const timedOut of [false, true])
    await control(
      `evidence: host watchdog row beside another error${timedOut ? " with driver timeout" : ""}`,
      "live",
      "host-lifecycle",
      (t) => {
        insert(t, at(t, end), watchdogRow());
        insert(t, at(t, end), otherError);
        if (timedOut) endDriver(t, "timeout");
      },
      "fail",
      hostError,
    );
  // Every other failing check stays unknown behind a driver timeout.
  for (const [label, rows] of [
    ["another failing check", []],
    ["another failing check beside a watchdog row", [watchdogRow()]],
  ] as const)
    await control(
      `evidence: ${label} with driver timeout`,
      "live",
      "host-lifecycle",
      (t) => {
        required(t.host.find(end)).reason = "error";
        for (const row of rows) insert(t, at(t, end), row);
        endDriver(t, "timeout");
      },
      "fail",
      /^host end reason is not disarmed$/,
      { overall: "unknown" },
    );
  return passed;
}

/** Adds to the live leg rows of the kinds that no baseline has. */
const OCCASIONAL_ROWS: Record<string, (t: Transcript) => void> = {
  // The host drops an old sample that no connection selected.
  "host/sample_dropped": (t) => {
    const end = t.host.findIndex((r) => r.event === "end");
    const source = required(t.host.filter((r) => r.event === "sample").at(-1));
    const state = required(t.host.filter((r) => r.event === "state").at(-1));
    const process_frame = Math.max(...t.host.map((r) => r.process_frame)) + 1;
    const sample: HostRecord = {
      ...source,
      version: state.version,
      camera: state.camera,
      front: state.front,
      rear: state.rear,
      hud: state.hud,
      front_mesh: state.front_mesh,
      rear_mesh: state.rear_mesh,
      process_frame,
      frame: required(source.frame) + process_frame - source.process_frame,
    };
    const { physics_frame, us, session_id, frame, version } = sample;
    t.host.splice(end, 0, sample, {
      event: "sample_dropped",
      ordinal: 0,
      process_frame,
      physics_frame,
      us,
      session_id,
      frame,
      version,
    });
    t.host.forEach((row, index) => {
      row.ordinal = index + 1;
    });
  },
  // A track the driver closes once the host has disarmed.
  "host/track_closed": (t) => {
    const { ordinal, process_frame, physics_frame, us } = required(
      t.host.at(-1),
    );
    t.host.push({
      event: "track_closed",
      ordinal: ordinal + 1,
      process_frame,
      physics_frame,
      us,
      source: 1,
      reason: "closed",
    });
  },
  // A receiver that could not decode a picture asks for a full one.
  "live/resync": (t) => {
    const { records } = t.live[0];
    const at = records.findIndex((r) => r.event === "ack");
    const { frame, t_us, seq, stream_id } = required(records[at]);
    records.splice(at + 1, 0, {
      event: "resync",
      frame,
      t_us,
      seq,
      stream_id,
      reason: "coding",
      credited: false,
      ignored: null,
    });
  },
};

/**
 * Rows that lack evidence. Every field of the judge's table is taken from a row
 * of its kind, set to null where null is no value, and given a value of another
 * type: no leg passes, none fails, and `records` names the gap.
 */
async function recordControls(
  baseline: Map<Leg, Transcript>,
  scores: PictureScoreCache,
): Promise<number> {
  type Rows = Record<keyof typeof TABLE, object[]>;
  const rows = (t: Transcript): Rows => ({
    host: t.host,
    receiver: [...t.receiver, ...(t.receiver2 ?? [])],
    driver: [...t.driver, ...(t.driver2 ?? [])],
    live: t.live.flatMap((connection) => connection.records),
    relay: t.relay ?? [],
  });
  let passed = 0;
  for (const journal of Object.keys(TABLE) as (keyof typeof TABLE)[])
    for (const [kind, fields] of Object.entries(TABLE[journal]))
      for (const [field, type] of fields.split(" ").map((f) => f.split(":"))) {
        type Damage = [
          what: string,
          gap: "missing" | "invalid",
          damage: (row: Record<string, unknown>) => void,
        ];
        const damages: Damage[] = [
          [`without ${field}`, "missing", (row) => delete row[field]],
          [
            `with ${field} of a wrong type`,
            "invalid",
            (row) => {
              // "t" takes a number or "none", so a string is wrong for it too.
              row[field] = /^[nt]/.test(type) ? "1" : 1;
            },
          ],
        ];
        if (!type.endsWith("?"))
          damages.push([
            `with null ${field}`,
            "missing",
            (row) => {
              row[field] = null;
            },
          ]);
        // The tap's frame rows carry no event name.
        const taken = (row: object) =>
          ((row as { event?: string }).event ?? "frame") === kind &&
          field in row;
        const found = [...baseline].find(([, t]) =>
          rows(t)[journal].some(taken),
        );
        for (const [what, gap, damage] of damages) {
          const label = `records: ${journal} ${kind} ${what}`;
          if (!selected(label)) continue;
          await focusedCheck(label, async () => {
            let [leg, base] = found ?? ["live" as const, undefined];
            if (!base) {
              const add = OCCASIONAL_ROWS[`${journal}/${kind}`];
              assert.ok(add, `${label}: no baseline row`);
              base = copy(required(baseline.get(leg)));
              add(base);
              const whole = await checkLeg(leg, copy(base), scores);
              assert.equal(
                whole.verdict,
                "pass",
                `${label}: ${JSON.stringify(whole.checks.filter((c) => c.verdict !== "pass"))}`,
              );
            }
            const transcript = copy(base);
            const row = required(rows(transcript)[journal].find(taken));
            damage(row as Record<string, unknown>);
            const report = await checkLeg(leg, transcript, scores);
            assert.equal(
              report.verdict,
              "unknown",
              `${label} (${leg}): ${JSON.stringify(report.checks.filter((c) => c.verdict !== "pass"))}`,
            );
            const gaps = report.checks.find((c) => c.name === "records");
            assert.ok(
              gaps?.reason
                .split("; ")
                .includes(`${gap} ${journal}/${kind} field ${field}`),
              `${label} (${leg}): ${gaps?.reason}`,
            );
            passed++;
            console.log(`${report.verdict} ${label} (${leg})`);
          });
        }
      }
  // A selection without its ordinal leaves open which drain bounds the no-send
  // pictures. A drain that did not pass still fails when it is the only one.
  for (const [what, flags] of [
    ["failed", { ok: false }],
    ["non-neutral", { neutral: false }],
  ] as const) {
    const label = `records: no-send ${what} only drain, a selection without its ordinal`;
    if (!selected(label)) continue;
    await focusedCheck(label, async () => {
      const transcript = copy(required(baseline.get("no-send")));
      const drains = transcript.host.filter((r) => r.event === "drained");
      assert.equal(drains.length, 1, label);
      Object.assign(drains[0], flags);
      const first = transcript.host.find((r) => r.event === "selected");
      delete (required(first) as Partial<HostRecord>).ordinal;
      const report = await checkLeg("no-send", transcript, scores);
      const checked = report.checks.find((c) => c.name === "no-send-effects");
      assert.deepEqual(
        [checked?.verdict, report.verdict],
        ["fail", "fail"],
        `${label}: ${JSON.stringify(report.checks.filter((c) => c.verdict !== "pass"))}`,
      );
      assert.match(
        required(checked).reason,
        /^failed closure barrier at ordinal \d+$/,
        label,
      );
      passed++;
      console.log(`fail ${label}: ${checked?.reason}`);
    });
  }
  return passed;
}

// A record that lacks one field, beside another fault or beside none. The fault
// still fails; the gap alone is unknown. Then the start row's options, the move
// rows and the callback frames: what the host writes there is held to.
async function gapControls(
  baseline: Map<Leg, Transcript>,
  scores: PictureScoreCache,
  deliveries: Pictures,
): Promise<number> {
  let passed = 0;
  async function control(
    label: string,
    leg: Leg,
    name: string,
    change: (t: Transcript) => void,
    verdict: Verdict,
    reason: RegExp,
    {
      overall = verdict,
      base = required(baseline.get(leg)),
      records = undefined as RegExp | undefined,
    } = {},
  ): Promise<void> {
    if (!selected(`gaps: ${label}`)) return;
    await focusedCheck(`gaps: ${label}`, async () => {
      const transcript = copy(base);
      change(transcript);
      const report = await checkLeg(leg, transcript, scores);
      const checked = report.checks.find((c) => c.name === name);
      assert.deepEqual(
        [checked?.verdict, report.verdict],
        [verdict, overall],
        `${label}: ${JSON.stringify(report.checks.filter((c) => c.verdict !== "pass"))}`,
      );
      assert.match(required(checked).reason, reason, label);
      if (records)
        assert.match(
          required(report.checks.find((c) => c.name === "records")).reason,
          records,
          label,
        );
      passed++;
      console.log(`${verdict} gaps: ${label} -> ${name}: ${checked?.reason}`);
    });
  }
  const renumber = (t: Transcript) => {
    t.host.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  };
  const row = (t: Transcript, find: (r: HostRecord) => boolean, n = 0) =>
    required(t.host.filter(find).at(n));
  const drop = (target: object, field: string) => {
    assert.ok(field in target, field);
    delete (target as Record<string, unknown>)[field];
  };
  const set = (target: object, field: string, value: unknown) => {
    assert.ok(field in target, field);
    (target as Record<string, unknown>)[field] = value;
  };

  // A selection without ordinal and version, and a drain that either stays
  // behind every selection or stands before the first sample.
  const isSelected = (r: HostRecord) => r.event === "selected";
  const lastReady = (t: Transcript) =>
    required(t.receiver.filter((r) => r.event === "ready").at(-1));
  const completeAtLast = (t: Transcript) => {
    required(t.driver.find((r) => r.event === "complete")).journal_offset =
      lastReady(t).end_offset;
  };
  const strip = (target: HostRecord) => {
    drop(target, "ordinal");
    drop(target, "version");
  };
  const drainFirst = (t: Transcript) => {
    const drain = row(t, (r) => r.event === "drained");
    t.host.splice(t.host.indexOf(drain), 1);
    t.host.splice(
      t.host.findIndex((r) => r.event === "sample"),
      0,
      drain,
    );
    renumber(t);
  };
  const early = /^no-send drain precedes the selection of an observed picture$/;
  for (const [what, spoil, right, reason] of [
    [
      "the last picture's selection",
      (t: Transcript) => {
        completeAtLast(t);
        const { stream_id, seq } = lastReady(t);
        const found = row(
          t,
          (r) => isSelected(r) && r.stream_id === stream_id && r.seq === seq,
        );
        assert.notStrictEqual(found, row(t, isSelected));
        strip(found);
      },
      "unknown",
      /^missing selection ordinal$/,
    ],
    [
      "the first picture's selection",
      (t: Transcript) => {
        completeAtLast(t);
        strip(row(t, isSelected));
      },
      "unknown",
      /^missing selection ordinal$/,
    ],
    [
      "a selection that bounds nothing",
      (t: Transcript) => strip(row(t, isSelected, 1)),
      "pass",
      /^no gestures, ingress or pick-caused state changes$/,
    ],
  ] as const) {
    await control(
      `no-send drain before the first sample, ${what} unplaced`,
      "no-send",
      "no-send-effects",
      (t) => {
        // Moved first: renumbering would give the selection its ordinal back.
        drainFirst(t);
        spoil(t);
      },
      "fail",
      early,
    );
    await control(
      `no-send right drain, ${what} unplaced`,
      "no-send",
      "no-send-effects",
      spoil,
      right,
      reason,
      { overall: "unknown" },
    );
  }

  // Closure 1 follows a move two steps after its release. Only an earlier row of
  // an iteration that had run the step proves that the closure was due.
  const builder = new Builder("live", deliveries);
  builder.waits = [9];
  const waited = await builder.run();
  for (const [what, ordinal, verdict, reason] of [
    ["a null", null, "unknown", ": missing evidence to judge the order$"],
    ["its", undefined, "fail", ", which had its frames to be written$"],
  ] as const)
    await control(
      `closure due by an earlier row with ${what} ordinal`,
      "live",
      "closure",
      (t) => {
        const release = row(t, (r) => r.event === "ingress" && r.kind === "up");
        const closure = row(t, (r) => r.event === "closed");
        const move = row(
          t,
          (r) => r.event === "ingress" && r.kind === "move",
          1,
        );
        t.host.splice(t.host.indexOf(move), 1);
        t.host.splice(t.host.indexOf(closure), 0, move);
        const probe = { ...move, event: "probe" };
        t.host.splice(t.host.indexOf(move), 0, probe);
        renumber(t);
        for (const [target, process, physics] of [
          [probe, 1, 2],
          [move, 2, 3],
          [closure, 3, 4],
        ] as const) {
          target.process_frame = release.process_frame + process;
          target.physics_frame = release.physics_frame + physics;
        }
        drop(closure, "process_frame");
        if (ordinal === null) probe.ordinal = null as unknown as number;
      },
      verdict,
      new RegExp(`^move 2 preceded closure 1${reason}`),
      { overall: verdict, base: waited },
    );

  await control(
    "malformed relay frame without its time",
    "fault-malformed",
    "no-input-after-fault",
    (t) =>
      drop(
        required(
          t.relay?.find(
            (r) => r.record === "transaction" && r.seq === 2 && r.side,
          ),
        ),
        "t_us",
      ),
    "unknown",
    /^missing relay\/frame field t_us$/,
  );

  // Press facts that need no state history, beside a state row without its
  // cause. `mixed` leaves the first press's pick unclassified.
  const isPick = (r: HostRecord) => r.event === "pick";
  const press = (t: Transcript, n: number) =>
    row(t, (r) => isPick(r) && r.pressed !== false, n);
  const causeless = (t: Transcript) =>
    drop(
      row(t, (r) => r.event === "state"),
      "cause",
    );
  const unordered =
    /^classified presses are not an ordered part of the scripted three$/;
  const noCause = /^missing host\/state field cause$/;
  for (const mixed of [false, true]) {
    const how = mixed ? "beside an unclassified pick" : "all picks classified";
    const history = (t: Transcript) => {
      causeless(t);
      if (mixed) drop(press(t, 0), "pressed");
    };
    for (const [what, spoil, reason] of [
      [
        "transition none",
        (t: Transcript) => {
          press(t, 1).transition = "none";
        },
        /^press 2 changed no state$/,
      ],
      [
        "another button",
        (t: Transcript) => {
          press(t, 1).button = 2;
        },
        /^press 2 used button 2, not the left button$/,
      ],
      [
        "a release that changed state",
        (t: Transcript) => {
          const release = { ...press(t, 2), pressed: false, transition: 2 };
          t.host.splice(t.host.indexOf(press(t, 2)) + 1, 0, release);
          renumber(t);
        },
        /^non-press pick changed state$/,
      ],
    ] as const)
      await control(
        `press with ${what}, state without cause, ${how}`,
        "live",
        "one-transition-per-press",
        (t) => {
          spoil(t);
          history(t);
        },
        "fail",
        mixed && what !== "a release that changed state" ? unordered : reason,
      );
    for (const [what, spoil] of [
      [
        "another recipient",
        (t: Transcript) => {
          press(t, 2).recipient = "rear";
        },
      ],
      [
        "another point",
        (t: Transcript) => {
          press(t, 1).position = [1, 1];
        },
      ],
    ] as const)
      if (mixed)
        await control(
          `press with ${what}, state without cause, ${how}`,
          "live",
          "one-transition-per-press",
          (t) => {
            spoil(t);
            history(t);
          },
          "fail",
          unordered,
        );
    await control(
      `state without cause, ${how}`,
      "live",
      "one-transition-per-press",
      history,
      "unknown",
      noCause,
    );
    await control(
      `fourth pick without a transition, state without cause, ${how}`,
      "live",
      "one-transition-per-press",
      (t) => {
        const extra = { ...press(t, 2), transition: "none" as const };
        drop(extra, "pressed");
        t.host.splice(t.host.indexOf(press(t, 2)) + 1, 0, extra);
        renumber(t);
        history(t);
      },
      "unknown",
      noCause,
    );
  }

  // A press without its recipient or a callback frame is unknown, and beside a
  // state row without its cause its gap still contradicts nothing.
  for (const [field, name] of [
    ["recipient", "recipients"],
    ["process_frame", "one-transition-per-press"],
    ["physics_frame", "one-transition-per-press"],
  ] as const) {
    await control(
      `press without ${field}, all picks classified`,
      "live",
      name,
      (t) => drop(press(t, 1), field),
      "unknown",
      new RegExp(`^missing host/pick field ${field}$`),
    );
    await control(
      `press without ${field}, state without cause, beside an unclassified pick`,
      "live",
      name,
      (t) => {
        drop(press(t, 1), field);
        causeless(t);
        drop(press(t, 0), "pressed");
      },
      "unknown",
      noCause,
    );
  }

  // Beside an unclassified pick the gap itself contradicts nothing, and hides
  // no second fault: of the same press, of another one, or of another frame.
  for (const [field, name, what, fault] of [
    [
      "recipient",
      "recipients",
      "with a wrong point",
      (t: Transcript) => set(press(t, 1), "position", [340, 180]),
    ],
    [
      "process_frame",
      "one-transition-per-press",
      "beside a press with a wrong button",
      (t: Transcript) => set(press(t, 2), "button", 2),
    ],
    [
      "physics_frame",
      "pick-coordinates",
      "with another process_frame",
      (t: Transcript) => {
        const found = press(t, 1);
        set(found, "process_frame", found.process_frame + 5);
      },
    ],
  ] as const)
    await control(
      `press without ${field} ${what}, beside an unclassified pick`,
      "live",
      name,
      (t) => {
        fault(t);
        drop(press(t, 1), field);
        drop(press(t, 0), "pressed");
      },
      "fail",
      unordered,
    );

  // An invalidation's state row without its cause leaves the window open.
  for (const leg of ["invalid-camera", "invalid-geometry"] as const) {
    const invalidation = leg.replace("invalid-", "invalidate-");
    const unplace = (t: Transcript) =>
      drop(
        row(t, (r) => r.cause === invalidation),
        "cause",
      );
    const refused = (t: Transcript, n: number) =>
      row(t, (r) => r.event === "refused", n);
    const window = (
      label: string,
      change: (t: Transcript) => void,
      verdict: Verdict,
      reason: RegExp,
    ) =>
      control(
        `${leg} ${label}`,
        leg,
        "host-lifecycle",
        (t) => {
          unplace(t);
          change(t);
        },
        verdict,
        reason,
      );
    await window(
      "invalidation without its cause",
      () => {},
      "unknown",
      noCause,
    );
    await window(
      "invalidation without its cause, a capture failure after it",
      (t) => {
        refused(t, -1).reason = "capture-failure";
      },
      "unknown",
      noCause,
    );
    await window(
      "invalidation without its cause, an unknown refusal reason",
      (t) => {
        refused(t, -1).reason = "device-lost";
      },
      "fail",
      /^unexpected capture refusal reason device-lost$/,
    );
    await window(
      "invalidation without its cause, a refusal after the registration",
      (t) => {
        const again = { ...refused(t, 0), frame: 20_000 };
        const end = t.host.findIndex((r) => r.event === "end");
        t.host.splice(end, 0, again);
        renumber(t);
      },
      "fail",
      /^capture refused the registered view as invalid$/,
    );
  }
  // Elsewhere there is no invalidation, so a state row without its cause still
  // registers the view.
  await control(
    "live invalid-view refusal after a state without cause",
    "live",
    "host-lifecycle",
    (t) => {
      causeless(t);
      const end = t.host.findIndex((r) => r.event === "end");
      const { process_frame, physics_frame, us } = t.host[end];
      t.host.splice(end, 0, {
        ordinal: 0,
        process_frame,
        physics_frame,
        us,
        event: "refused",
        ...expectedWorld(0),
        ...meshEvidence(expectedWorld(0)),
        adapter_reason: "missing camera",
        session_id: "session",
        frame: 10_000,
        reason: "rigid3d-invalid-view",
      });
      renumber(t);
    },
    "fail",
    /^capture refused the registered view as invalid$/,
  );

  // The runner gives the local input option to the local reference alone.
  const start = (t: Transcript) => row(t, (r) => r.event === "start");
  const options = (t: Transcript) => required(start(t).options);
  for (const leg of ["live", "local-reference"] as const) {
    const given = leg === "local-reference";
    await control(
      `${leg} start row with the other local input option`,
      leg,
      "policies",
      (t) => {
        options(t).local_input = !given;
      },
      "fail",
      /^host local input option disagrees with the leg$/,
    );
    for (const [what, change] of [
      ["without", (t: Transcript) => drop(options(t), "local_input")],
      ["with a null", (t: Transcript) => set(options(t), "local_input", null)],
      [
        "with a string",
        (t: Transcript) => set(options(t), "local_input", String(given)),
      ],
    ] as const)
      await control(
        `${leg} start row ${what} local input option`,
        leg,
        "policies",
        change,
        "unknown",
        /^missing host start option local_input$/,
      );
  }
  await control(
    "start row without local input option, receiver policies disabled",
    "live",
    "policies",
    (t) => {
      drop(options(t), "local_input");
      required(t.receiver.find((r) => r.event === "policies")).parameters_only =
        false;
    },
    "fail",
    /^receiver policies disabled$/,
  );
  await control(
    "unarmed host without parametersOnly support",
    "unarmed-peer",
    "policies",
    (t) => {
      start(t).supports_parameters_only = false;
    },
    "fail",
    /^host capture capabilities absent$/,
  );

  // A motion holds no button: the host writes kind "move", button 0 and no
  // press. A move that lacks one of the three proves nothing.
  const move = (t: Transcript) =>
    row(t, (r) => r.event === "ingress" && r.kind === "move");
  for (const field of ["kind", "button", "pressed"] as const)
    await control(
      `move row without ${field}`,
      "live",
      "release-picks",
      (t) => drop(move(t), field),
      "unknown",
      new RegExp(`^missing host/ingress field ${field}$`),
    );
  for (const [field, value, reason] of [
    ["kind", "down", /button 0 is not the left button$/],
    ["button", 1, /move carries a button or a press$/],
    ["pressed", true, /move carries a button or a press$/],
  ] as const)
    await control(
      `move row with ${field} ${value}`,
      "live",
      "release-picks",
      (t) => set(move(t), field, value),
      "fail",
      reason,
    );

  // The host stamps both frames on every row it writes. No rule reads them on
  // a release or on a closure's own row, so the records check answers there.
  for (const event of ["pick", "state", "closed"] as const)
    for (const field of ["process_frame", "physics_frame"] as const)
      for (const [what, rows] of [
        ["the last", (t: Transcript) => [row(t, (r) => r.event === event, -1)]],
        ["every", (t: Transcript) => t.host.filter((r) => r.event === event)],
      ] as const)
        await control(
          `${what} ${event} row without ${field}`,
          "live",
          "records",
          (t) => {
            for (const target of rows(t)) drop(target, field);
          },
          "unknown",
          new RegExp(`missing host/${event} field ${field}`),
        );

  // A null outside the table reads as absent, so relay-pair asks whether the
  // row holds the key. A journal without the keys is from an older relay.
  const relayRows = (t: Transcript) => required(t.relay);
  const numbered = (t: Transcript) => {
    let connection = 1;
    for (const r of relayRows(t)) {
      if (r.event === "cut") connection = 2;
      if (r.event !== "frame") continue;
      r.connection = connection;
      if (r.side === "forwarded") r.sent_us = r.t_us;
    }
    return t;
  };
  const connectionsOnly = (t: Transcript) => {
    for (const r of relayRows(numbered(t))) delete r.sent_us;
    return t;
  };
  const sends = (t: Transcript) =>
    relayRows(t).filter((r) => r.side === "forwarded");
  const added = (t: Transcript, ...rows: object[]) => {
    const relay = relayRows(numbered(t));
    for (const extra of rows)
      relay.push({
        connection: 1,
        ordinal: relay.length + 1,
        t_us: required(relay.at(-1)).t_us,
        ...extra,
      } as RelayRecord);
  };
  await control(
    "only delivery with a null sent_us",
    "unarmed-peer",
    "relay-pair",
    (t) => {
      const rows = sends(numbered(t));
      assert.equal(rows.length, 1);
      set(rows[0], "sent_us", null);
    },
    "unknown",
    /^missing sent_us on relay frame row$/,
  );
  await control(
    "every sent_us null",
    "live",
    "relay-pair",
    (t) => {
      for (const r of sends(numbered(t))) set(r, "sent_us", null);
    },
    "unknown",
    /^missing sent_us on relay frame row$/,
  );
  await control(
    "every connection null in a journal without times",
    "unarmed-peer",
    "relay-pair",
    (t) => {
      for (const r of relayRows(connectionsOnly(t)))
        if (r.event === "frame") set(r, "connection", null);
    },
    "unknown",
    /^missing connection on relay frame row$/,
  );
  for (const [what, change] of [
    ["connections and no times", connectionsOnly],
    ["neither connections nor times", (t: Transcript) => t],
  ] as const)
    await control(
      `journal with ${what}`,
      "unarmed-peer",
      "relay-pair",
      change,
      "pass",
      /relay frames pair/,
    );
  const cutOff = {
    event: "truncated",
    direction: "receiver-to-host",
    bytes_read: 1,
  };
  await control(
    "truncated row with a null frame field",
    "fault-none",
    "relay-pair",
    (t) => added(t, { ...cutOff, opcode: null }),
    "fail",
    /^truncated relay row carries frame fields$/,
  );
  await control(
    "truncated row without frame fields",
    "fault-none",
    "relay-pair",
    (t) => added(t, cutOff),
    "pass",
    /relay frames pair/,
  );
  // A last CLOSE, read and then lost.
  const lost = (side: { side?: null }) => (t: Transcript) => {
    const frame = {
      direction: "host-to-receiver",
      opcode: 8,
      length: 2,
      sha256: "close",
    };
    added(
      t,
      { ...frame, event: "frame", side: "received" },
      { ...frame, ...side, event: "undelivered", error: "discarded" },
    );
    const last = required(relayRows(t).at(-1));
    last.failed_us = last.t_us;
  };
  await control(
    "undelivered row with a null side",
    "fault-none",
    "relay-pair",
    lost({ side: null }),
    "fail",
    /^invalid relay frame direction or side$/,
  );
  await control(
    "undelivered row without a side",
    "fault-none",
    "relay-pair",
    lost({}),
    "pass",
    /relay frames pair/,
  );

  // A numeric transition is written only for a pressed left button, so a pick
  // that lacks pressed but changed state is held to what a press says.
  for (const [what, button, alone, verdict] of [
    ["a wrong button", 2, true, "fail"],
    [
      "a wrong button beside a second press without recipient",
      2,
      false,
      "fail",
    ],
    [
      "the left button beside a second press without recipient",
      1,
      false,
      "unknown",
    ],
  ] as const)
    await control(
      `press without pressed, with ${what}`,
      "live",
      "recipients",
      (t) => {
        const press = row(t, (r) => r.event === "pick" && r.pressed === true);
        const second = row(
          t,
          (r) => r.event === "pick" && r.pressed === true,
          1,
        );
        assert.ok(Number.isFinite(press.transition));
        drop(press, "pressed");
        set(press, "button", button);
        if (!alone) drop(second, "recipient");
      },
      verdict,
      verdict === "fail"
        ? /^classified presses are not an ordered part of the scripted three$/
        : /lacks a boolean pressed|^missing host\/pick field /,
    );

  // An event that is no string is never coerced, so the host's error still
  // answers beside it.
  for (const journal of ["relay", "host"] as const)
    await control(
      `a ${journal} row with an uncoercible event beside a host error`,
      "live",
      "host-lifecycle",
      (t) => {
        const stray = { event: { toString: null }, ordinal: 999 };
        if (journal === "relay") relayRows(t).push(stray as never);
        else t.host.push(stray as never);
        t.host.push({
          event: "error",
          reason: "pick registration refused",
          ordinal: t.host.length + 1,
          process_frame: 999,
          physics_frame: 999,
          us: 1,
        });
      },
      "fail",
      /^host reported an error$/,
    );
  for (const [what, event, reason] of [
    ["a null", null, /missing relay field event/],
    ["an empty", "", /invalid relay field event/],
    ["a numeric", 1, /invalid relay field event/],
  ] as const)
    await control(
      `a relay row with ${what} event`,
      "live",
      "records",
      (t) => {
        const relay = relayRows(t);
        relay.push({
          event,
          ordinal: relay.length + 1,
          t_us: required(relay.at(-1)).t_us,
        } as never);
      },
      "unknown",
      reason,
    );
  // The tap's frame rows alone carry no event. A null one is a gap, and the
  // row still answers for what a frame row carries.
  const liveRow = (t: Transcript, event: string | undefined) =>
    required(t.live[0].records.find((r) => r.event === event));
  for (const event of ["ack", "end"] as const)
    await control(
      `a live ${event} row with a null event`,
      "late-ack-end",
      "records",
      (t) => {
        set(liveRow(t, event), "event", null);
      },
      "unknown",
      /missing live field event(?=.*missing live\/frame field state)/,
    );
  for (const [what, spoil] of [
    ["", () => {}],
    [" and no state", (r: object) => drop(r, "state")],
  ] as const)
    await control(
      `a live frame row with a null event${what}`,
      "live",
      "records",
      (t) => {
        const frame = liveRow(t, undefined);
        (frame as { event?: null }).event = null;
        spoil(frame);
      },
      "unknown",
      /missing live field event/,
    );

  // A receiver row has no failed_seq beside its failures, so an ACK without a
  // sequence must not be matched against its absence.
  for (const leg of ["live", "late-ack-end"] as const)
    for (const [what, spoil] of [
      ["a null", (r: object) => set(r, "seq", null)],
      ["no", (r: object) => drop(r, "seq")],
    ] as const)
      await control(
        `relayed submitted ACK with ${what} seq`,
        leg,
        "relay-leg",
        (t) => {
          spoil(
            required(
              relayRows(t).find(
                (r) => r.side === "received" && r.stage === "submitted",
              ),
            ),
          );
        },
        "unknown",
        /^missing receiver outcome for relayed submitted ACK /,
      );
  for (const [what, spoil] of [
    ["a null", (r: object) => set(r, "t_us", null)],
    ["no", (r: object) => drop(r, "t_us")],
  ] as const)
    await control(
      `late ACK after a host end with ${what} time`,
      "late-ack-end",
      "late-ack",
      (t) => {
        spoil(liveRow(t, "end"));
      },
      "unknown",
      /^missing relay sequence order evidence$/,
    );

  // A damaged value can make a rule throw something else than a Judgment. That
  // check is then unknown, and the host's error still answers.
  const uncoercible = { toString: null };
  const hostError = (t: Transcript) => {
    t.host.push({
      event: "error",
      reason: "pick registration refused",
      ordinal: t.host.length + 1,
      process_frame: 999,
      physics_frame: 999,
      us: 1,
    });
  };
  for (const [journal, find] of [
    ["receiver", (t: Transcript) => required(t.receiver.at(-1))],
    ["driver", (t: Transcript) => required(t.driver.at(-1))],
  ] as const) {
    const spoil = (t: Transcript) => {
      set(find(t), "event", uncoercible);
    };
    const named = new RegExp(`invalid ${journal} field event`);
    await control(
      `the last ${journal} row's event uncoercible beside a host error`,
      "live",
      "host-lifecycle",
      (t) => {
        spoil(t);
        hostError(t);
      },
      "fail",
      /^host reported an error$/,
      { records: named },
    );
    await control(
      `the last ${journal} row's event uncoercible`,
      "live",
      "records",
      spoil,
      "unknown",
      named,
    );
  }
  for (const [what, place] of [
    [
      "before armed",
      (t: Transcript, stray: HostRecord) =>
        t.host.splice(
          t.host.findIndex((r) => r.event === "armed"),
          0,
          stray,
        ),
    ],
    ["after end", (t: Transcript, stray: HostRecord) => t.host.push(stray)],
  ] as const)
    await control(
      `a host row with an uncoercible event ${what}`,
      "live",
      "records",
      (t) => {
        place(t, {
          event: uncoercible,
          process_frame: 1,
          physics_frame: 1,
          us: 1,
        } as never);
        renumber(t);
      },
      "unknown",
      /invalid host field event/,
    );
  const numericDetail = (t: Transcript) => {
    set(
      required(t.receiver.filter((r) => r.event === "invalidated").at(-1)),
      "detail",
      1,
    );
  };
  await control(
    "a numeric invalidation detail beside a host error",
    "fault-submit",
    "host-lifecycle",
    (t) => {
      numericDetail(t);
      hostError(t);
    },
    "fail",
    /^host reported an error$/,
  );
  await control(
    "a numeric invalidation detail",
    "fault-submit",
    "no-input-after-fault",
    numericDetail,
    "unknown",
    /^missing ACK failure detail$/,
  );

  // A real late-ACK journal ends with the receiver's CLOSE, which the builder's
  // does not carry. It counts only against a host end with a time.
  const receiverClose = (
    t: Transcript,
    delivery: Partial<RelayRecord> = {},
    at?: number,
  ) => {
    const relay = relayRows(t);
    for (const side of ["received", "forwarded"] as const) {
      const last = required(relay.at(-1));
      relay.push({
        event: "frame",
        ordinal: required(last.ordinal) + 1,
        t_us: at ?? required(last.t_us) + 1,
        direction: "receiver-to-host",
        side,
        opcode: 8,
        close_code: 1000,
        length: 2,
        sha256: "receiver-close",
        ...(side === "forwarded" ? delivery : {}),
      });
    }
  };
  const endTime = (value: unknown) => (t: Transcript) => {
    receiverClose(t);
    set(liveRow(t, "end"), "t_us", value);
  };
  await control(
    "receiver CLOSE after the late ACK",
    "late-ack-end",
    "late-ack",
    (t) => receiverClose(t),
    "pass",
    /^host end preceded the drained late submitted ACK/,
  );
  for (const [what, value] of [
    ["a string", "99999"],
    ["an uncoercible", uncoercible],
  ] as const)
    await control(
      `receiver CLOSE after a host end with ${what} time`,
      "late-ack-end",
      "late-ack",
      endTime(value),
      "unknown",
      /^missing relay sequence order evidence$/,
    );
  await control(
    "receiver CLOSE before the host end",
    "late-ack-end",
    "late-ack",
    (t) => receiverClose(t, {}, required(required(liveRow(t, "end")).t_us) - 1),
    "fail",
    /^receiver initiated close before host end$/,
  );

  // Other values outside the table that the relay and late-ACK rules compare.
  // The relay could not deliver that CLOSE.
  const lostClose = (delivery: object, at?: number) => (t: Transcript) => {
    const lost = {
      event: "undelivered",
      side: undefined,
      error: "BrokenPipeError",
      connection: 1,
      failed_us: 100_000,
      ...delivery,
    };
    receiverClose(t, lost as Partial<RelayRecord>, at);
    numbered(t);
  };
  await control(
    "undelivered receiver CLOSE",
    "late-ack-end",
    "late-ack",
    lostClose({}),
    "pass",
    /^host end preceded the drained late submitted ACK/,
  );
  await control(
    "undelivered receiver CLOSE with a string time",
    "late-ack-end",
    "relay-pair",
    lostClose({ t_us: "1" }),
    "unknown",
    /^missing failed_us on relay undelivered row$/,
  );
  await control(
    "undelivered receiver CLOSE without an ordinal",
    "late-ack-end",
    "journal-ordinals",
    lostClose({ ordinal: undefined }),
    "unknown",
    /^missing relay ordinal$/,
  );

  // The baselines carry what the programs write. The observe plan completes at
  // step 0. The receiver sets a submit's deadline from its queue time and polls
  // before it records the send.
  const written = async (label: string, test: () => void) => {
    if (!selected(`gaps: ${label}`)) return;
    await focusedCheck(`gaps: ${label}`, () => {
      test();
      passed++;
      console.log(`pass gaps: ${label}`);
    });
  };
  await written("local reference completes at step 0", () => {
    const { driver } = required(baseline.get("local-reference"));
    const complete = required(driver.find((r) => r.event === "complete"));
    assert.deepEqual([complete.step, complete.count], [0, 0]);
  });
  for (const leg of ["late-ack-close", "late-ack-end"] as const)
    await written(`${leg} submit times`, () => {
      const rows = required(baseline.get(leg)).receiver;
      const waiting = required(rows.find((r) => r.event === "submit_waiting"));
      const poll = required(rows.find((r) => r.event === "submit_race_poll"));
      const queued = required(waiting.queued_us);
      const entered = required(poll.entered_us);
      const returned = required(poll.returned_us);
      const deadline = required(poll.deadline_us);
      assert.equal(deadline - queued, 5_000_000);
      // Nothing is queued or polled between the two samples.
      assert.equal(required(poll.buffered_before), required(waiting.buffered));
      assert.ok(queued < entered && entered <= returned && returned < deadline);
      const sent = rows.find(
        (r) =>
          r.event === "ack_sent" &&
          r.stage === "submitted" &&
          r.seq === waiting.seq,
      );
      assert.equal(sent !== undefined, leg === "late-ack-end");
      if (sent) assert.ok(returned <= required(sent.sent_us));
    });
  // Reading end revokes a sent picture without calling it failed.
  await written("late ACK invalidations name the failed picture", () => {
    const revoked = (leg: Leg) =>
      required(
        required(baseline.get(leg))
          .receiver.filter((r) => r.event === "invalidated")
          .at(-1),
      );
    assert.equal(revoked("late-ack-end").reason, "end");
    assert.equal("failed_seq" in revoked("late-ack-end"), false);
    assert.equal(revoked("late-ack-close").failed_seq, 2);
  });
  await control(
    "late-ack-end without its submitted outcome",
    "late-ack-end",
    "relay-leg",
    (t) => {
      const sent = required(
        t.receiver.find(
          (r) =>
            r.event === "ack_sent" && r.stage === "submitted" && r.seq === 2,
        ),
      );
      t.receiver.splice(t.receiver.indexOf(sent), 1);
    },
    "unknown",
    /^missing receiver outcome for relayed submitted ACK stream-1:2$/,
  );
  return passed;
}
/**
 * The order rules of the driver journal: a skipped picture licenses no gesture,
 * a result ends the journal, and a gesture reaches the host after the sample of
 * the picture it names. Records are added and moved as the programs write them.
 */
async function orderControls(
  baseline: Map<Leg, Transcript>,
  scores: PictureScoreCache,
): Promise<number> {
  let passed = 0;
  async function control(
    label: string,
    leg: Leg,
    name: string,
    change: (t: Transcript) => void,
    verdict: Verdict,
    reason: RegExp,
    { overall = verdict }: { overall?: Verdict } = {},
  ): Promise<void> {
    if (!selected(`order: ${label}`)) return;
    await focusedCheck(`order: ${label}`, async () => {
      const transcript = copy(required(baseline.get(leg)));
      change(transcript);
      const report = await checkLeg(leg, transcript, scores);
      const checked = report.checks.find((c) => c.name === name);
      assert.deepEqual(
        [checked?.verdict, report.verdict],
        [verdict, overall],
        `${label}: ${JSON.stringify(report.checks.filter((c) => c.verdict !== "pass"))}`,
      );
      assert.match(required(checked).reason, reason, label);
      passed++;
      console.log(`${verdict} order: ${label} -> ${name}: ${checked?.reason}`);
    });
  }
  const insert = (rows: DriverRecord[], at: number, row: DriverRecord) => {
    rows.splice(at, 0, row);
    rows.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  };
  const sendOf = (t: Transcript, kind: DriverRecord["kind"]) =>
    required(t.driver.find((r) => r.event === "send" && r.kind === kind));
  // The driver's note for the picture a send names, written before `at`.
  const skip = (
    t: Transcript,
    of: DriverRecord,
    at: DriverRecord,
    reason = "replacement before send",
  ) =>
    insert(t.driver, t.driver.indexOf(at), {
      event: "skipped",
      ordinal: 0,
      ready: { ...required(of.ready) },
      step: of.step,
      reason,
    });
  const skippedPicture = /names a picture it had recorded as skipped/;
  for (const leg of ["live", "delay"] as const) {
    await control(
      `${leg} move after its picture was skipped`,
      leg,
      "no-input-after-fault",
      (t) => skip(t, sendOf(t, "move"), sendOf(t, "move")),
      "fail",
      skippedPicture,
    );
    await control(
      `${leg} press after its picture was skipped`,
      leg,
      "no-input-after-fault",
      (t) =>
        skip(t, sendOf(t, "down"), sendOf(t, "down"), "revoked before down"),
      "fail",
      skippedPicture,
    );
  }
  await control(
    "live skipped press beside a consideration without a verdict",
    "live",
    "no-input-after-fault",
    (t) => {
      skip(t, sendOf(t, "down"), sendOf(t, "down"), "revoked before down");
      delete required(t.driver.find((r) => r.event === "consider")).verdict;
    },
    "fail",
    skippedPicture,
  );
  // No driver writes this: it skips only a picture it holds no press on. The
  // release stays allowed all the same.
  await control(
    "live release of a held press on a skipped picture",
    "live",
    "no-input-after-fault",
    (t) => skip(t, sendOf(t, "down"), sendOf(t, "up")),
    "pass",
    /payloads checked/,
  );

  const afterResult = /recorded another row after its final result/;
  // The result rows as the driver writes them, at the offset of the move.
  const early = (t: Transcript, event: "complete" | "stopped") => {
    const move = sendOf(t, "move");
    insert(t.driver, t.driver.indexOf(move) + 1, {
      event,
      ordinal: 0,
      count: t.driver.filter((r) => r.event === "send").indexOf(move) + 1,
      journal_offset: move.journal_offset,
      ...(event === "stopped"
        ? { reason: "disconnect", run: move.run }
        : { step: 0 }),
    });
  };
  for (const event of ["stopped", "complete"] as const)
    await control(
      `live ${event} after the first move`,
      "live",
      "completion",
      (t) => early(t, event),
      "fail",
      afterResult,
    );
  await control(
    "live send after the result",
    "live",
    "completion",
    (t) =>
      insert(t.driver, t.driver.length, { ...sendOf(t, "bye"), ordinal: 0 }),
    "fail",
    afterResult,
  );
  await control(
    "live early result beside a missing host end",
    "live",
    "completion",
    (t) => {
      early(t, "stopped");
      t.host.splice(
        t.host.findIndex((r) => r.event === "end"),
        1,
      );
    },
    "fail",
    afterResult,
  );
  // The no-send plan writes one result too, when its first picture passes.
  for (const [leg, event] of [
    ["no-send", "complete"],
    ["pose", "complete"],
    ["fault-draw", "stopped"],
  ] as const)
    await control(
      `${leg} second ${event}`,
      leg,
      "completion",
      (t) => {
        const result = required(t.driver.find((r) => r.event === event));
        insert(t.driver, t.driver.length, { ...result, ordinal: 0 });
      },
      "fail",
      afterResult,
    );
  await control(
    "direct second observer second complete",
    "direct",
    "completion",
    (t) => {
      const rows = required(t.driver2);
      insert(rows, rows.length, { ...required(rows.at(-1)), ordinal: 0 });
    },
    "fail",
    /^second observer recorded another row after its final result/,
  );

  // Every other row the driver writes is refused after a result too.
  const append = (t: Transcript, row: DriverRecord) =>
    insert(t.driver, t.driver.length, row);
  const lastConsider = (t: Transcript) =>
    required(t.driver.filter((r) => r.event === "consider").at(-1));
  await control(
    "no-send consideration after the result",
    "no-send",
    "completion",
    (t) => {
      const second = required(t.receiver.filter((r) => r.event === "ready")[1]);
      append(t, {
        ...lastConsider(t),
        ready: {
          run: second.run,
          generation: second.generation!,
          stream_id: second.stream_id!,
          seq: second.seq!,
        },
        journal_offset: second.end_offset,
      });
    },
    "fail",
    afterResult,
  );
  await control(
    "live skipped after the result",
    "live",
    "completion",
    (t) => {
      const { ready, step } = lastConsider(t);
      append(t, {
        event: "skipped",
        ordinal: 0,
        ready: { ...required(ready) },
        step,
        reason: "replacement before send",
      });
    },
    "fail",
    afterResult,
  );
  await control(
    "live result removed",
    "live",
    "completion",
    (t) => {
      t.driver.pop();
    },
    "unknown",
    /^missing primary driver final record$/,
  );
  await control(
    "live row without an event after the result",
    "live",
    "completion",
    (t) => append(t, { ordinal: 0 } as DriverRecord),
    "unknown",
    /^missing primary driver final record$/,
  );
  // The leg watchdog can still run out after the no-send plan's result.
  await control(
    "no-send watchdog after the result",
    "no-send",
    "completion",
    (t) => {
      const { count, journal_offset } = required(t.driver.at(-1));
      append(t, {
        event: "inconclusive",
        ordinal: 0,
        reason: "transition deadline",
        count,
        journal_offset,
        run: t.receiver.at(-1)?.run,
      });
    },
    "unknown",
    /^driver transition or leg watchdog expired$/,
  );

  // The host rows of one gesture's two callbacks, and of the sample its picture
  // was taken with.
  const gesture = (t: Transcript, kind: "move" | "down", n = 0) => {
    const send = required(
      t.driver.filter((r) => r.event === "send" && r.kind === kind)[n],
    );
    const message = required(
      t.host.find((r) => r.event === "track_message" && r.seq === send.seq),
    );
    const received = required(
      t.host.find(
        (r) =>
          r.event === "track_received" &&
          r.source_ordinal === message.source_ordinal,
      ),
    );
    const ready = required(
      t.receiver.find(
        (r) => r.event === "ready" && r.seq === required(send.ready).seq,
      ),
    );
    const find = (event: string) =>
      required(
        t.host.find((r) => r.event === event && r.frame === ready.frame),
      );
    return {
      send,
      message,
      received,
      sample: find("sample"),
      selected: find("selected"),
    };
  };
  const renumber = (t: Transcript) => {
    t.host.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  };
  const remove = (t: Transcript, row: HostRecord) => {
    t.host.splice(t.host.indexOf(row), 1);
    renumber(t);
  };
  // Takes host rows out and writes them again just ahead of `before`.
  const moveBefore = (
    t: Transcript,
    rows: HostRecord[],
    before: HostRecord,
  ) => {
    for (const row of rows) t.host.splice(t.host.indexOf(row), 1);
    t.host.splice(t.host.indexOf(before), 0, ...rows);
    renumber(t);
  };
  // Both callbacks of one message, as the injector writes them.
  const callbacks = (g: ReturnType<typeof gesture>) => [g.received, g.message];
  const unsampled =
    /and the sample of its picture: missing evidence to judge the order/;
  // The third gesture's picture comes after the closures before it, so only
  // its own order is wrong. A press cannot go back alone without passing the
  // move of its own picture, which the track rules refuse too.
  for (const leg of ["live", "delay"] as const)
    for (const kind of ["move", "down"] as const)
      for (const which of ["both", "message", "received"] as const)
        await control(
          `${leg} ${kind} ${which} before the picture's sample`,
          leg,
          "closure",
          (t) => {
            const g = gesture(t, kind, 2);
            moveBefore(
              t,
              which === "both" ? callbacks(g) : [g[which]],
              g.sample,
            );
          },
          "fail",
          new RegExp(`^a ${kind} reached the host before the sample`),
        );
  // Between sample and selection, as a run that delivers the selection late has
  // it: the selected row orders nothing.
  await control(
    "live gesture before its picture's selection",
    "live",
    "closure",
    (t) => {
      const move = gesture(t, "move", 2),
        down = gesture(t, "down", 2);
      const moved = [...callbacks(move), ...callbacks(down)];
      moveBefore(t, moved, move.selected);
      for (const row of moved) {
        row.process_frame = move.sample.process_frame;
        row.physics_frame = move.sample.physics_frame;
      }
    },
    "pass",
    /closures$/,
  );
  await control(
    "live move before the sample beside a missing closure",
    "live",
    "closure",
    (t) => {
      const g = gesture(t, "move", 2);
      moveBefore(t, callbacks(g), g.sample);
      remove(t, required(t.host.find((r) => r.event === "closed")));
    },
    "fail",
    /^a move reached the host before the sample/,
  );
  await control(
    "live move before the sample beside a closure without its neutral flag",
    "live",
    "closure",
    (t) => {
      const g = gesture(t, "move", 2);
      moveBefore(t, callbacks(g), g.sample);
      delete required(t.host.find((r) => r.event === "closed")).neutral;
    },
    "fail",
    /^a move reached the host before the sample/,
  );
  await control(
    "live move before the sample beside a picture without one",
    "live",
    "closure",
    (t) => {
      const lost = gesture(t, "move", 1).sample;
      const g = gesture(t, "move", 2);
      moveBefore(t, callbacks(g), g.sample);
      remove(t, lost);
    },
    "fail",
    /^a move reached the host before the sample/,
  );
  for (const [label, change] of [
    [
      "picture without a sample row",
      (t: Transcript) => {
        remove(t, gesture(t, "down", 2).sample);
      },
    ],
    [
      "sample row without its frame",
      (t: Transcript) => {
        delete (gesture(t, "down", 2).sample as Partial<HostRecord>).frame;
      },
    ],
    [
      "callback without its sequence number",
      (t: Transcript) => {
        delete gesture(t, "down", 2).message.seq;
      },
    ],
    [
      "send without its picture's sequence number",
      (t: Transcript) => {
        const { send } = gesture(t, "down", 2);
        send.ready = { ...required(send.ready), seq: null as never };
      },
    ],
  ] as const)
    await control(
      `live ${label}`,
      "live",
      "closure",
      change,
      "unknown",
      unsampled,
      // The rules that read the same row give their own answer.
      { overall: label.startsWith("send") ? "fail" : "unknown" },
    );
  return passed;
}

async function run(directory: string): Promise<Pictures> {
  const pictures = new Pictures(directory);
  const scores = new PictureScoreCache();
  const baseline = new Map<Leg, Transcript>();
  // Independently fixed landmarks from the scene geometry.
  const initial = makeModel(expectedWorld(0));
  assert.equal(initial.pixels[180 * WIDTH + 230], 2);
  assert.equal(initial.pixels[180 * WIDTH + 229], 0);
  assert.equal(initial.pixels[180 * WIDTH + 275], 1);
  assert.equal(initial.pixels[180 * WIDTH + 365], 2);
  assert.equal(makeModel(expectedWorld(2)).pixels[180 * WIDTH + 388], 0);
  assert.equal(
    parseJsonl<ReceiverRecord>(Buffer.from('{"event":"é"}\n'))[0].end_offset,
    Buffer.byteLength('{"event":"é"}\n'),
  );
  const legs: Leg[] = [
    "live",
    "direct",
    "local-reference",
    "no-send",
    "pose",
    "delay",
    "fault-none",
    "fault-submit",
    "fault-draw",
    "fault-malformed",
    "fault-disconnect",
    "invalid-camera",
    "invalid-geometry",
    "late-ack-close",
    "late-ack-end",
    "center-stuck",
    "unarmed-peer",
  ];
  for (const leg of legs) {
    const transcript = await new Builder(leg, pictures).run();
    if (leg === "direct")
      transcript.relayedLive = required(baseline.get("live"));
    baseline.set(leg, transcript);
    const result = await checkLeg(leg, transcript, scores);
    // No gap before a control makes one, so assertReason accepts only its own.
    assert.ok(
      !result.checks.some((c) => c.name === "records"),
      `${leg} baseline lacks a table field`,
    );
    assert.equal(
      result.verdict,
      "pass",
      `${leg} baseline: ${JSON.stringify(result.checks.filter((c) => c.verdict !== "pass"))}`,
    );
    console.log(`pass baseline ${leg} (${result.checks.length} checks)`);
  }
  let controls = await evidenceRuleControls(baseline, scores, pictures);
  controls += await recordControls(baseline, scores);
  controls += await gapControls(baseline, scores, pictures);
  controls += await historyControls(baseline, scores, directory);
  controls += await shiftControls();
  controls += await ackRuleControls(baseline, scores);
  controls += await orderControls(baseline, scores);
  /**
   * One altered record set and what it must answer. `change` edits a copy of
   * the leg's baseline. `verdict` is that of the check `name`, whose reason
   * must match `reason`. `overall` is the leg's verdict, asserted exactly; it
   * is `verdict` unless given.
   *
   * Write the change so that only the rule under test answers: a leg that says
   * "fail" beside a check that says "unknown" holds a second fault, which would
   * hide a rule that stopped answering. Pass `overall` only where no change can
   * keep the other checks silent, and say there why.
   */
  async function control(
    label: string,
    leg: Leg,
    name: string,
    change: (t: Transcript) => void | Promise<void>,
    verdict: Verdict,
    reason: RegExp,
    {
      overall = verdict,
      base = required(baseline.get(leg)),
    }: { overall?: Verdict; base?: Transcript } = {},
  ): Promise<void> {
    if (!selected(label)) return;
    const transcript = copy(base);
    await change(transcript);
    const report = await checkLeg(leg, transcript, scores);
    const checked = report.checks.find((c) => c.name === name);
    if (focus)
      console.log(`${label}: ${report.verdict}; ${JSON.stringify(checked)}`);
    const failures = focusedFailures.length;
    await focusedCheck(label, () => {
      assert.equal(
        checked?.verdict,
        verdict,
        `${label}: ${JSON.stringify(checked ?? report)}`,
      );
      assert.equal(
        report.verdict,
        overall,
        `${label}: ${JSON.stringify(report.checks.filter((c) => c.verdict !== "pass"))}`,
      );
      assertReason(report, name, reason, label);
    });
    if (focusedFailures.length !== failures) return;
    controls++;
    console.log(`${verdict} ${label} -> ${name}: ${checked?.reason}`);
  }
  for (const [leg, connectionIndex] of [
    ["live", 0],
    ["live", 1],
    ["direct", 1],
    ["pose", 0],
    ["fault-draw", 0],
    ["fault-submit", 0],
    ["late-ack-close", 0],
    ["late-ack-end", 0],
  ] as const) {
    for (const [field, value, verdict] of [
      ["seq", undefined, "unknown"],
      ["seq", 10000, "fail"],
      ["stream_id", "foreign", "fail"],
      ["stage", undefined, "unknown"],
      ["stage", "applied", "fail"],
      ["credited", undefined, "unknown"],
      ["credited", true, "fail"],
      ["ignored", undefined, "unknown"],
      ["ignored", "duplicate", "fail"],
    ] as const)
      await control(
        `sweep-host-ack: ${leg}/${connectionIndex} received ${field} ${value}`,
        leg,
        "host-ack",
        (t) => {
          const ack = required(
            t.live[connectionIndex].records.find((r) => r.stage === "received"),
          );
          Object.assign(ack, { [field]: value });
        },
        verdict,
        /host ACK/,
      );
    await control(
      `sweep-host-ack: ${leg}/${connectionIndex} missing received before later ACK`,
      leg,
      "host-ack",
      (t) => {
        const rows = t.live[connectionIndex].records;
        rows.splice(
          rows.findIndex((r) => r.stage === "received"),
          1,
        );
      },
      "unknown",
      /missing earlier host ACK/,
    );
    await control(
      `sweep-host-ack: ${leg}/${connectionIndex} swapped received and applied`,
      leg,
      "host-ack",
      (t) => {
        const rows = t.live[connectionIndex].records;
        const first = required(rows.find((r) => r.stage === "received"));
        const second = required(rows.find((r) => r.stage === "applied"));
        first.stage = "applied";
        second.stage = "received";
      },
      "fail",
      /host ACK.*order/,
    );
  }
  await control(
    "sweep-host-ack-extra: missing submitted before next send",
    "live",
    "host-ack",
    (t) => {
      const rows = t.live[0].records;
      rows.splice(
        rows.findIndex((r) => r.stage === "submitted"),
        1,
      );
    },
    "unknown",
    /missing host ACK credit before next send/,
  );
  await control(
    "sweep-host-ack-extra: duplicate received",
    "pose",
    "host-ack",
    (t) => {
      const rows = t.live[0].records;
      const ack = required(rows.find((r) => r.stage === "received"));
      rows.splice(rows.indexOf(ack), 0, { ...ack });
    },
    "fail",
    /duplicate host ACK/,
  );
  for (const [leg, connectionIndex] of [
    ["unarmed-peer", 0],
    ["direct", 1],
    ["live", 1],
    ["late-ack-end", 0],
    ["late-ack-close", 0],
  ] as const)
    await control(
      `sweep-host-ack-summary: ${leg}/${connectionIndex} wrong count`,
      leg,
      "host-ack-summary",
      (t) => {
        t.live[connectionIndex].acks_ignored = 99;
      },
      "fail",
      /ignored ACK count disagrees/,
    );
  for (const [leg, journal, event] of [
    ["live", "receiver", "ack_sent"],
    ["direct", "receiver2", "ack_sent"],
    ["fault-draw", "receiver", "invalidated"],
    ["fault-submit", "receiver", "invalidated"],
    ["late-ack-close", "receiver", "submit_waiting"],
    ["late-ack-end", "receiver", "submit_race_poll"],
    ["pose", "receiver", "draw"],
    ["no-send", "receiver", "ready"],
    ["pose", "receiver", "accepted"],
  ] as const) {
    for (const field of ["record_sha256", "encoding"] as const) {
      if (event === "accepted" && field === "encoding") continue; // already joined to live send
      await control(
        `sweep-receiver-metadata: ${leg}/${journal} ${event} ${field}`,
        leg,
        "receiver-metadata",
        (t) => {
          const row = required(
            required(t[journal]).find((r) => r.event === event),
          );
          row[field] =
            field === "encoding"
              ? row.encoding === "patch"
                ? "full"
                : "patch"
              : "foreign-digest";
        },
        "fail",
        new RegExp(`receiver metadata.*${field}`),
      );
    }
    if (event === "draw" || event === "ready" || event === "accepted") continue;
    for (const field of ["camera", "meshes", "frame", "session_id"] as const) {
      await control(
        `sweep-receiver-metadata: ${leg}/${journal} ${event} ${field}`,
        leg,
        "receiver-metadata",
        (t) => {
          const row = required(
            required(t[journal]).find((r) => r.event === event),
          );
          Object.assign(row, {
            [field]:
              field === "camera"
                ? [
                    [1, 0, 0],
                    [0, 1, 0],
                    [0, 0, 1],
                    [100, 0, 0],
                  ]
                : field === "meshes"
                  ? []
                  : field === "frame"
                    ? 10000
                    : "foreign-session",
          });
        },
        "fail",
        new RegExp(`receiver metadata.*${field}`),
      );
    }
    for (const field of ["frame", "session_id"] as const)
      await control(
        `sweep-receiver-echo-missing: ${leg}/${journal} ${event} ${field}`,
        leg,
        "receiver-metadata",
        (t) => {
          required(required(t[journal]).find((r) => r.event === event))[field] =
            undefined;
        },
        "unknown",
        new RegExp(`missing receiver.*${field}`),
      );
  }
  await control(
    "sweep-receiver-metadata: replacement PNG differs from draw",
    "live",
    "receiver-metadata",
    (t) => {
      required(
        t.receiver.find(
          (r) => r.event === "invalidated" && r.reason === "replacement",
        ),
      ).png = "different.png";
    },
    "fail",
    /receiver metadata.*png/,
  );
  for (const event of ["accepted", "draw"] as const)
    await control(
      `sweep-receiver-echo-missing: ${event} digest`,
      "pose",
      "receiver-metadata",
      (t) => {
        required(t.receiver.find((r) => r.event === event)).record_sha256 =
          undefined;
      },
      "unknown",
      /missing receiver.*record_sha256/,
    );
  await control(
    "sweep-receiver-echo-missing: optional repeated ACK and revocation metadata",
    "live",
    "receiver-metadata",
    (t) => {
      for (const row of t.receiver.filter(
        (r) => r.event === "ack_sent" || r.event === "invalidated",
      )) {
        delete row.camera;
        delete row.meshes;
        delete row.record_sha256;
        delete row.encoding;
        delete row.png;
      }
    },
    "pass",
    /picture identity and recorded metadata agree/,
  );
  // Swap event payloads without changing the journal slots.
  const swapObserverRows = (rows: ReceiverRecord[], a: number, b: number) => {
    const inSlot = (row: ReceiverRecord, slot: ReceiverRecord) => ({
      ...row,
      ordinal: slot.ordinal,
      observer_us: slot.observer_us,
      process_frame: slot.process_frame,
      end_offset: slot.end_offset,
    });
    const first = rows[a],
      second = rows[b];
    rows[a] = inSlot(second, first);
    rows[b] = inSlot(first, second);
  };
  for (const [leg, journal] of [
    ["live", "receiver"],
    ["direct", "receiver2"],
    ["pose", "receiver"],
    ["fault-draw", "receiver"],
    ["fault-submit", "receiver"],
    ["late-ack-close", "receiver"],
    ["late-ack-end", "receiver"],
  ] as const) {
    for (const [first, second] of [
      ["accepted", "received"],
      ["received", "applied"],
      ["applied", "draw"],
    ] as const)
      await control(
        `sweep-receiver-stages: ${leg}/${journal} ${first} after ${second}`,
        leg,
        "receiver-stages",
        (t) => {
          const rows = required(t[journal]);
          const at = (event: string) =>
            rows.findIndex(
              (r) =>
                r.seq === 1 &&
                (r.event === event ||
                  (r.event === "ack_sent" && r.stage === event)),
            );
          swapObserverRows(rows, at(first), at(second));
        },
        "fail",
        /receiver stage order/,
      );
    for (const [field, value, verdict, reason] of [
      ["run", undefined, "unknown", /missing receiver stage.*run/],
      [
        "generation",
        undefined,
        "unknown",
        /missing receiver stage.*generation/,
      ],
      ["seq", undefined, "unknown", /missing receiver stage.*seq/],
      ["stream_id", undefined, "unknown", /missing receiver stage.*stream_id/],
      ["stage", undefined, "unknown", /missing receiver ACK stage/],
      ["stage", "applied", "fail", /duplicate receiver stage/],
      ["generation", 99, "fail", /receiver stage.*current picture/],
      ["seq", 99, "fail", /receiver stage.*current picture/],
      ["stream_id", "foreign", "fail", /receiver stage.*current picture/],
      ["run", "foreign", "fail", /receiver stage.*current picture/],
    ] as const)
      await control(
        `sweep-receiver-stages: ${leg}/${journal} received ${field} ${value}`,
        leg,
        "receiver-stages",
        (t) => {
          Object.assign(
            required(
              required(t[journal]).find(
                (r) => r.event === "ack_sent" && r.stage === "received",
              ),
            ),
            { [field]: value },
          );
        },
        verdict,
        reason,
      );
  }
  for (const [leg, journal] of [
    ["live", "receiver"],
    ["direct", "receiver2"],
    ["pose", "receiver"],
    ["unarmed-peer", "receiver"],
  ] as const) {
    for (const [value, verdict] of [
      [undefined, "unknown"],
      ["foreign", "fail"],
    ] as const)
      await control(
        `sweep-receiver-session: ${leg}/${journal} policy run ${value}`,
        leg,
        "receiver-session",
        (t) => {
          Object.assign(
            required(required(t[journal]).find((r) => r.event === "policies")),
            { run: value },
          );
        },
        verdict,
        /receiver journal run/,
      );
    if (leg === "unarmed-peer") continue;
    for (const generation of leg === "live" ? [1, 2] : [1]) {
      for (const [value, verdict] of [
        [undefined, "unknown"],
        ["foreign", "fail"],
      ] as const)
        await control(
          `sweep-receiver-session: ${leg}/${journal} generation ${generation} session ID ${value}`,
          leg,
          "receiver-session",
          (t) => {
            required(
              required(t[journal]).find(
                (r) => r.event === "session" && r.generation === generation,
              ),
            ).session_id = value;
          },
          verdict,
          /receiver session identity/,
        );
      await control(
        `sweep-receiver-session: ${leg}/${journal} generation ${generation} session after acceptance`,
        leg,
        "receiver-session",
        (t) => {
          const rows = required(t[journal]);
          swapObserverRows(
            rows,
            rows.findIndex(
              (r) => r.event === "session" && r.generation === generation,
            ),
            rows.findIndex(
              (r) => r.event === "accepted" && r.generation === generation,
            ),
          );
        },
        "fail",
        /receiver session follows acceptance/,
      );
    }
    await control(
      `sweep-receiver-session: ${leg}/${journal} policy after session`,
      leg,
      "receiver-session",
      (t) => {
        swapObserverRows(required(t[journal]), 0, 1);
      },
      "fail",
      /receiver policy must precede session/,
    );
  }
  for (const [leg, journal, reason] of [
    ["live", "receiver", "replacement"],
    ["live", "receiver", "disconnect"],
    ["direct", "receiver2", "end"],
    ["pose", "receiver", "end"],
    ["fault-draw", "receiver", "rigid3d-draw"],
    ["fault-submit", "receiver", "rigid3d-send"],
    ["fault-malformed", "receiver", "rigid3d-world"],
    ["late-ack-close", "receiver", "disconnect"],
    ["late-ack-end", "receiver", "end"],
  ] as const) {
    for (const [field, value, verdict] of [
      ["seq", undefined, "unknown"],
      ["generation", undefined, "unknown"],
      ["seq", 999, "fail"],
      ["generation", 999, "fail"],
      ["session_id", "foreign", "fail"],
      ["stream_id", "foreign", "fail"],
      ["reason", undefined, "unknown"],
    ] as const)
      await control(
        `sweep-receiver-revoke: ${leg}/${journal} ${reason} ${field} ${value}`,
        leg,
        "receiver-revoke",
        (t) => {
          const row = required(
            required(t[journal]).find(
              (r) => r.event === "invalidated" && r.reason === reason,
            ),
          );
          Object.assign(row, { [field]: value });
        },
        verdict,
        /missing receiver revocation|receiver revocation disagrees/,
      );
  }
  for (const [field, value, verdict] of [
    ["session_id", undefined, "unknown"],
    ["session_id", "foreign", "fail"],
    ["generation", undefined, "unknown"],
    ["generation", 999, "fail"],
    ["stream_id", undefined, "unknown"],
    ["stream_id", "foreign", "fail"],
    ["reason", "replacement", "fail"],
  ] as const)
    await control(
      `sweep-receiver-revoke: unarmed session-only ${field} ${value}`,
      "unarmed-peer",
      "receiver-revoke",
      (t) => {
        Object.assign(
          required(t.receiver.find((r) => r.event === "invalidated")),
          { [field]: value },
        );
      },
      verdict,
      /missing receiver revocation|receiver revocation disagrees|receiver replacement has no current picture/,
    );
  await control(
    "sweep-receiver-revoke: missing unarmed refusal revocation",
    "unarmed-peer",
    "receiver-revoke",
    (t) => {
      t.receiver = t.receiver.filter((r) => r.event !== "invalidated");
    },
    "unknown",
    /missing receiver revocation/,
  );
  for (const [leg, journal] of [
    ["live", "receiver"],
    ["direct", "receiver"],
    ["fault-draw", "receiver"],
    ["fault-submit", "receiver"],
    ["late-ack-close", "receiver"],
    ["late-ack-end", "receiver"],
  ] as const) {
    for (const mutation of [
      "swap",
      "remove",
      "reason",
      "next_seq",
      "missing next_seq",
    ] as const)
      await control(
        `sweep-receiver-replace: ${leg}/${journal} ${mutation}`,
        leg,
        "receiver-revoke",
        (t) => {
          const rows = required(t[journal]);
          const index = rows.findIndex(
            (r) => r.event === "invalidated" && r.reason === "replacement",
          );
          const row = required(rows[index]);
          if (mutation === "swap") swapObserverRows(rows, index, index + 1);
          else if (mutation === "remove") {
            rows.splice(index, 1);
            rows.forEach((r, i) => {
              r.ordinal = i + 1;
            });
          } else if (mutation === "reason") row.reason = "replacement-sweep";
          else if (mutation === "next_seq") row.next_seq = 999;
          else delete row.next_seq;
        },
        mutation === "missing next_seq" || mutation === "remove"
          ? "unknown"
          : "fail",
        /receiver replacement|receiver revocation disagrees/,
      );
  }
  for (const [leg, journal] of [
    ["live", "receiver"],
    ["direct", "receiver2"],
  ] as const)
    await control(
      `sweep-receiver-revoke-generation: ${leg}/${journal} failed next connection before session`,
      leg,
      "receiver-revoke",
      (t) => {
        const rows = required(t[journal]);
        const end = required(rows.filter((r) => r.event === "end_read").at(-1));
        const tail = required(rows.at(-1));
        rows.push({
          event: "invalidated",
          run: end.run,
          generation: required(end.generation) + 1,
          stream_id: "",
          session_id: null as unknown as string,
          ordinal: tail.ordinal + 1,
          observer_us: tail.observer_us + 1,
          process_frame: tail.process_frame,
          end_offset: required(tail.end_offset) + 100,
          reason: "host-error",
        });
      },
      "pass",
      /receiver revocations identify/,
    );
  for (const [leg, connection] of [
    ["live", 1],
    ["direct", 0],
    ["direct", 1],
    ["pose", 0],
    ["no-send", 0],
    ["center-stuck", 0],
    ["invalid-camera", 0],
    ["invalid-geometry", 0],
    ["local-reference", 0],
    ["fault-none", 0],
  ] as const) {
    await control(
      `sweep-all-select-send-positive: ${leg}/${connection} unaccepted transaction`,
      leg,
      "sample-join",
      (t) => {
        unacceptedSend(t, connection);
      },
      "pass",
      /accepted and .* ready pictures joined/,
    );
    for (const [field, value, verdict] of [
      ["connection", undefined, "unknown"],
      ["connection", 999, "fail"],
      ["seq", undefined, "unknown"],
      ["seq", 999, "unknown"],
      ["stream_id", undefined, "unknown"],
      ["stream_id", "foreign", "fail"],
      ["version", undefined, "unknown"],
      ["version", 999, "fail"],
      ["frame", undefined, "unknown"],
      ["frame", 999, "unknown"],
      ["session_id", undefined, "unknown"],
      ["session_id", "foreign", "unknown"],
    ] as const)
      await control(
        `sweep-all-select-send: ${leg}/${connection} selection ${field} ${value}`,
        leg,
        "sample-join",
        (t) => {
          Object.assign(unacceptedSend(t, connection).selection, {
            [field]: value,
          });
        },
        verdict,
        /selection|sample|version join/,
        // Capture keeps one session for a fixed view, so a selection of another
        // one contradicts the source samples whatever else the row says.
        {
          overall:
            field === "session_id" && value === "foreign" ? "fail" : verdict,
        },
      );
    for (const [field, value, verdict] of [
      ["seq", undefined, "unknown"],
      ["seq", 999, "unknown"],
      ["encoding", undefined, "unknown"],
      ["encoding", "full", "fail"],
      ["sample_frame", undefined, "unknown"],
      ["sample_frame", 999, "fail"],
    ] as const)
      await control(
        `sweep-all-select-send: ${leg}/${connection} send ${field} ${value}`,
        leg,
        "sample-join",
        (t) => {
          Object.assign(unacceptedSend(t, connection).send.sent, {
            [field]: value,
          });
        },
        verdict,
        /selection|send|sample/,
        // A number far beyond the next one also breaks the tap's count.
        {
          overall: field === "seq" && value === 999 ? "fail" : verdict,
        },
      );
    for (const mutation of ["missing send", "duplicate send"] as const)
      await control(
        `sweep-all-select-send: ${leg}/${connection} ${mutation}`,
        leg,
        "sample-join",
        (t) => {
          const { records, send } = unacceptedSend(t, connection);
          const index = records.indexOf(send);
          if (mutation === "missing send") records.splice(index, 1);
          else records.splice(index, 0, { ...send });
        },
        mutation === "missing send" ? "unknown" : "fail",
        /selection|send/,
      );
  }
  // Disarm can leave the last send without a selection. Recovery must accept
  // that one send, and still date its sample.
  function dropSelection(t: Transcript, selection: HostRecord) {
    t.host.splice(t.host.indexOf(selection), 1);
    t.host.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  }
  function unselectedSend(t: Transcript) {
    const added = unacceptedSend(t, 0);
    dropSelection(t, added.selection);
    return added.send.sent;
  }
  for (const leg of ["invalid-camera", "invalid-geometry"] as const) {
    const unmatched = /missing selection for post-registration live send/;
    const cases: [string, (t: Transcript) => void, Verdict, RegExp][] = [
      [
        "last send before disarm",
        (t) => {
          unselectedSend(t);
        },
        "pass",
        /resumed press used sample frame/,
      ],
      [
        "last send with an old sample",
        (t) => {
          const registered = required(
            t.host.find((r) => r.cause === "register"),
          );
          const sent = unselectedSend(t);
          const older = required(
            t.host
              .filter(
                (r) => r.event === "sample" && r.ordinal < registered.ordinal,
              )
              .at(-1),
          );
          sent.sample_frame = required(older.frame);
        },
        "fail",
        /live send used a sample from before fresh registration/,
      ],
      [
        "last send without a sample frame",
        (t) => {
          Object.assign(unselectedSend(t), { sample_frame: undefined });
        },
        "unknown",
        /missing post-registration live sample frame/,
      ],
      [
        "unselected send before the last",
        (t) => {
          const first = unacceptedSend(t, 0);
          unacceptedSend(t, 0);
          dropSelection(t, first.selection);
        },
        "unknown",
        unmatched,
      ],
      [
        "unselected last send without a disarm",
        (t) => {
          unselectedSend(t);
          required(t.live[0].records.find((r) => r.event === "end")).reason =
            "shutdown";
        },
        "unknown",
        unmatched,
      ],
    ];
    for (const [name, change, verdict, reason] of cases)
      await control(
        `unselected-send: ${leg} ${name}`,
        leg,
        "recovery",
        change,
        verdict,
        reason,
      );
  }
  // The sabotaged leg passes only if each coordinate check ran and failed.
  for (const name of [
    "outbound-coordinates",
    "ingress-coordinates",
    "pick-coordinates",
  ]) {
    const report = await checkLeg(
      "center-stuck",
      required(baseline.get("center-stuck")),
      scores,
    );
    assert.equal(
      report.checks.find((c) => c.name === name)?.verdict,
      "fail",
      `center-stuck: ${name} must run and fail`,
    );
  }
  for (const side of ["ingress", "pick"] as const)
    await control(
      `coordinates: wrong ${side} position`,
      "live",
      `${side}-coordinates`,
      (t) => {
        required(
          t.host.find(
            (r) => r.event === side && (side === "ingress" || r.pressed),
          ),
        ).position = [322, 180];
      },
      "fail",
      new RegExp(`${side} observation 1 at 322,180, expected 320,180`),
    );
  // Each axis is judged, so a position that is off in height alone must fail.
  for (const side of ["ingress", "pick"] as const)
    await control(
      `sole-rule: ${side} off on the y axis`,
      "live",
      `${side}-coordinates`,
      (t) => {
        required(
          t.host.find(
            (r) => r.event === side && (side === "ingress" || r.pressed),
          ),
        ).position = [320, 181];
      },
      "fail",
      new RegExp(
        `^${side} observation 1 at 320,181, expected 320,180 within 0\\.5 px$`,
      ),
    );
  await control(
    "transitions: presented step goes back",
    "live",
    "transitions",
    (t) => {
      const first = required(t.receiver.find((r) => r.event === "draw"));
      t.receiver.push(structuredClone(first));
    },
    "fail",
    /unlisted or regressed presented state 0 after 3/,
  );
  const stepTwo = await pictures.image(expectedWorld(2));
  await control(
    "transitions: missing presented step",
    // No gesture depends on a picture of the local reference.
    "local-reference",
    "transitions",
    (t) => {
      const kept = t.receiver.filter((r) => r.png !== stepTwo);
      assert(kept.length < t.receiver.length);
      t.receiver.splice(0, t.receiver.length, ...kept);
    },
    "unknown",
    /missing presented state 2/,
  );
  function insertHostBeforeDrain(t: Transcript, extra: Partial<HostRecord>) {
    const at = t.host.findIndex((r) => r.event === "drained");
    assert(at >= 0);
    t.host.splice(at, 0, {
      ...t.host[at],
      event: "",
      ...extra,
    });
    t.host.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  }
  for (const [name, row] of [
    [
      "ingress",
      {
        event: "ingress",
        kind: "move",
        button: 0,
        pressed: false,
        position: [320, 180],
      },
    ],
    [
      "pick",
      {
        event: "pick",
        recipient: "front",
        button: 1,
        pressed: true,
        position: [320, 180],
      },
    ],
  ] as const)
    await control(
      `no-send-effects: unexpected host ${name}`,
      "no-send",
      "no-send-effects",
      (t) => insertHostBeforeDrain(t, row as Partial<HostRecord>),
      "fail",
      /unexpected gesture or host input effect/,
    );
  await control(
    "no-send-effects: no drained barrier",
    "no-send",
    "no-send-effects",
    (t) => {
      const at = t.host.findIndex((r) => r.event === "drained");
      assert(at >= 0);
      t.host.splice(at, 1);
    },
    "unknown",
    /missing closure barrier/,
  );
  const considered = (t: Transcript) =>
    required(t.driver.find((r) => r.event === "consider"));
  await control(
    "no-send-effects: first picture considered with other bytes",
    "no-send",
    "no-send-effects",
    (t) => {
      considered(t).png_sha256 = "0".repeat(64);
    },
    "fail",
    /no-send verdict does not match the first picture/,
  );
  await control(
    "no-send-effects: first picture not passed",
    "no-send",
    "no-send-effects",
    // As the driver writes a picture it could not read: no hash, no pass.
    (t) => {
      considered(t).verdict = "unknown";
      delete considered(t).png_sha256;
    },
    "unknown",
    /missing no-send first picture verdict/,
  );
  for (const leg of ["late-ack-close", "late-ack-end"] as const) {
    for (const boundary of [
      "submit_waiting",
      leg === "late-ack-close" ? "submit_unresolved" : "end_read",
    ] as const)
      await control(
        `sweep-late-poll: ${leg} poll crosses ${boundary}`,
        leg,
        "late-ack",
        (t) => {
          const poll = t.receiver.findIndex(
            (r) => r.event === "submit_race_poll",
          );
          const other = t.receiver.findIndex((r) => r.event === boundary);
          swapObserverRows(t.receiver, poll, other);
        },
        "fail",
        /late poll is outside pending submit waiting and outcome/,
      );
    if (leg === "late-ack-end")
      await control(
        "sweep-late-poll: drained poll before recorded submitted",
        leg,
        "late-ack",
        (t) => {
          const poll = t.receiver.findIndex(
            (r) => r.event === "submit_race_poll",
          );
          swapObserverRows(t.receiver, poll, poll - 1);
        },
        "fail",
        /poll/,
      );
    for (const mutation of [
      "missing reason",
      "wrong reason",
      "duplicate",
    ] as const)
      await control(
        `sweep-live-end: ${leg} ${mutation}`,
        leg,
        "late-ack",
        (t) => {
          const records = t.live[0].records;
          const index = records.findIndex((r) => r.event === "end");
          const end = required(records[index]);
          if (mutation === "missing reason") delete end.reason;
          else if (mutation === "wrong reason") end.reason = "shutdown";
          else records.splice(index, 0, { ...end });
        },
        mutation === "missing reason" ? "unknown" : "fail",
        /host end/,
      );
  }
  const clickingLegs = [
    "live",
    "direct",
    "center-stuck",
    "delay",
    "fault-none",
    "invalid-camera",
    "invalid-geometry",
  ] as const;
  const driverRefFields = [
    ["run", "foreign"],
    ["generation", 999],
    ["stream_id", "foreign"],
    ["seq", 999],
  ] as const;
  function insertDriverBefore(
    t: Transcript,
    before: DriverRecord,
    row: DriverRecord,
  ) {
    t.driver.splice(t.driver.indexOf(before), 0, row);
    t.driver.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  }
  function supersededRelease(t: Transcript) {
    const up = required(t.driver.find((r) => r.kind === "up"));
    const ref = required(up.ready);
    const revoked = required(
      t.receiver.find(
        (r) =>
          r.event === "invalidated" &&
          r.reason === "replacement" &&
          sameRef(r, ref),
      ),
    );
    up.journal_offset = revoked.end_offset;
    up.reason = "superseded";
    const note: DriverRecord = {
      event: "superseded",
      ordinal: 0,
      ready: { ...ref },
      step: up.step,
      journal_offset: up.journal_offset,
      reason: up.reason,
    };
    insertDriverBefore(t, up, note);
    return { up, note };
  }
  function sameRef(row: ReceiverRecord, ref: PictureRef) {
    return (
      row.run === ref.run &&
      row.generation === ref.generation &&
      row.stream_id === ref.stream_id &&
      row.seq === ref.seq
    );
  }
  // A run with one more picture before gesture 2. An invalid leg's driver pauses
  // on the pictures after gesture 1, so there it stands before gesture 3.
  const pauses = (leg: Leg) =>
    leg === "invalid-camera" || leg === "invalid-geometry";
  const twoPictures = new Map<Leg, Transcript>();
  for (const leg of clickingLegs) {
    const builder = new Builder(leg, pictures);
    builder.waits = pauses(leg) ? [0, 1] : [1];
    const transcript = await builder.run();
    if (leg === "direct")
      transcript.relayedLive = required(twoPictures.get("live"));
    twoPictures.set(leg, transcript);
  }
  // The driver considered the earlier picture and recorded it as skipped: before
  // it moved, so both gestures name the later one, or between its move on the
  // earlier one and the press on the later.
  function skippedReady(t: Transcript, reason = "replacement before send") {
    const move = required(
      t.driver.filter((r) => r.event === "send" && r.kind === "move")[
        t.driver.some((r) => r.event === "paused") ? 2 : 1
      ],
    );
    const later = required(move.ready);
    const considered = required(
      t.driver.find(
        (r) =>
          r.event === "consider" &&
          r.step === move.step &&
          r.ready?.seq === later.seq,
      ),
    );
    const readies = t.receiver.filter((r) => r.event === "ready");
    const earlier = required(
      readies[readies.findIndex((r) => r.seq === later.seq) - 1],
    );
    const ref = {
      run: earlier.run,
      generation: earlier.generation!,
      stream_id: earlier.stream_id!,
      seq: earlier.seq!,
    };
    const seen: DriverRecord = {
      ...considered,
      ready: { ...ref },
      journal_offset: earlier.end_offset,
    };
    const note: DriverRecord = {
      event: "skipped",
      ordinal: 0,
      ready: { ...ref },
      step: move.step,
      reason,
    };
    insertDriverBefore(t, considered, seen);
    if (reason === "revoked before down") {
      move.ready = { ...ref };
      move.journal_offset = earlier.end_offset;
      t.driver.splice(t.driver.indexOf(considered), 1);
      const down = required(t.driver[t.driver.indexOf(move) + 1]);
      insertDriverBefore(t, down, note);
      insertDriverBefore(t, down, considered);
    } else insertDriverBefore(t, considered, note);
    return note;
  }
  for (const leg of clickingLegs) {
    for (const kind of ["move", "down", "up"] as const)
      await control(
        `sweep-driver-run: ${leg} ${kind} foreign payload run`,
        leg,
        "no-input-after-fault",
        (t) => {
          required(t.driver.find((r) => r.kind === kind)).run =
            leg === "direct" ? "receiver-2" : "foreign";
        },
        "fail",
        /driver.*run/,
      );
    for (const kind of ["hello", "move", "down", "up", "bye"] as const)
      await control(
        `sweep-driver-run-missing: ${leg} ${kind}`,
        leg,
        "no-input-after-fault",
        (t) => {
          delete required(t.driver.find((r) => r.kind === kind)).run;
        },
        "unknown",
        /missing driver.*run/,
      );
    if (leg === "live" || leg === "direct")
      for (const [field, wrong] of driverRefFields)
        for (const value of [undefined, wrong]) {
          // prefix() reads the primary journal whatever run a record names, so
          // only the comparison with the held press refuses a foreign one.
          await control(
            `sweep-driver-run: ${leg} release ${field} ${value}`,
            leg,
            "no-input-after-fault",
            (t) => {
              Object.assign(
                required(t.driver.find((r) => r.kind === "up")?.ready),
                { [field]: value },
              );
            },
            value === undefined ? "unknown" : "fail",
            field === "run" && value !== undefined
              ? /^driver release ready identity disagrees with held press$/
              : /driver.*release|driver.*ready/,
          );
        }
  }
  for (const leg of [
    "fault-disconnect",
    "fault-draw",
    "fault-malformed",
    "fault-submit",
    "late-ack-close",
    "late-ack-end",
    "invalid-camera",
    "invalid-geometry",
  ] as const)
    await control(
      `sweep-driver-run-missing: ${leg} boundary`,
      leg,
      "no-input-after-fault",
      (t) => {
        delete required(
          t.driver.find((r) => r.event === "stopped" || r.event === "resumed"),
        ).run;
      },
      "unknown",
      /missing driver.*run/,
    );
  for (const leg of ["live", "direct"] as const) {
    await control(
      `sweep-driver-run-positive: ${leg} superseded held press`,
      leg,
      "no-input-after-fault",
      (t) => {
        supersededRelease(t);
      },
      "pass",
      /payloads checked/,
    );
    await control(
      `sweep-driver-run: ${leg} superseded release wrong reason`,
      leg,
      "no-input-after-fault",
      (t) => {
        supersededRelease(t).up.reason = "other";
      },
      "fail",
      /driver.*release/,
    );
  }
  for (const leg of clickingLegs) {
    for (const [field, wrong] of driverRefFields) {
      const values =
        leg === "live" || leg === "direct" ? [undefined, wrong] : [wrong];
      for (const value of values)
        await control(
          `sweep-driver-aux-ref: ${leg} skipped ${field} ${value}`,
          leg,
          "no-input-after-fault",
          (t) => {
            Object.assign(required(skippedReady(t).ready), { [field]: value });
          },
          value === undefined || field !== "run" ? "unknown" : "fail",
          /driver.*skipped/,
          { base: twoPictures.get(leg) },
        );
    }
  }
  for (const leg of ["live", "direct"] as const) {
    for (const [field, wrong] of driverRefFields)
      for (const value of [undefined, wrong])
        await control(
          `sweep-driver-aux-ref: ${leg} superseded ${field} ${value}`,
          leg,
          "no-input-after-fault",
          (t) => {
            Object.assign(required(supersededRelease(t).note.ready), {
              [field]: value,
            });
          },
          value === undefined ? "unknown" : "fail",
          /driver.*superseded/,
        );
    for (const value of [undefined, 0])
      await control(
        `sweep-driver-aux-ref: ${leg} superseded offset ${value}`,
        leg,
        "no-input-after-fault",
        (t) => {
          supersededRelease(t).note.journal_offset = value;
        },
        value === undefined ? "unknown" : "fail",
        /driver.*superseded/,
      );
    await control(
      `sweep-driver-aux-ref-positive: ${leg} skipped ready without offset`,
      leg,
      "no-input-after-fault",
      (t) => {
        skippedReady(t);
      },
      "pass",
      /payloads checked/,
      { base: twoPictures.get(leg) },
    );
  }
  for (const leg of ["live", "direct"] as const) {
    await control(
      `sweep-driver-aux-ref: ${leg} revoked-before-down missing skipped identity`,
      leg,
      "no-input-after-fault",
      (t) => {
        Object.assign(required(skippedReady(t, "revoked before down").ready), {
          generation: undefined,
        });
      },
      "unknown",
      /driver.*skipped/,
      { base: twoPictures.get(leg) },
    );
    await control(
      `sweep-driver-aux-ref-positive: ${leg} revoked-before-down skipped ref`,
      leg,
      "no-input-after-fault",
      (t) => {
        skippedReady(t, "revoked before down");
      },
      "pass",
      /payloads checked/,
      { base: twoPictures.get(leg) },
    );
    await control(
      `sweep-driver-aux-ref: ${leg} missing superseded note`,
      leg,
      "no-input-after-fault",
      (t) => {
        const { note } = supersededRelease(t);
        t.driver.splice(t.driver.indexOf(note), 1);
        t.driver.forEach((r, i) => {
          r.ordinal = i + 1;
        });
      },
      "unknown",
      /missing driver.*superseded/,
    );
  }
  const rowOffset = (rows: ReceiverRecord[], event: string) =>
    required(required(rows.find((r) => r.event === event)).end_offset);
  const completeControls: [string, Leg, (t: Transcript) => void, Verdict][] =
    [];
  for (const leg of [
    ...clickingLegs,
    "local-reference",
    "no-send",
    "pose",
  ] as const) {
    const final = (t: Transcript) => required(t.driver.at(-1));
    completeControls.push(
      [
        `${leg} missing offset`,
        leg,
        (t) => {
          delete final(t).journal_offset;
        },
        "unknown",
      ],
      [
        `${leg} offset inside a row`,
        leg,
        (t) => {
          final(t).journal_offset = required(final(t).journal_offset) - 1;
        },
        "fail",
      ],
      [
        `${leg} zero offset`,
        leg,
        (t) => {
          final(t).journal_offset = 0;
        },
        "fail",
      ],
    );
  }
  for (const leg of clickingLegs)
    completeControls.push([
      `${leg} offset before the last send`,
      leg,
      (t) => {
        required(t.driver.at(-1)).journal_offset = rowOffset(
          t.receiver,
          "ready",
        );
      },
      "fail",
    ]);
  completeControls.push(
    [
      "second observer missing offset",
      "direct",
      (t) => {
        delete required(t.driver2?.at(-1)).journal_offset;
      },
      "unknown",
    ],
    [
      "second observer offset inside a row",
      "direct",
      (t) => {
        const final = required(t.driver2?.at(-1));
        final.journal_offset = required(final.journal_offset) - 1;
      },
      "fail",
    ],
    [
      "no-send missing picture",
      "no-send",
      (t) => {
        delete required(t.driver.at(-1)).ready;
      },
      "unknown",
    ],
    [
      "no-send missing picture seq",
      "no-send",
      (t) => {
        Object.assign(required(required(t.driver.at(-1)).ready), {
          seq: undefined,
        });
      },
      "unknown",
    ],
    [
      "no-send later picture",
      "no-send",
      (t) => {
        required(required(t.driver.at(-1)).ready).seq += 1;
      },
      "fail",
    ],
    [
      "no-send offset before its picture",
      "no-send",
      (t) => {
        required(t.driver.at(-1)).journal_offset = rowOffset(
          t.receiver,
          "session",
        );
      },
      "fail",
    ],
  );
  for (const [label, leg, change, verdict] of completeControls)
    await control(
      `sweep-driver-complete: ${label}`,
      leg,
      "completion",
      change,
      verdict,
      /completion|receiver journal boundaries/,
    );
  for (const leg of clickingLegs) {
    const hello = (t: Transcript) =>
      required(t.driver.find((r) => r.kind === "hello"));
    await control(
      `sweep-driver-hello: ${leg} offset before the readying picture`,
      leg,
      "no-input-after-fault",
      (t) => {
        hello(t).journal_offset = rowOffset(t.receiver, "session");
      },
      "fail",
      /hello precedes/,
    );
    await control(
      `sweep-driver-hello: ${leg} missing favorable consideration`,
      leg,
      "no-input-after-fault",
      (t) => {
        // The picture's one row goes behind the hello, so the move still finds
        // its verdict and only the hello has none before it.
        const sent = hello(t);
        const early = t.driver
          .slice(0, t.driver.indexOf(sent))
          .filter((r) => r.event === "consider");
        t.driver = t.driver.filter((r) => !early.includes(r));
        t.driver.splice(t.driver.indexOf(sent) + 1, 0, ...early);
        t.driver.forEach((r, i) => {
          r.ordinal = i + 1;
        });
      },
      "unknown",
      /consideration before hello/,
    );
  }
  for (const leg of ["invalid-camera", "invalid-geometry"] as const) {
    const paused = (t: Transcript) =>
      required(t.driver.find((r) => r.event === "paused"));
    const judged = (t: Transcript) =>
      required(
        t.driver
          .slice(0, t.driver.indexOf(paused(t)))
          .filter((r) => r.event === "consider")
          .at(-1),
      );
    const pauseControls: [string, (t: Transcript) => void, Verdict, RegExp][] =
      [
        [
          "offset inside a row",
          (t) => {
            paused(t).journal_offset = required(paused(t).journal_offset) - 1;
          },
          "fail",
          /paused offset/,
        ],
        [
          "missing picture seq",
          (t) => {
            Object.assign(required(paused(t).ready), { seq: undefined });
          },
          "unknown",
          /missing paused picture/,
        ],
        [
          "missing step",
          (t) => {
            delete paused(t).step;
          },
          "unknown",
          /missing paused picture/,
        ],
        [
          "picture never shown",
          (t) => {
            required(paused(t).ready).seq += 1000;
          },
          "fail",
          /paused picture is not/,
        ],
        [
          "pressed picture",
          (t) => {
            const down = t.driver
              .slice(0, t.driver.indexOf(paused(t)))
              .filter((r) => r.kind === "down")
              .at(-1);
            paused(t).ready = { ...required(down?.ready) };
          },
          "fail",
          /paused picture is not/,
        ],
        [
          "picture shown only after the pause",
          (t) => {
            const later = required(
              t.receiver.find(
                (r) =>
                  r.event === "ready" &&
                  required(r.end_offset) > required(paused(t).journal_offset),
              ),
            );
            required(paused(t).ready).seq = required(later.seq);
          },
          "fail",
          /paused picture is not/,
        ],
        [
          "missing consideration",
          (t) => {
            t.driver.splice(t.driver.indexOf(judged(t)), 1);
            t.driver.forEach((r, i) => {
              r.ordinal = i + 1;
            });
          },
          "unknown",
          /consideration of the paused picture/,
        ],
        [
          "wrong step",
          (t) => {
            paused(t).step = required(paused(t).step) + 1;
          },
          "fail",
          /favorable consideration at its step/,
        ],
      ];
    for (const [label, change, verdict, reason] of pauseControls)
      await control(
        `sweep-driver-pause: ${leg} ${label}`,
        leg,
        "pause-single-use",
        change,
        verdict,
        reason,
      );
  }
  const renumberHost = (t: Transcript) => {
    t.host.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  };
  for (const leg of clickingLegs) {
    const opened = (t: Transcript) =>
      required(t.host.find((r) => r.event === "track_opened"));
    const close = (t: Transcript, at: number, source = 1) => {
      t.host.splice(at, 0, {
        ...opened(t),
        event: "track_closed",
        source,
        reason: "closed",
      });
      renumberHost(t);
    };
    const firstMessage = (t: Transcript) =>
      t.host.findIndex((r) => r.event === "track_message");
    const lifeControls: [string, (t: Transcript) => void, Verdict, RegExp][] = [
      [
        "missing opening",
        (t) => {
          t.host.splice(t.host.indexOf(opened(t)), 1);
          renumberHost(t);
        },
        "unknown",
        /missing track_opened/,
      ],
      [
        "missing opening source",
        (t) => {
          delete opened(t).source;
        },
        "unknown",
        /missing source on track_opened/,
      ],
      [
        "foreign opening source",
        (t) => {
          opened(t).source = 2;
        },
        "fail",
        /track_opened source disagrees/,
      ],
      [
        "opening after the first message",
        (t) => {
          const [row] = t.host.splice(t.host.indexOf(opened(t)), 1);
          t.host.splice(firstMessage(t) + 1, 0, row);
          renumberHost(t);
        },
        "fail",
        /preceded its track opening/,
      ],
      [
        "closure before a message",
        (t) => close(t, firstMessage(t)),
        "fail",
        /followed its track closure/,
      ],
      [
        "closure before the opening",
        (t) => close(t, t.host.indexOf(opened(t))),
        "fail",
        /closed before it opened/,
      ],
      [
        "foreign closure source",
        (t) =>
          close(t, t.host.map((r) => r.event !== "end").lastIndexOf(true), 2),
        "fail",
        /track_closed source disagrees/,
      ],
      [
        "missing closure source",
        (t) => {
          const at = t.host.map((r) => r.event !== "end").lastIndexOf(true);
          close(t, at);
          delete t.host[at].source;
        },
        "unknown",
        /missing source on track_closed/,
      ],
    ];
    for (const [label, change, verdict, reason] of lifeControls)
      await control(
        `sweep-track-life: ${leg} ${label}`,
        leg,
        "track-pairs",
        change,
        verdict,
        reason,
      );
  }
  function unusedConsider(t: Transcript): DriverRecord {
    // A consideration can remain unused, including after a newer picture arrives.
    const original = required(t.driver.find((r) => r.event === "consider"));
    const row = {
      ...original,
      ready: { ...required(original.ready) },
      ordinal: 0,
    };
    const next = required(t.driver[t.driver.indexOf(original) + 1]);
    insertDriverBefore(t, next, row);
    return row;
  }
  const releaseUps = (t: Transcript) =>
    t.host.filter((r) => r.event === "ingress" && r.kind === "up");
  const releasePick = (up: HostRecord): HostRecord => ({
    event: "pick",
    ordinal: 0,
    process_frame: up.process_frame,
    physics_frame: up.physics_frame,
    us: up.us,
    recipient: "front",
    pressed: false,
    position: [up.position![0], up.position![1]],
    button: 1,
    transition: "none",
  });
  const withReleasePicks = (t: Transcript) => {
    for (const up of releaseUps(t))
      t.host.splice(t.host.indexOf(up) + 1, 0, releasePick(up));
    renumberHost(t);
    return t.host.filter((r) => r.event === "pick" && r.pressed === false);
  };
  const pickLegs = [
    "live",
    "direct",
    "local-reference",
    "delay",
    "fault-none",
    "invalid-camera",
    "invalid-geometry",
  ] as const;
  for (const leg of pickLegs) {
    const pickControls: [
      string,
      (t: Transcript, picks: HostRecord[]) => void,
      Verdict,
      RegExp,
    ][] = [
      ["one per release", () => {}, "pass", /3 release picks/],
      [
        "a release may have no pick",
        (t, picks) => {
          t.host.splice(t.host.indexOf(picks[1]), 1);
        },
        "pass",
        /2 release picks/,
      ],
      [
        "pick in a later frame",
        (t, picks) => {
          t.host.splice(t.host.indexOf(picks[0]), 1);
          t.host.splice(t.host.indexOf(releaseUps(t)[1]) + 1, 0, picks[0]);
        },
        "pass",
        /3 release picks/,
      ],
      [
        "moved position",
        (_t, picks) => {
          picks[0].position = [picks[0].position![0] + 20, 0];
        },
        "fail",
        /matches no unclaimed/,
      ],
      [
        "other button",
        (_t, picks) => {
          picks[0].button = 2;
        },
        "fail",
        /matches no unclaimed/,
      ],
      [
        "claimed twice",
        (t, picks) => {
          t.host.splice(t.host.indexOf(picks[0]), 0, { ...picks[0] });
        },
        "fail",
        /matches no unclaimed/,
      ],
      [
        "before its ingress",
        (t, picks) => {
          t.host.splice(t.host.indexOf(picks[0]), 1);
          t.host.splice(t.host.indexOf(releaseUps(t)[0]), 0, picks[0]);
        },
        "fail",
        /matches no unclaimed/,
      ],
      [
        "missing position",
        (_t, picks) => {
          delete picks[0].position;
        },
        "unknown",
        /missing release pick/,
      ],
      [
        "missing ingress position",
        (t) => {
          delete releaseUps(t)[0].position;
        },
        "unknown",
        /missing release ingress/,
      ],
    ];
    for (const [label, change, verdict, reason] of pickControls)
      await control(
        `sweep-host-pick-release: ${leg} ${label}`,
        leg,
        "release-picks",
        (t) => {
          change(t, withReleasePicks(t));
          renumberHost(t);
        },
        verdict,
        reason,
      );
  }
  {
    const down = (t: Transcript) =>
      required(t.host.find((r) => r.event === "ingress" && r.kind === "down"));
    const move = (t: Transcript) =>
      required(t.host.find((r) => r.event === "ingress" && r.kind === "move"));
    const press = (t: Transcript) =>
      required(t.host.find((r) => r.event === "pick" && r.pressed === true));
    const everyPress = (t: Transcript) => {
      for (const r of t.host)
        if (
          (r.event === "ingress" && r.kind === "down") ||
          (r.event === "pick" && r.pressed === true)
        )
          r.button = 2;
    };
    const buttonControls: [
      string,
      string,
      (t: Transcript) => void,
      Verdict,
      RegExp,
    ][] = [
      [
        "ingress button 2",
        "neutral-release",
        (t) => {
          down(t).button = 2;
        },
        "fail",
        /button 2 is not the left button/,
      ],
      [
        "ingress pressed false",
        "neutral-release",
        (t) => {
          down(t).pressed = false;
        },
        "fail",
        /kind down disagrees with button\/pressed/,
      ],
      [
        "ingress button missing",
        "neutral-release",
        (t) => {
          delete down(t).button;
        },
        "unknown",
        /lacks button\/pressed/,
      ],
      [
        "ingress pressed missing",
        "neutral-release",
        (t) => {
          delete down(t).pressed;
        },
        "unknown",
        /lacks button\/pressed/,
      ],
      [
        "move with a button",
        "neutral-release",
        (t) => {
          move(t).button = 1;
        },
        "fail",
        /move carries a button or a press/,
      ],
      [
        "move with a press",
        "neutral-release",
        (t) => {
          move(t).pressed = true;
        },
        "fail",
        /move carries a button or a press/,
      ],
      [
        "pick button 2",
        "one-transition-per-press",
        (t) => {
          press(t).button = 2;
        },
        "fail",
        /press 1 used button 2/,
      ],
      [
        "pick button missing",
        "one-transition-per-press",
        (t) => {
          delete press(t).button;
        },
        "unknown",
        /press 1 lacks button/,
      ],
      [
        "button 2 on every press, ingress",
        "neutral-release",
        everyPress,
        "fail",
        /button 2 is not the left button/,
      ],
      [
        "button 2 on every press, pick",
        "one-transition-per-press",
        everyPress,
        "fail",
        /press 1 used button 2/,
      ],
    ];
    for (const [label, name, change, verdict, reason] of buttonControls)
      await control(
        `left-button: live ${label}`,
        "live",
        name,
        change,
        verdict,
        reason,
      );
  }
  {
    // Moves one callback of the first gesture behind that gesture's closure.
    const late = (t: Transcript, event: string, kind: string) => {
      const message = required(
        t.host.find((r) => r.event === "track_message" && r.kind === kind),
      );
      const row = required(
        t.host.find(
          (r) =>
            r.event === event && r.source_ordinal === message.source_ordinal,
        ),
      );
      t.host.splice(t.host.indexOf(row), 1);
      const close = required(t.host.find((r) => r.event === "closed"));
      t.host.splice(t.host.indexOf(close) + 1, 0, row);
      renumberHost(t);
    };
    for (const leg of ["live", "direct"] as const) {
      for (const kind of ["down", "up"] as const)
        for (const event of ["track_message", "track_received"])
          await control(
            `gesture-callbacks: ${leg} ${kind} ${event} after closure`,
            leg,
            "closure",
            (t) => late(t, event, kind),
            "fail",
            new RegExp(`${kind} callbacks of gesture 1 followed its closure`),
          );
      await control(
        `gesture-callbacks: ${leg} move track_received after closure`,
        leg,
        "closure",
        (t) => late(t, "track_received", "move"),
        "fail",
        /move callbacks of gesture 1 followed its closure/,
      );
      await control(
        `gesture-callbacks: ${leg} down and up callbacks after closure`,
        leg,
        "closure",
        (t) => {
          for (const kind of ["down", "up"] as const) {
            late(t, "track_received", kind);
            late(t, "track_message", kind);
          }
        },
        "fail",
        /callbacks of gesture 1 followed its closure/,
      );
      await control(
        `gesture-callbacks: ${leg} missing received callback`,
        leg,
        "closure",
        (t) => {
          const at = t.host.findIndex((r) => r.event === "track_received");
          // The first is the hello; the second is the first gesture's move.
          t.host.splice(
            t.host.findIndex((r, i) => i > at && r.event === "track_received"),
            1,
          );
          renumberHost(t);
        },
        "unknown",
        /missing received callback for gesture 1/,
      );
    }
  }
  for (const leg of ["invalid-camera", "invalid-geometry"] as const) {
    const row = (t: Transcript, event: string) =>
      required(t.driver.find((r) => r.event === event));
    const sent = (t: Transcript, kind: string, index: number) =>
      required(
        t.driver.filter((r) => r.event === "send" && r.kind === kind)[index],
      );
    const renumberDriver = (t: Transcript) => {
      t.driver.forEach((r, i) => {
        r.ordinal = i + 1;
      });
    };
    const pauseControls: [string, (t: Transcript) => void, RegExp][] = [
      [
        "second move on the held picture",
        (t) => {
          const paused = row(t, "paused");
          const move = sent(t, "move", 1);
          t.driver.splice(t.driver.indexOf(move), 1);
          move.ready = paused.ready;
          move.journal_offset = paused.journal_offset;
          t.driver.splice(t.driver.indexOf(paused), 0, move);
          renumberDriver(t);
        },
        /not between the first release and the second move/,
      ],
      [
        "whole pause before the first release",
        (t) => {
          const pair = [row(t, "paused"), row(t, "resumed")];
          for (const r of pair) t.driver.splice(t.driver.indexOf(r), 1);
          t.driver.splice(t.driver.indexOf(sent(t, "up", 0)), 0, ...pair);
          renumberDriver(t);
        },
        /not between the first release and the second move/,
      ],
      [
        "a second pause",
        (t) => {
          const pair = [{ ...row(t, "paused") }, { ...row(t, "resumed") }];
          t.driver.splice(t.driver.indexOf(row(t, "resumed")) + 1, 0, ...pair);
          renumberDriver(t);
        },
        /exactly one pause\/resume pair/,
      ],
      [
        "second release on the held picture",
        (t) => {
          sent(t, "up", 1).ready = row(t, "paused").ready;
        },
        /reused a pre-pause\/resume picture/,
      ],
    ];
    for (const [label, change, reason] of pauseControls)
      await control(
        `scripted-pause: ${leg} ${label}`,
        leg,
        "pause-single-use",
        change,
        "fail",
        reason,
      );
  }
  for (const leg of ["invalid-camera", "invalid-geometry"] as const) {
    const stateRow = (t: Transcript, cause: string) =>
      required(
        t.host.find((r) => r.event === "state" && r.cause?.startsWith(cause)),
      );
    const attempts = (t: Transcript) =>
      t.host.filter((r) => r.event === "refused");
    const priorSample = (t: Transcript) =>
      required(
        t.host
          .slice(0, t.host.indexOf(stateRow(t, "invalidate-")))
          .filter((r) => r.event === "sample")
          .at(-1),
      );
    const laterSample = (t: Transcript) =>
      required(
        t.host
          .slice(t.host.indexOf(stateRow(t, "register")))
          .find((r) => r.event === "sample"),
      );
    const hudRows: [string, (t: Transcript) => HostRecord][] = [
      ["invalidate state", (t) => stateRow(t, "invalidate-")],
      ["restore state", (t) => stateRow(t, "restore")],
      ["attempt before restore", (t) => required(attempts(t)[0])],
      ["attempt after restore", (t) => required(attempts(t).at(-1))],
    ];
    for (const [label, row] of hudRows) {
      await control(
        `sweep-refusal-hud: ${leg} ${label} green`,
        leg,
        "refusal",
        (t) => {
          row(t).hud = [0, 255, 0, 255];
        },
        "fail",
        /HUD is not magenta/,
      );
      await control(
        `sweep-refusal-hud: ${leg} ${label} missing`,
        leg,
        "refusal",
        (t) => {
          delete row(t).hud;
        },
        "unknown",
        /missing (invalidate|restore|refused attempt) HUD/,
      );
    }
    const attemptControls: [
      string,
      (t: Transcript) => void,
      Verdict,
      RegExp,
    ][] = [
      [
        "foreign session",
        (t) => {
          attempts(t)[0].session_id = "foreign";
        },
        "fail",
        /another capture session/,
      ],
      [
        "missing prior session",
        (t) => {
          delete priorSample(t).session_id;
        },
        "unknown",
        /missing capture sample before/,
      ],
      [
        "frame far ahead",
        (t) => {
          attempts(t)[0].frame! += 100_000;
        },
        "fail",
        /strictly increasing/,
      ],
      [
        "frame of the prior sample",
        (t) => {
          attempts(t)[0].frame = priorSample(t).frame;
        },
        "fail",
        /strictly increasing/,
      ],
      [
        "frame of the later sample",
        (t) => {
          required(attempts(t).at(-1)).frame = laterSample(t).frame;
        },
        "fail",
        /strictly increasing/,
      ],
      [
        "frames exchanged",
        (t) => {
          const [first, second] = attempts(t);
          [first.frame, second.frame] = [second.frame, first.frame];
        },
        "fail",
        /strictly increasing/,
      ],
      [
        "missing later frame",
        (t) => {
          delete laterSample(t).frame;
        },
        "unknown",
        /missing capture sample after/,
      ],
    ];
    for (const [label, change, verdict, reason] of attemptControls)
      await control(
        `sweep-refusal-attempt: ${leg} ${label}`,
        leg,
        "refusal",
        change,
        verdict,
        reason,
      );
  }
  const unarmedControls: [string, string | undefined, Verdict, RegExp][] = [
    [
      "the host's error text",
      'protocol: bad control message: unknown key "rigid3d" for type hello',
      "pass",
      /close 1002/,
    ],
    [
      "another close code",
      "protocol: the host closed with 1008",
      "fail",
      /did not record this refusal/,
    ],
    [
      "another host error",
      "protocol: bad control message: no hello",
      "fail",
      /did not record this refusal/,
    ],
    ["missing detail", undefined, "unknown", /missing receiver detail/],
  ];
  for (const [label, detail, verdict, reason] of unarmedControls)
    await control(
      `sweep-unarmed-close: ${label}`,
      "unarmed-peer",
      "refusal",
      (t) => {
        required(t.receiver.find((r) => r.event === "invalidated")).detail =
          detail;
      },
      verdict,
      reason,
    );
  for (const leg of [...clickingLegs, "no-send"] as const) {
    for (const [field, wrong, verdict] of [
      ["journal_offset", 0, "fail"],
      ["journal_offset", undefined, "unknown"],
      ["png_sha256", "wrong-hash", "fail"],
      ["png_sha256", undefined, "unknown"],
      ["verdict", "fail", "fail"],
      ["verdict", undefined, "unknown"],
    ] as const) {
      // Without one of these two fields the journal gets no further than the
      // guarded reader, whatever the consideration rule would say.
      const reader =
        wrong === undefined &&
        (field === "journal_offset" ||
          (field === "verdict" && leg !== "no-send"));
      await control(
        `sweep-driver-consider${reader ? "-reader" : ""}: ${leg} unused ${field} ${wrong}`,
        leg,
        "no-input-after-fault",
        (t) => {
          Object.assign(unusedConsider(t), { [field]: wrong });
        },
        verdict,
        reader
          ? new RegExp(`^missing driver/consider field ${field}$`)
          : /driver consider(ation| ready)/,
      );
    }
    if (leg === "live" || leg === "no-send")
      for (const [field, wrong] of driverRefFields)
        for (const value of [undefined, wrong])
          await control(
            `sweep-driver-consider: ${leg} unused ready ${field} ${value}`,
            leg,
            "no-input-after-fault",
            (t) => {
              Object.assign(required(unusedConsider(t).ready), {
                [field]: value,
              });
            },
            value === undefined ? "unknown" : "fail",
            /driver consider(ation| ready)/,
          );
  }
  async function preludeConsideration(t: Transcript, unreadable: boolean) {
    const first = required(t.receiver.find((r) => r.event === "ready"));
    const result = await judgeGatePicture(
      required(await t.readPicture(required(first.png))),
      new Map(),
      0,
    );
    assert.equal(result.pass, false, "prelude must fail initial gate");
    insertDriverBefore(t, required(t.driver[0]), {
      event: "consider",
      ordinal: 0,
      ready: {
        run: first.run,
        generation: required(first.generation),
        stream_id: required(first.stream_id),
        seq: required(first.seq),
      },
      step: 0,
      journal_offset: first.end_offset,
      ...(unreadable
        ? { verdict: "unknown", reason: "unreadable PNG" }
        : { verdict: "fail", png_sha256: result.hash }),
    });
  }
  for (const unreadable of [true, false])
    await control(
      `sweep-driver-consider-positive: unused prelude ${unreadable ? "temporarily unreadable" : "failed gate"}`,
      "fault-none",
      "no-input-after-fault",
      (t) => preludeConsideration(t, unreadable),
      "pass",
      /payloads checked/,
    );
  // Add a sample that no connection selected, before host disarm.
  function unselectedSample(t: Transcript): HostRecord {
    const end = t.host.findIndex((r) => r.event === "end");
    const source = required(t.host.filter((r) => r.event === "sample").at(-1));
    const state = required(t.host.filter((r) => r.event === "state").at(-1));
    const processFrame = Math.max(...t.host.map((r) => r.process_frame)) + 1;
    const sample: HostRecord = {
      ...source,
      version: state.version,
      camera: state.camera,
      front: state.front,
      rear: state.rear,
      hud: state.hud,
      front_mesh: state.front_mesh,
      rear_mesh: state.rear_mesh,
      process_frame: processFrame,
      frame: required(source.frame) + processFrame - source.process_frame,
    };
    t.host.splice(end, 0, sample);
    t.host.forEach((row, index) => {
      row.ordinal = index + 1;
    });
    return sample;
  }
  function droppedSample(t: Transcript): HostRecord {
    const sample = unselectedSample(t);
    for (let i = 0; i < 64; i++) unselectedSample(t);
    const latest = required(t.host.filter((r) => r.event === "sample").at(-1));
    const drop: HostRecord = {
      event: "sample_dropped",
      ordinal: 0,
      process_frame: latest.process_frame,
      physics_frame: latest.physics_frame,
      us: latest.us,
      session_id: sample.session_id,
      frame: sample.frame,
      version: sample.version,
    };
    t.host.splice(t.host.indexOf(latest) + 1, 0, drop);
    t.host.forEach((row, index) => {
      row.ordinal = index + 1;
    });
    return drop;
  }
  for (const leg of [
    "live",
    "direct",
    "pose",
    "fault-draw",
    "fault-submit",
    "late-ack-close",
    "late-ack-end",
    "invalid-camera",
    "invalid-geometry",
  ] as const) {
    for (const [field, value, verdict, reason] of [
      ["camera", undefined, "unknown", /incomplete actual node values/],
      ["front", undefined, "unknown", /incomplete actual node values/],
      ["rear", undefined, "unknown", /incomplete actual node values/],
      ["hud", undefined, "unknown", /incomplete actual node values/],
      [
        "camera",
        [
          [1, 0, 0],
          [0, 1, 0],
          [0, 0, 1],
          [10, 0, 0],
        ],
        "fail",
        /source sample world disagrees/,
      ],
      [
        "front",
        [
          [1, 0, 0],
          [0, 1, 0],
          [0, 0, 1],
          [10, 0, -2],
        ],
        "fail",
        /source sample world disagrees/,
      ],
      [
        "rear",
        [
          [1, 0, 0],
          [0, 1, 0],
          [0, 0, 1],
          [10, 0, -4],
        ],
        "fail",
        /source sample world disagrees/,
      ],
      ["hud", [255, 0, 255, 255], "fail", /source sample world disagrees/],
      ["frame", undefined, "unknown", /missing source sample/],
      ["frame", 100000, "fail", /source sample frame/],
      ["session_id", undefined, "unknown", /missing source sample/],
      ["session_id", "foreign", "fail", /source sample session/],
    ] as const)
      await control(
        `sweep-source-sample: ${leg} unselected ${field} ${JSON.stringify(value)}`,
        leg,
        "source-sample",
        (t) => {
          Object.assign(unselectedSample(t), { [field]: value });
        },
        verdict,
        reason,
      );
  }
  for (const leg of [
    "live",
    "direct",
    "no-send",
    "delay",
    "late-ack-close",
    "late-ack-end",
  ] as const) {
    for (const [field, value, verdict, reason] of [
      ["frame", undefined, "unknown", /missing source sample/],
      ["session_id", undefined, "unknown", /missing source sample/],
      ["version", undefined, "unknown", /missing source sample/],
      ["version", 999, "fail", /source sample drop version/],
      ["frame", 999999, "unknown", /missing source sample for drop/],
      ["session_id", "foreign", "fail", /source sample session/],
    ] as const)
      await control(
        `sweep-source-sample: ${leg} drop ${field} ${value}`,
        leg,
        "source-sample",
        (t) => {
          Object.assign(droppedSample(t), { [field]: value });
        },
        verdict,
        reason,
      );
    await control(
      `sweep-source-sample: ${leg} drop selected sample`,
      leg,
      "source-sample",
      (t) => {
        const row = droppedSample(t);
        const selected = required(t.host.find((r) => r.event === "selected"));
        Object.assign(row, {
          session_id: selected.session_id,
          frame: selected.frame,
          version: selected.version,
        });
      },
      "fail",
      /source sample drop names a selected sample/,
    );
  }
  for (const leg of [
    "live",
    "direct",
    "delay",
    "fault-draw",
    "fault-submit",
    "late-ack-close",
    "late-ack-end",
  ] as const) {
    for (const [version, verdict] of [
      [undefined, "unknown"],
      [999, "fail"],
      [1, "fail"],
    ] as const)
      await control(
        `sweep-host-sample-current: ${leg} sample version ${version}`,
        leg,
        "source-sample",
        (t) => {
          unselectedSample(t).version = version;
        },
        verdict,
        /missing source sample|source sample version disagrees/,
      );
  }
  for (const leg of [
    "fault-malformed",
    "fault-submit",
    "late-ack-close",
    "live",
    "direct",
  ] as const)
    await control(
      `sweep-host-sample-current: ${leg} sample follows selection`,
      leg,
      "source-sample",
      (t) => {
        const selected = required(
          t.host.filter((row) => row.event === "selected").at(-1),
        );
        const sample = required(
          t.host.find(
            (r) =>
              r.event === "sample" &&
              r.session_id === selected.session_id &&
              r.frame === selected.frame,
          ),
        );
        const i = t.host.indexOf(sample),
          j = t.host.indexOf(selected);
        t.host[i] = {
          ...selected,
          ordinal: sample.ordinal,
          process_frame: sample.process_frame,
          physics_frame: sample.physics_frame,
          us: sample.us,
        };
        t.host[j] = {
          ...sample,
          ordinal: selected.ordinal,
          process_frame: selected.process_frame,
          physics_frame: selected.physics_frame,
          us: selected.us,
        };
      },
      "fail",
      /source sample selection precedes sample/,
    );
  for (const leg of [
    "live",
    "direct",
    "pose",
    "fault-draw",
    "fault-submit",
    "late-ack-close",
    "late-ack-end",
    "invalid-camera",
    "invalid-geometry",
  ] as const)
    for (const event of ["state", "sample"] as const)
      for (const fields of [
        ["front_mesh"],
        ["rear_mesh"],
        ["front_mesh", "rear_mesh"],
      ] as const)
        await control(
          `sweep-geometry-pair: ${leg} ${event} missing ${fields.join("+")}`,
          leg,
          "world-binding",
          (t) => {
            const row = required(t.host.find((r) => r.event === event));
            for (const field of fields) delete row[field];
          },
          "unknown",
          /missing (state|sample) (front|rear) geometry/,
        );
  await control(
    "sweep-geometry-pair: complete journal without any geometry",
    "live",
    "world-binding",
    (t) => {
      for (const row of t.host) {
        delete row.front_mesh;
        delete row.rear_mesh;
      }
    },
    "unknown",
    /^missing state front geometry$/,
  );
  await control(
    "sole-rule: accepted viewport",
    "live",
    "world-binding",
    (t) => {
      required(t.receiver.find((r) => r.event === "accepted")).viewport = [
        WIDTH,
        HEIGHT - 1,
      ];
    },
    "fail",
    /^wrong accepted viewport 1$/,
  );
  for (const leg of [
    "live",
    "direct",
    "pose",
    "fault-draw",
    "fault-submit",
    "late-ack-close",
    "late-ack-end",
    "invalid-camera",
    "invalid-geometry",
  ] as const)
    for (const mutation of [
      "missing-frame",
      "wrong-frame",
      "before-state",
      "duplicate",
    ] as const)
      await control(
        `sweep-host-png: ${leg} ${mutation}`,
        leg,
        "host-png",
        (t) => {
          const png = required(t.host.find((r) => r.event === "png"));
          const state = required(
            t.host.find(
              (r) => r.event === "state" && r.version === png.version,
            ),
          );
          if (mutation === "missing-frame") delete png.frame;
          else if (mutation === "wrong-frame")
            png.frame = png.process_frame + 100000;
          else if (mutation === "duplicate") {
            t.host.splice(t.host.indexOf(png) + 1, 0, { ...png });
            t.host.forEach((r, i) => {
              r.ordinal = i + 1;
            });
          } else {
            const i = t.host.indexOf(state),
              j = t.host.indexOf(png);
            t.host[i] = {
              ...png,
              ordinal: state.ordinal,
              process_frame: state.process_frame,
              physics_frame: state.physics_frame,
              us: state.us,
            };
            t.host[j] = {
              ...state,
              ordinal: png.ordinal,
              process_frame: png.process_frame,
              physics_frame: png.physics_frame,
              us: png.us,
            };
          }
        },
        mutation === "missing-frame" ? "unknown" : "fail",
        /missing host PNG frame|host PNG frame disagrees|host PNG precedes state|host PNG version did not advance/,
      );
  for (const [label, value, verdict, reason] of [
    ["missing reason", undefined, "unknown", /missing live relay cut reason/],
    ["foreign reason", "other", "fail", /unexpected live relay cut reason/],
  ] as const)
    await control(
      `sweep-relay-cut: ${label}`,
      "live",
      "reconnect",
      (t) => {
        required(required(t.relay).find((r) => r.event === "cut")).reason =
          value;
      },
      verdict,
      reason,
    );
  for (const [label, move, verdict, reason] of [
    ["absent arm", false, "unknown", /missing live relay cut arm/],
    ["arm after triggering ACK", true, "fail", /cut arm does not precede/],
  ] as const)
    await control(
      `sweep-relay-cut: ${label}`,
      "live",
      "reconnect",
      (t) => {
        const rows = required(t.relay);
        const index = rows.findIndex((r) => r.event === "cut-armed");
        const [arm] = rows.splice(index, 1);
        if (move)
          rows.splice(
            rows.findIndex((r) => r.event === "cut"),
            0,
            arm,
          );
        rows.forEach((r, i) => {
          r.ordinal = i + 1;
        });
      },
      verdict,
      reason,
    );
  // Each connection has its own frame order, including rows outside a picture join.
  for (const [leg, conn, event] of [
    ["live", 0, "open"],
    ["direct", 1, "open"],
    ["live", 1, "hello"],
    ["fault-none", 0, "tick"],
    ["fault-draw", 0, "sent"],
    ["late-ack-close", 0, "ack"],
    ["late-ack-end", 0, "end"],
    ["unarmed-peer", 0, "error"],
    ["direct", 0, "close"],
    ["unarmed-peer", 0, "close"],
  ] as const)
    await control(
      `sweep-live-frame: ${leg} connection ${conn + 1} ${event}`,
      leg,
      "live-frame",
      (t) => {
        const rows = t.live[conn].records;
        if (event === "tick")
          rows.splice(1, 0, { frame: rows[0].frame, t_us: rows[0].t_us });
        const index = rows.findIndex((r) =>
          event === "sent"
            ? r.sent
            : event === "tick"
              ? !r.event && !r.sent
              : r.event === event,
        );
        assert(index >= 0);
        rows[index].frame =
          event === "close"
            ? rows[index - 1].frame - 1
            : rows[index].frame + 100000;
      },
      "fail",
      /capture frame decreased/,
    );
  for (const [leg, conn, event] of [
    ["pose", 0, "open"],
    ["live", 1, "open"],
    ["direct", 1, "hello"],
    ["fault-none", 0, "tick"],
    ["fault-submit", 0, "ack"],
    ["fault-draw", 0, "sent"],
    ["late-ack-close", 0, "end"],
    ["late-ack-end", 0, "ack"],
    ["unarmed-peer", 0, "error"],
    ["live", 0, "close"],
    ["unarmed-peer", 0, "close"],
  ] as const)
    await control(
      `sweep-live-frame-missing: ${leg} connection ${conn + 1} ${event}`,
      leg,
      "live-frame",
      (t) => {
        const rows = t.live[conn].records;
        if (event === "tick")
          rows.splice(1, 0, { frame: rows[0].frame, t_us: rows[0].t_us });
        const row = required(
          rows.find((r) =>
            event === "tick"
              ? !r.event && !r.sent
              : event === "sent"
                ? r.sent
                : r.event === event,
          ),
        );
        Object.assign(row, { frame: undefined });
      },
      "unknown",
      /missing capture frame/,
    );
  for (const [leg, conn] of [
    ["fault-none", 0],
    ["live", 1],
    ["direct", 1],
  ] as const)
    for (const [event, operation, verdict, reason] of [
      ["open", "duplicate", "fail", /duplicate capture open/],
      ["open", "swap", "fail", /capture open is not first/],
      ["hello", "duplicate", "fail", /duplicate capture hello/],
      ["hello", "remove", "unknown", /missing capture hello/],
      ["hello", "swap", "fail", /capture hello follows streaming evidence/],
    ] as const)
      await control(
        `sweep-live-open: ${leg} connection ${conn + 1} ${event} ${operation}`,
        leg,
        "live-open",
        (t) => {
          const rows = t.live[conn].records;
          const index = rows.findIndex((r) => r.event === event);
          assert(index >= 0);
          if (operation === "duplicate")
            rows.splice(index, 0, { ...rows[index] });
          else if (operation === "remove") rows.splice(index, 1);
          else {
            const [row] = rows.splice(index, 1);
            if (event === "hello") {
              const sent = rows.findIndex((r) => r.sent);
              row.frame = rows[sent].frame;
              rows.splice(sent + 1, 0, row);
            } else rows.splice(index + 1, 0, row);
          }
        },
        verdict,
        reason,
      );
  for (const [leg, event, field, value, verdict, reason] of [
    [
      "unarmed-peer",
      "open",
      "version",
      undefined,
      "unknown",
      /missing capture open identity/,
    ],
    [
      "unarmed-peer",
      "open",
      "version",
      23,
      "fail",
      /wrong capture protocol version/,
    ],
    [
      "unarmed-peer",
      "open",
      "connection",
      undefined,
      "unknown",
      /missing capture open identity/,
    ],
    [
      "unarmed-peer",
      "open",
      "connection",
      999,
      "fail",
      /capture open disagrees with journal connection/,
    ],
    [
      "unarmed-peer",
      "open",
      "stream_id",
      "foreign",
      "fail",
      /capture open disagrees with summary stream/,
    ],
    [
      "pose",
      "hello",
      "protocol",
      undefined,
      "unknown",
      /missing capture hello protocol/,
    ],
    [
      "pose",
      "hello",
      "protocol",
      "render-stream/23",
      "fail",
      /wrong capture hello protocol/,
    ],
  ] as const)
    await control(
      `sweep-live-open: ${leg} ${event} ${field} ${value}`,
      leg,
      "live-open",
      (t) => {
        Object.assign(
          required(t.live[0].records.find((r) => r.event === event)),
          { [field]: value },
        );
      },
      verdict,
      reason,
    );
  await control(
    "sweep-live-open: overlapping connection closes before hello",
    "fault-none",
    "live-open",
    (t) => {
      const frame = t.live[0].records[1].frame;
      t.live.push({
        acks_ignored: 0,
        records: [
          {
            event: "open",
            frame,
            t_us: 1,
            connection: 2,
            stream_id: "unused-stream",
            version: 24,
          },
          { frame, t_us: 2, state: "await-hello", sent: null },
          {
            event: "close",
            frame,
            t_us: 3,
            code: 1006,
            closed_by: "receiver",
            reason: "peer closed",
          },
        ],
      });
    },
    "pass",
    /capture connection identity and hello order/,
  );
  for (const [leg, conn] of [
    ["pose", 0],
    ["fault-malformed", 0],
    ["fault-submit", 0],
    ["fault-draw", 0],
    ["late-ack-close", 0],
    ["late-ack-end", 0],
    ["delay", 0],
    ["live", 1],
    ["direct", 1],
  ] as const)
    for (const [operation, verdict, reason] of [
      [
        "remove delivery",
        "unknown",
        /missing capture send delivery\/sample frame/,
      ],
      ["change delivery", "fail", /capture send delivery frame disagrees/],
    ] as const)
      await control(
        `sweep-live-delivery: ${leg} connection ${conn + 1} ${operation}`,
        leg,
        "live-delivery",
        (t) => {
          const row = required(
            t.live[conn].records.filter((r) => r.sent).at(-1),
          );
          required(row.sent ?? undefined).delivery_frame =
            operation === "remove delivery" ? undefined : row.frame + 1;
        },
        verdict,
        reason,
      );
  await control(
    "sweep-live-delivery: send row frame differs within monotonic order",
    "pose",
    "live-delivery",
    (t) => {
      const rows = t.live[0].records;
      const index = rows.findIndex((r) => r.sent);
      rows[index].frame = rows[index - 1].frame;
    },
    "fail",
    /capture send delivery frame disagrees/,
  );
  // Cut may close before the next formed send receives an ACK or is selected.
  for (const [label, sampleOffset, verdict, reason] of [
    [
      "missing sample",
      undefined,
      "unknown",
      /missing capture send delivery\/sample frame/,
    ],
    ["future sample", 1, "fail", /capture send precedes sample/],
    ["unacknowledged send", -1, "pass", /capture send and sample frames agree/],
  ] as const)
    await control(
      `sweep-live-delivery: cut ${label}`,
      "fault-disconnect",
      "live-delivery",
      (t) => {
        const rows = t.live[0].records;
        const close = required(rows.pop());
        const frame = close.frame + 1;
        const sample = required(
          t.host.filter((r) => r.event === "sample").at(-1),
        );
        if (sampleOffset === -1) {
          const prior = required(t.host.find((r) => r.event === "selected"));
          const end = t.host.findIndex((r) => r.event === "end");
          t.host.splice(end, 0, {
            ...prior,
            seq: 2,
            frame: sample.frame,
            version: sample.version,
            process_frame: sample.process_frame,
          });
          t.host.forEach((r, i) => {
            r.ordinal = i + 1;
          });
        }
        rows.push({
          frame,
          t_us: close.t_us,
          state: "streaming",
          sent: {
            seq: 2,
            encoding: "patch",
            bytes: 100,
            sample_frame:
              sampleOffset === -1
                ? sample.frame
                : sampleOffset === undefined
                  ? undefined
                  : frame + sampleOffset,
            delivery_frame: frame,
          },
        });
        rows.push({ ...close, frame });
      },
      verdict,
      reason,
    );
  for (const [leg, conn] of [
    ["fault-none", 0],
    ["fault-disconnect", 0],
    ["late-ack-close", 0],
    ["late-ack-end", 0],
    ["live", 1],
    ["direct", 1],
  ] as const)
    for (const [label, verdict, reason] of [
      ["missing", "unknown", /missing capture close/],
      ["duplicate", "fail", /duplicate capture close/],
      ["missing code", "unknown", /missing capture close fields/],
      ["missing reason", "unknown", /missing capture close fields/],
      ["missing closer", "unknown", /missing capture close fields/],
      ["foreign closer", "fail", /invalid capture close fields/],
      [
        "code disagrees with summary",
        "fail",
        /capture close code disagrees with summary/,
      ],
    ] as const)
      await control(
        `sweep-live-close: ${leg} connection ${conn + 1} ${label}`,
        leg,
        "live-close",
        (t) => {
          const rows = t.live[conn].records;
          const index = rows.findIndex((r) => r.event === "close");
          const close = rows[index];
          if (label === "missing") rows.splice(index, 1);
          else if (label === "duplicate") rows.splice(index, 0, { ...close });
          else if (label === "missing code") delete close.code;
          else if (label === "missing reason") delete close.reason;
          else if (label === "missing closer") delete close.closed_by;
          else if (label === "foreign closer") close.closed_by = "foreign";
          else close.code = 1001;
        },
        verdict,
        reason,
      );
  for (const leg of ["late-ack-close", "late-ack-end", "unarmed-peer"] as const)
    await control(
      `sweep-live-close: ${leg} changed reason`,
      leg,
      "live-close",
      (t) => {
        required(t.live[0].records.find((r) => r.event === "close")).reason =
          "foreign";
      },
      "fail",
      /capture close reason disagrees with summary/,
    );
  await control(
    "sweep-live-close: unarmed duplicate protocol error",
    "unarmed-peer",
    "live-close",
    (t) => {
      const rows = t.live[0].records;
      const index = rows.findIndex((r) => r.event === "error");
      rows.splice(index, 0, { ...rows[index] });
    },
    "fail",
    /duplicate unarmed capture protocol error/,
  );
  await control(
    "sweep-live-close: close before send",
    "fault-draw",
    "live-close",
    (t) => {
      const rows = t.live[0].records;
      const close = required(rows.pop());
      const index = rows.indexOf(required(rows.filter((r) => r.sent).at(-1)));
      rows.splice(index, 0, { ...close, frame: rows[index].frame });
    },
    "fail",
    /capture send follows close/,
  );
  for (const [label, closedBy, verdict, reason] of [
    [
      "receiver before ACK",
      "receiver",
      "fail",
      /capture row follows receiver close/,
    ],
    [
      "host before credited ACK",
      "host",
      "fail",
      /capture ACK after close was not ignored/,
    ],
  ] as const)
    await control(
      `sweep-live-close: ${label}`,
      "fault-disconnect",
      "live-close",
      (t) => {
        const connection = t.live[0];
        const close = required(connection.records.pop());
        const index = connection.records.indexOf(
          required(connection.records.filter((r) => r.event === "ack").at(-1)),
        );
        close.closed_by = closedBy;
        required(connection.summaryClose).closedBy = closedBy;
        connection.records.splice(index, 0, {
          ...close,
          frame: connection.records[index].frame,
        });
      },
      verdict,
      reason,
    );
  for (const leg of ["late-ack-close", "late-ack-end"] as const)
    await control(
      `sweep-live-close: ${leg} queued ACK after host close`,
      leg,
      "live-close",
      (t) => {
        const connection = t.live[0];
        const close = required(connection.records.pop());
        const index = connection.records.indexOf(
          required(connection.records.filter((r) => r.event === "ack").at(-1)),
        );
        close.closed_by = "host";
        required(connection.summaryClose).closedBy = "host";
        connection.records.splice(index, 0, {
          ...close,
          frame: connection.records[index].frame,
        });
      },
      "pass",
      /capture connections have one ordered close/,
    );
  await control(
    "sweep-live-close-extra: closer disagrees with summary",
    "fault-none",
    "live-close",
    (t) => {
      required(t.live[0].records.find((r) => r.event === "close")).closed_by =
        "host";
    },
    "fail",
    /capture closer disagrees with summary/,
  );
  for (const [field, verdict, reason] of [
    ["credited", "unknown", /missing capture ACK after close fields/],
    ["ignored", "unknown", /missing capture ACK after close fields/],
    ["complete", "pass", /capture connections have one ordered close/],
  ] as const)
    await control(
      `sweep-live-close-extra: queued received ACK ${field}`,
      "fault-draw",
      "live-close",
      (t) => {
        const connection = t.live[0];
        const close = required(connection.records.at(-1));
        close.closed_by = "host";
        required(connection.summaryClose).closedBy = "host";
        // Both stages were queued before shutdown, and dispatch saw the close.
        const queued = connection.records.filter(
          (r) => r.event === "ack" && r.seq === 2,
        );
        connection.records = connection.records.filter(
          (r) => !queued.includes(r),
        );
        for (const [i, ack] of queued.entries())
          connection.records.push({
            ...ack,
            frame: close.frame,
            t_us: close.t_us + i + 1,
            ignored: "closing",
            ...(field === "complete" || i !== 0 ? {} : { [field]: undefined }),
          });
        connection.acks_ignored = queued.length;
      },
      verdict,
      reason,
    );
  // Each observed journal has its own contiguous ordinal sequence.
  for (const [label, getRows] of [
    ["host", (t: Transcript) => t.host],
    ["receiver", (t: Transcript) => t.receiver],
    ["second receiver", (t: Transcript) => required(t.receiver2)],
    ["driver", (t: Transcript) => t.driver],
    ["second observer", (t: Transcript) => required(t.driver2)],
    ["relay", (t: Transcript) => required(t.relay)],
  ] as const) {
    const leg = label.startsWith("second")
      ? "direct"
      : label === "relay"
        ? "fault-malformed"
        : "live";
    const rowsFor = (t: Transcript) => {
      const rows = getRows(t);
      if (label === "relay") {
        const relay = required(t.relay);
        relay.push({
          event: "frame",
          ordinal: relay.length + 1,
          t_us: required(relay.at(-1)).t_us + 1,
          direction: "host-to-receiver",
          side: "received",
          opcode: 8,
          length: 0,
          sha256: "tail",
        });
      }
      return rows;
    };
    await control(
      `sweep-ordinal: ${label} leading gap`,
      leg,
      "journal-ordinals",
      (t) => {
        for (const row of rowsFor(t)) row.ordinal++;
      },
      "unknown",
      /ordinal gap/,
    );
    await control(
      `sweep-ordinal: ${label} missing ordinal`,
      leg,
      "journal-ordinals",
      (t) => {
        Object.assign(rowsFor(t).at(-1)!, { ordinal: undefined });
      },
      "unknown",
      /missing .* ordinal/,
    );
    await control(
      `sweep-ordinal: ${label} repeated ordinal`,
      leg,
      "journal-ordinals",
      (t) => {
        const rows = rowsFor(t);
        const row = required(rows.at(-1));
        row.ordinal--;
      },
      "fail",
      /ordinal (out of order|duplicate|invalid)/,
    );
  }
  await control(
    "sweep-ordinal: host interior gap",
    "live",
    "journal-ordinals",
    (t) => {
      for (const r of t.host.slice(3)) r.ordinal++;
    },
    "unknown",
    /ordinal gap/,
  );
  for (const leg of ["pose", "direct"] as const) {
    await control(
      `sweep-topology: ${leg} has relay`,
      leg,
      "journal-topology",
      (t) => {
        t.relay = copy(required(baseline.get("live"))).relay;
      },
      "fail",
      /unexpected relay journal/,
    );
  }
  for (const name of ["receiver2", "driver2"] as const) {
    await control(
      `sweep-topology: extra ${name}`,
      "pose",
      "journal-topology",
      (t) => {
        Object.assign(t, {
          [name]:
            name === "receiver2"
              ? required(
                  copy(required(baseline.get("direct"))).receiver2,
                ).slice(0, 1)
              : copy(required(baseline.get("direct"))).driver2,
        });
      },
      "fail",
      /unexpected second/,
    );
  }
  for (const leg of ["live", "pose", "unarmed-peer"] as const) {
    await control(
      `sweep-host-lifecycle: ${leg} missing disarm reason`,
      leg,
      "host-lifecycle",
      (t) => {
        delete required(t.host.find((r) => r.event === "end")).reason;
      },
      "unknown",
      /missing host end reason/,
    );
    await control(
      `sweep-host-lifecycle: ${leg} wrong disarm reason`,
      leg,
      "host-lifecycle",
      (t) => {
        required(t.host.find((r) => r.event === "end")).reason = "error";
      },
      "fail",
      /host end reason/,
    );
  }
  await control(
    "sweep-host-lifecycle: arm moved after state",
    "live",
    "host-lifecycle",
    (t) => {
      const [armed] = t.host.splice(1, 1);
      t.host.splice(2, 0, armed);
      t.host.forEach((r, i) => {
        r.ordinal = i + 1;
      });
    },
    "fail",
    /state.*before host arm/,
  );
  await control(
    "sweep-host-lifecycle-correction: track closed after end",
    "live",
    "host-lifecycle",
    (t) => {
      t.host.push({
        ...required(t.host.at(-1)),
        event: "track_closed",
        source: 1,
        reason: "closed",
        ordinal: t.host.length + 1,
      });
    },
    "pass",
    /completed disarm/,
  );
  await control(
    "sweep-host-lifecycle-correction: state after end",
    "live",
    "host-lifecycle",
    (t) => {
      const index = t.host.map((r) => r.event).lastIndexOf("state");
      const [state] = t.host.splice(index, 1);
      t.host.push(state);
      t.host.forEach((r, i) => {
        r.ordinal = i + 1;
      });
    },
    "fail",
    /state recorded after host end/,
  );
  await control(
    "sweep-host-lifecycle: start moved after arm",
    "live",
    "host-lifecycle",
    (t) => {
      [t.host[0], t.host[1]] = [t.host[1], t.host[0]];
      t.host.forEach((r, i) => {
        r.ordinal = i + 1;
      });
    },
    "fail",
    /host start is not first/,
  );
  for (const event of ["start", "armed", "end"]) {
    await control(
      `sweep-host-lifecycle: duplicate ${event}`,
      "live",
      "host-lifecycle",
      (t) => {
        const index = t.host.findIndex((r) => r.event === event);
        t.host.splice(index, 0, { ...t.host[index] });
        t.host.forEach((r, i) => {
          r.ordinal = i + 1;
        });
      },
      "fail",
      /duplicate host/,
    );
  }
  for (const leg of ["late-ack-close", "late-ack-end"] as const) {
    // Mutate a complete, previously unexamined pair in each direction.
    for (const direction of ["host-to-receiver", "receiver-to-host"] as const) {
      for (const [field, value, verdict, reason] of [
        ["sha256", "foreign-digest", "fail", /unexpected relay frame change/],
        ["length", undefined, "unknown", /missing .*relay frame/],
        ["opcode", 9, "fail", /unexpected relay frame change/],
      ] as const) {
        // The end and the late ACK already have their own proof. Add an ordinary
        // ping pair before the measured prefix, then corrupt its forwarded row.
        await control(
          `sweep-relay-pair: ${leg} ${direction} ${field}`,
          leg,
          "relay-pair",
          (t) => {
            const rows = required(t.relay);
            const common = {
              event: "frame",
              ordinal: 1,
              direction,
              opcode: 9,
              length: 1,
              sha256: "ping",
              t_us: rows[0].t_us - 2,
            };
            rows.unshift(
              { ...common, side: "received" },
              {
                ...common,
                side: "forwarded",
                t_us: common.t_us + 1,
                [field]: field === "opcode" ? 10 : value,
              },
            );
            rows.forEach((r, i) => {
              r.ordinal = i + 1;
            });
          },
          verdict,
          reason,
        );
      }
    }
  }
  for (const [field, value, verdict] of [
    ["seq", 2, "fail"],
    ["stream_id", "other-stream", "fail"],
    ["stage", "applied", "fail"],
    ["seq", undefined, "unknown"],
    ["stream_id", undefined, "unknown"],
    ["stage", undefined, "unknown"],
  ] as const)
    await control(
      `sweep-relay-pair: mismatched ACK ${field}=${value}`,
      "fault-none",
      "relay-pair",
      (t) => {
        const common = {
          event: "frame",
          ordinal: 1,
          t_us: 1,
          direction: "receiver-to-host" as const,
          opcode: 1,
          length: 4,
          sha256: "ack",
          seq: 1,
          stage: "submitted" as const,
          stream_id: "stream-1",
        };
        t.relay = [
          { ...common, side: "received" },
          { ...common, ordinal: 2, t_us: 2, side: "forwarded", [field]: value },
        ];
      },
      verdict,
      verdict === "unknown"
        ? /missing .*relay frame/
        : /unexpected relay frame change/,
    );
  for (const leg of ["fault-none", "no-send", "unarmed-peer"] as const)
    await control(
      `sweep-relay-optional: ${leg} absent journal`,
      leg,
      "relay-pair",
      (t) => {
        delete t.relay;
      },
      "unknown",
      /missing relay journal/,
    );
  await control(
    "sweep-relay-optional: interior received frame without forward",
    "late-ack-end",
    "relay-pair",
    (t) => {
      const rows = required(t.relay);
      rows.unshift({
        event: "frame",
        ordinal: 1,
        direction: "host-to-receiver",
        side: "received",
        opcode: 9,
        length: 1,
        sha256: "ping",
        t_us: rows[0].t_us - 1,
      });
      rows.forEach((r, i) => {
        r.ordinal = i + 1;
      });
    },
    "unknown",
    /missing forwarded relay frame/,
  );
  await control(
    "sweep-relay-leg: foreign relay ACK stream",
    "fault-none",
    "relay-leg",
    (t) => {
      t.relay = [
        {
          event: "frame",
          ordinal: 1,
          t_us: 1,
          direction: "receiver-to-host",
          side: "received",
          opcode: 1,
          length: 4,
          sha256: "ack",
          seq: 1,
          stage: "submitted",
          stream_id: "foreign",
        },
        {
          event: "frame",
          ordinal: 2,
          t_us: 2,
          direction: "receiver-to-host",
          side: "forwarded",
          opcode: 1,
          length: 4,
          sha256: "ack",
          seq: 1,
          stage: "submitted",
          stream_id: "foreign",
        },
      ];
    },
    "fail",
    /relay ACK names unknown stream/,
  );
  const forwardedTransactions = (t: Transcript) =>
    required(t.relay).filter(
      (r) =>
        r.side === "forwarded" &&
        r.direction === "host-to-receiver" &&
        r.record === "transaction",
    );
  const renumberRelay = (t: Transcript) =>
    required(t.relay).forEach((r, i) => {
      r.ordinal = i + 1;
    });
  for (const leg of ["late-ack-close", "late-ack-end"] as const)
    await control(
      `relay-transactions: ${leg} accepted picture without its pair`,
      leg,
      "relay-leg",
      (t) => {
        t.relay = required(t.relay).filter(
          (r) => !(r.record === "transaction" && r.seq === 2),
        );
        renumberRelay(t);
      },
      "unknown",
      /missing forwarded relay transaction .*:2$/,
    );
  await control(
    "relay-transactions: fault-submit swapped pairs",
    "fault-submit",
    "relay-leg",
    (t) => {
      const rows = required(t.relay);
      const slots = rows.flatMap((r, i) =>
        r.record === "transaction" ? [i] : [],
      );
      assert.equal(slots.length, 4);
      const old = slots.map((i) => rows[i]);
      [old[2], old[3], old[0], old[1]].forEach((r, k) => {
        const { ordinal, t_us } = rows[slots[k]];
        rows[slots[k]] = { ...r, ordinal, t_us };
      });
    },
    "fail",
    /relay transaction order differs from the host's sends .*:1$/,
  );
  await control(
    "relay-transactions: fault-submit length unlike the host send",
    "fault-submit",
    "relay-leg",
    (t) => {
      for (const r of required(t.relay))
        if (r.record === "transaction" && r.seq === 2) r.length = 99;
    },
    "fail",
    /relayed transaction length differs from the host send .*:2$/,
  );
  await control(
    "relay-transactions: fault-submit transaction the host never sent",
    "fault-submit",
    "relay-leg",
    (t) => {
      required(forwardedTransactions(t).at(-1)).seq = 9;
    },
    "fail",
    /relay forwarded a transaction the host never sent .*:9$/,
  );
  await control(
    "relay-transactions: live without its cut marker",
    "live",
    "relay-leg",
    (t) => {
      t.relay = required(t.relay).filter((r) => r.event !== "cut");
      renumberRelay(t);
    },
    "unknown",
    /missing relay cut marker/,
  );
  // A submitted ACK the relay read off the receiver, for a picture the receiver
  // has no submitted or unresolved outcome for.
  const relayedAck = (seq: number) => (t: Transcript) => {
    const rows = required(t.relay);
    const close = rows.findIndex((r) => r.event === "frame" && r.opcode === 8);
    const at = close < 0 ? rows.length : close;
    const before = rows[at - 1]?.t_us ?? 0;
    const stream = required(
      t.live[0].records.find((r) => r.event === "open")?.stream_id,
    );
    rows.splice(
      at,
      0,
      ...(["received", "forwarded"] as const).map((side, i) => ({
        event: "frame",
        ordinal: 0,
        t_us: before + i + 1,
        direction: "receiver-to-host" as const,
        side,
        opcode: 1,
        length: 100,
        sha256: "relayed-ack",
        stream_id: stream,
        seq,
        stage: "submitted" as const,
      })),
    );
    rows.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  };
  for (const leg of [
    "fault-submit",
    "fault-draw",
    "fault-malformed",
  ] as const) {
    await control(
      `relay-ack-outcome: ${leg} ACK for the failed picture`,
      leg,
      "relay-leg",
      relayedAck(2),
      "fail",
      /relay received a submitted ACK for failed picture .*:2$/,
    );
    await control(
      `relay-ack-outcome: ${leg} ACK for an unreported picture`,
      leg,
      "relay-leg",
      relayedAck(9),
      "unknown",
      /missing receiver outcome for relayed submitted ACK .*:9$/,
    );
  }
  for (const kind of ["drop", "malformed"] as const)
    await control(
      `sweep-relay-leg: fault-none with ${kind} marker`,
      "fault-none",
      "relay-leg",
      (t) => {
        t.relay = [{ event: "fault", ordinal: 1, t_us: 1, kind }];
      },
      "fail",
      /unexpected relay fault marker/,
    );
  await control(
    "sweep-relay-leg: armed journal replaced with unarmed",
    "fault-draw",
    "relay-leg",
    (t) => {
      t.relay = [
        {
          event: "frame",
          ordinal: 1,
          t_us: 1,
          direction: "host-to-receiver",
          side: "received",
          opcode: 8,
          length: 2,
          sha256: "close",
          close_code: 1002,
        },
        {
          event: "frame",
          ordinal: 2,
          t_us: 2,
          direction: "host-to-receiver",
          side: "forwarded",
          opcode: 8,
          length: 2,
          sha256: "close",
          close_code: 1002,
        },
      ];
    },
    "unknown",
    /missing relay transaction/,
  );
  await control(
    "sweep-relay-leg: unarmed journal has transaction",
    "unarmed-peer",
    "relay-leg",
    (t) => {
      t.relay = [
        {
          event: "frame",
          ordinal: 1,
          t_us: 1,
          direction: "host-to-receiver",
          side: "received",
          opcode: 2,
          length: 100,
          sha256: "txn",
          record: "transaction",
          seq: 1,
        },
        {
          event: "frame",
          ordinal: 2,
          t_us: 2,
          direction: "host-to-receiver",
          side: "forwarded",
          opcode: 2,
          length: 100,
          sha256: "txn",
          record: "transaction",
          seq: 1,
        },
      ];
    },
    "fail",
    /unexpected relay transaction/,
  );
  for (const leg of ["invalid-camera", "invalid-geometry"] as const) {
    const other =
      leg === "invalid-camera" ? "invalid-geometry" : "invalid-camera";
    await control(
      `item-8: ${other} relabeled as ${leg}`,
      leg,
      "refusal",
      (t) => {
        Object.assign(t, copy(required(baseline.get(other))));
        required(t.host.find((r) => r.cause?.startsWith("invalidate-"))).cause =
          leg === "invalid-camera"
            ? "invalidate-camera"
            : "invalidate-geometry";
      },
      "fail",
      /invalidat.*camera/,
    );
    for (const cause of ["restore", "register"] as const) {
      await control(
        `item-8: ${leg} ${cause} missing camera`,
        leg,
        "refusal",
        (t) => {
          required(t.host.find((r) => r.cause === cause)).camera = null;
        },
        "fail",
        new RegExp(`${cause}.*camera`),
      );
      await control(
        `item-8: ${leg} ${cause} invalid geometry`,
        leg,
        "refusal",
        (t) => {
          Object.assign(required(t.host.find((r) => r.cause === cause)), {
            front_mesh: quadEvidence(0.5, true),
          });
        },
        "fail",
        new RegExp(`${cause}.*front geometry`),
      );
    }
    await control(
      `item-8: ${leg} wrong adapter reason`,
      leg,
      "refusal",
      (t) => {
        required(
          t.host.find((r) => r.cause?.startsWith("invalidate-")),
        ).reason = "wrong";
      },
      "fail",
      /wrong invalidation refusal reason/,
    );
    await control(
      `item-8: ${leg} wrong refusal attempt reason`,
      leg,
      "refusal",
      (t) => {
        Object.assign(
          required(t.host.filter((r) => r.event === "refused").at(-1)),
          { adapter_reason: "wrong" },
        );
      },
      "fail",
      /wrong adapter refusal reason/,
    );
    await control(
      `item-8: ${leg} damaged other object during refusal`,
      leg,
      "refusal",
      (t) => {
        const attempt = required(
          t.host.filter((r) => r.event === "refused")[1],
        );
        if (leg === "invalid-camera")
          Object.assign(attempt, { front_mesh: quadEvidence(0.5, true) });
        else attempt.camera = null;
      },
      "fail",
      /refused.*(front geometry|camera)/,
    );
    await control(
      `item-8: ${leg} missing geometry field`,
      leg,
      "refusal",
      (t) => {
        Reflect.deleteProperty(
          required(t.host.find((r) => r.cause === "restore")),
          "front_mesh",
        );
      },
      "unknown",
      /missing .*geometry/,
    );
    await control(
      `item-8: ${leg} wrong invalidate geometry`,
      leg,
      "refusal",
      (t) => {
        Object.assign(
          required(t.host.find((r) => r.cause?.startsWith("invalidate-"))),
          { front_mesh: quadEvidence(0.5, leg === "invalid-camera") },
        );
      },
      "fail",
      /invalidate.*front geometry/,
    );
  }
  // While the view is refused the host samples, queues, sends and accepts
  // nothing, and its own HUD shows the refusal.
  const registration = (t: Transcript) =>
    required(t.host.find((r) => r.cause === "register"));
  const beforeRegistration = (t: Transcript, row: HostRecord) => {
    t.host.splice(t.host.indexOf(registration(t)), 0, row);
    t.host.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  };
  const refusalControls: [string, (t: Transcript) => void, RegExp][] = [
    [
      "sample during refusal",
      (t) =>
        beforeRegistration(t, {
          ...required(t.host.find((r) => r.event === "sample")),
        }),
      /^capture sampled an invalid or merely restored view$/,
    ],
    [
      "live send during refusal",
      (t) => {
        const frame = required(t.host.find((r) => r.event === "refused")).frame;
        t.live[0].records.push({
          frame: required(frame),
          t_us: 0,
          state: "streaming",
          sent: {
            seq: 99,
            encoding: "patch",
            bytes: 100,
            sample_frame: frame,
            delivery_frame: frame,
          },
        });
      },
      /^live send occurred during completed refused attempts$/,
    ],
    [
      "selection during refusal",
      (t) => {
        const from = t.host.indexOf(registration(t));
        const at = t.host.findIndex(
          (r, i) => i > from && r.event === "selected",
        );
        assert(at > from);
        beforeRegistration(t, t.host.splice(at, 1)[0]);
      },
      /^selection enqueued during refusal or before fresh registration$/,
    ],
    [
      "input during refusal",
      (t) =>
        beforeRegistration(t, {
          ...required(t.host.find((r) => r.event === "ingress")),
        }),
      /^host received input during refusal$/,
    ],
    [
      "refused host picture without magenta",
      (t) => {
        const invalid = required(
          t.host.find((r) => r.cause?.startsWith("invalidate-")),
        );
        required(
          t.host.find(
            (r) => r.event === "png" && r.version === invalid.version,
          ),
        ).path = required(t.host.find((r) => r.event === "png")).path;
      },
      /^host invalid view did not change HUD to magenta$/,
    ],
  ];
  for (const [label, change, reason] of refusalControls)
    await control(
      `sole-rule: ${label}`,
      "invalid-camera",
      "refusal",
      change,
      "fail",
      reason,
    );
  // A fresh registration recovers the view, so no later attempt may still refuse it.
  for (const leg of ["invalid-camera", "invalid-geometry"] as const) {
    const addLate = (t: Transcript, reason: string | undefined) => {
      const registered = required(t.host.find((r) => r.cause === "register"));
      const sample = required(
        t.host.filter((r) => r.event === "sample").at(-1),
      );
      const row = {
        ...registered,
        event: "refused",
        session_id: required(sample.session_id),
        frame: required(sample.frame) + 1,
        reason,
        adapter_reason: required(t.host.find((r) => r.event === "refused"))
          .adapter_reason,
      };
      delete row.cause;
      delete row.version;
      t.host.splice(
        t.host.findIndex((r) => r.event === "end"),
        0,
        row,
      );
      t.host.forEach((r, i) => {
        r.ordinal = i + 1;
      });
    };
    for (const [what, reason] of [
      ["invalid-view", "rigid3d-invalid-view"],
      ["reasonless", undefined],
    ] as const)
      await control(
        `late-refusal: ${leg} added ${what}`,
        leg,
        "recovery",
        (t) => addLate(t, reason),
        "fail",
        /view still refused after fresh registration/,
      );
    await control(
      `late-refusal: ${leg} swapped with the registration`,
      leg,
      "recovery",
      (t) => {
        const at = t.host.findIndex((r) => r.cause === "register");
        const registered = required(t.host[at]);
        const attempt = required(t.host[at - 1]);
        assert.equal(attempt.event, "refused");
        [attempt.ordinal, registered.ordinal] = [
          registered.ordinal,
          attempt.ordinal,
        ];
        t.host.splice(at - 1, 2, registered, attempt);
      },
      "fail",
      /view still refused after fresh registration/,
    );
    await control(
      `late-refusal: ${leg} later capture failure is not about the registration`,
      leg,
      "recovery",
      (t) => addLate(t, "capture-failure"),
      "pass",
      /resumed press used sample frame/,
    );
    await control(
      `late-refusal: ${leg} capture failure inside the refusal window`,
      leg,
      "refusal",
      (t) => {
        required(t.host.find((r) => r.event === "refused")).reason =
          "capture-failure";
      },
      "fail",
      /wrong refusal reason/,
    );
  }
  for (const leg of legs.filter((l) => l !== "unarmed-peer")) {
    for (const event of ["state", "sample"] as const) {
      await control(
        `item-8: ${leg} invalid front geometry in ${event}`,
        leg,
        "world-binding",
        (t) => {
          Object.assign(required(t.host.find((r) => r.event === event)), {
            front_mesh: quadEvidence(0.5, true),
          });
        },
        "fail",
        /front geometry/,
      );
      await control(
        `item-8: ${leg} invalid rear geometry in ${event}`,
        leg,
        "world-binding",
        (t) => {
          Object.assign(required(t.host.find((r) => r.event === event)), {
            rear_mesh: quadEvidence(2, true),
          });
        },
        "fail",
        /rear geometry/,
      );
    }
  }
  // Submission evidence matters even when a picture never became ready.
  const submitted = (r: ReceiverRecord) =>
    r.event === "ack_sent" && r.stage === "submitted";
  const outcome = (r: ReceiverRecord) =>
    submitted(r) || r.event === "submit_unresolved";
  for (const leg of legs.filter((l) => l !== "unarmed-peer")) {
    for (const second of leg === "direct" ? [false, true] : [false]) {
      await control(
        `item-5: ${leg}${second ? " second receiver" : ""} duplicate draw`,
        leg,
        "sample-join",
        (t) => {
          const rows = second ? required(t.receiver2) : t.receiver;
          const draw = required(rows.find((r) => r.event === "draw"));
          rows.splice(rows.indexOf(draw) + 1, 0, {
            ...draw,
            ordinal: draw.ordinal + 0.5,
          });
        },
        "fail",
        /duplicate draw for submitted picture/,
      );
    }
  }
  await control(
    "item-5: live submitted reconnect picture without draw or ready",
    "live",
    "sample-join",
    // The reconnected stream's picture, which no gesture depends on.
    (t) => {
      t.receiver = t.receiver.filter(
        (r) =>
          !(
            r.generation === 2 &&
            r.seq === 1 &&
            (r.event === "draw" || r.event === "ready")
          ),
      );
    },
    "unknown",
    /missing draw for submitted picture/,
  );
  await control(
    "item-5-extra: no-send submitted picture without draw or ready",
    "no-send",
    "sample-join",
    (t) => {
      t.receiver = t.receiver.filter(
        (r) => !(r.seq === 3 && ["draw", "ready"].includes(r.event)),
      );
    },
    "unknown",
    /missing draw for submitted picture/,
  );
  for (const variant of ["duplicate outcome", "abort", "wrong sample"] as const)
    await control(
      `item-5-extra: direct second receiver ${variant}`,
      "direct",
      "sample-join",
      (t) => {
        const rows = required(t.receiver2);
        const row = required(rows.find(submitted));
        if (variant === "wrong sample") row.frame = 999;
        else
          rows.splice(rows.indexOf(row) + 1, 0, {
            ...row,
            ordinal: row.ordinal + 0.5,
            event: variant === "abort" ? "submit_aborted" : row.event,
          });
        // An absent host receipt must not exempt the receiver's own outcome.
        t.live[1].records = t.live[1].records.filter(
          (r) => !(r.event === "ack" && r.stage === "submitted"),
        );
      },
      "fail",
      variant === "duplicate outcome"
        ? /duplicate receiver submitted outcome/
        : variant === "abort"
          ? /submit aborted contradicts/
          : /submit observation disagrees with accepted sample/,
    );
  for (const leg of ["late-ack-end", "late-ack-close"] as const) {
    const pending = (t: Transcript) =>
      required(t.receiver.find((r) => r.event === "submit_waiting"));
    const pendingOutcome = (t: Transcript) =>
      required(t.receiver.find((r) => r.seq === 2 && outcome(r)));
    const swap = (
      t: Transcript,
      first: ReceiverRecord,
      second: ReceiverRecord,
    ) => {
      const a = t.receiver.indexOf(first);
      const b = t.receiver.indexOf(second);
      t.receiver[a] = {
        ...second,
        ordinal: first.ordinal,
        observer_us: first.observer_us,
        end_offset: first.end_offset,
      };
      t.receiver[b] = {
        ...first,
        ordinal: second.ordinal,
        observer_us: second.observer_us,
        end_offset: second.end_offset,
      };
    };
    const removeHostAck = (t: Transcript) => {
      t.live[0].records = t.live[0].records.filter(
        (r) => !(r.event === "ack" && r.seq === 2 && r.stage === "submitted"),
      );
    };
    await control(
      `item-5: ${leg} missing pending draw`,
      leg,
      "sample-join",
      (t) => {
        t.receiver = t.receiver.filter(
          (r) => !(r.seq === 2 && r.event === "draw"),
        );
      },
      "unknown",
      /missing draw for submitted picture/,
    );
    await control(
      `item-5: ${leg} missing entire pending join`,
      leg,
      "sample-join",
      (t) => {
        const stream = pending(t).stream_id;
        t.receiver = t.receiver.filter(
          (r) => !(r.seq === 2 && ["accepted", "draw"].includes(r.event)),
        );
        t.host = t.host.filter(
          (r) =>
            !(r.event === "selected" && r.stream_id === stream && r.seq === 2),
        );
        t.live[0].records = t.live[0].records.filter((r) => r.sent?.seq !== 2);
        // Nothing the host never sent was forwarded or acknowledged, and with
        // no acceptance there is no picture for the late revocation to name.
        t.live[0].records = t.live[0].records.filter((r) => r.seq !== 2);
        t.live[0].acks_ignored = 0;
        const revoked = required(
          t.receiver.find(
            (r) => r.event === "invalidated" && r.reason !== "replacement",
          ),
        );
        delete revoked.seq;
        delete revoked.failed_seq;
        // The pending picture's transaction and ACK rows.
        t.relay = t.relay?.filter((r) => r.seq !== 2);
      },
      "unknown",
      /missing accepted for/,
    );
    await control(
      `item-5: ${leg} outcome before waiting`,
      leg,
      "sample-join",
      (t) => swap(t, pending(t), pendingOutcome(t)),
      "fail",
      /submit waiting did not precede outcome/,
    );
    await control(
      `item-5: ${leg} draw after waiting`,
      leg,
      "sample-join",
      (t) =>
        swap(
          t,
          pending(t),
          required(t.receiver.find((r) => r.seq === 2 && r.event === "draw")),
        ),
      "fail",
      /draw did not precede submit/,
    );
    await control(
      `item-5: ${leg} revocation before outcome`,
      leg,
      "sample-join",
      (t) =>
        swap(
          t,
          pendingOutcome(t),
          required(
            t.receiver.find((r) => r.seq === 2 && r.event === "invalidated"),
          ),
        ),
      "fail",
      /submit outcome did not precede revocation/,
    );
    await control(
      `item-5: ${leg} waiting without outcome or host ACK`,
      leg,
      "sample-join",
      (t) => {
        t.receiver = t.receiver.filter((r) => !(r.seq === 2 && outcome(r)));
        removeHostAck(t);
        // No outcome, so no ACK crossed the relay or was counted as ignored,
        // and a driver that saw no unresolved send stops at the revocation.
        t.relay = t.relay?.filter((r) => r.direction !== "receiver-to-host");
        t.live[0].acks_ignored = 0;
        if (leg === "late-ack-close")
          required(t.driver.find((r) => r.event === "stopped")).reason =
            "disconnect";
      },
      "unknown",
      /missing receiver submitted outcome/,
    );
    await control(
      `item-5: ${leg} two outcomes without host ACK`,
      leg,
      "sample-join",
      (t) => {
        const row = pendingOutcome(t);
        t.receiver.splice(t.receiver.indexOf(row) + 1, 0, {
          ...row,
          ordinal: row.ordinal + 0.5,
          event: leg === "late-ack-end" ? "submit_unresolved" : "ack_sent",
          stage: leg === "late-ack-end" ? undefined : "submitted",
        });
        removeHostAck(t);
      },
      "fail",
      /duplicate receiver submitted outcome/,
    );
    await control(
      `item-5: ${leg} duplicate waiting`,
      leg,
      "sample-join",
      (t) => {
        const row = pending(t);
        t.receiver.splice(t.receiver.indexOf(row) + 1, 0, {
          ...row,
          ordinal: row.ordinal + 0.5,
        });
      },
      "fail",
      /duplicate submit waiting/,
    );
    await control(
      `item-5: ${leg} aborted and completed`,
      leg,
      "sample-join",
      (t) => {
        const row = pendingOutcome(t);
        t.receiver.splice(t.receiver.indexOf(row) + 1, 0, {
          ...row,
          event: "submit_aborted",
          ordinal: row.ordinal + 0.5,
        });
      },
      "fail",
      /submit aborted contradicts/,
    );
    for (const target of ["waiting", "outcome"] as const)
      await control(
        `item-5: ${leg} ${target} on wrong sample`,
        leg,
        "sample-join",
        (t) => {
          (target === "waiting" ? pending(t) : pendingOutcome(t)).frame = 999;
        },
        "fail",
        /submit observation disagrees with accepted sample/,
      );
    await control(
      `item-5-extra: ${leg} duplicate pending draw`,
      leg,
      "sample-join",
      (t) => {
        const row = required(
          t.receiver.find((r) => r.seq === 2 && r.event === "draw"),
        );
        t.receiver.splice(t.receiver.indexOf(row) + 1, 0, {
          ...row,
          ordinal: row.ordinal + 0.5,
        });
      },
      "fail",
      /duplicate draw for submitted picture/,
    );
    await control(
      `item-5-extra: ${leg} duplicate pending acceptance`,
      leg,
      "sample-join",
      (t) => {
        const row = required(
          t.receiver.find((r) => r.seq === 2 && r.event === "accepted"),
        );
        t.receiver.splice(t.receiver.indexOf(row) + 1, 0, {
          ...row,
          ordinal: row.ordinal + 0.5,
        });
      },
      "fail",
      /duplicate accepted for/,
    );
    await control(
      `item-5-extra: ${leg} physical outcome before waiting`,
      leg,
      "sample-join",
      (t) => {
        const a = t.receiver.indexOf(pending(t));
        const b = t.receiver.indexOf(pendingOutcome(t));
        [t.receiver[a], t.receiver[b]] = [t.receiver[b], t.receiver[a]];
      },
      "fail",
      /submit waiting did not precede outcome/,
    );
    const relayRow = (t: Transcript, event: string) =>
      required(t.relay?.find((r) => r.event === event));
    for (const [field, value, reason] of [
      ["ack_prefix_bytes", 0, /invalid partial ACK prefix/],
      ["ack_prefix_bytes", 86, /invalid partial ACK prefix/],
      [
        "complete_filler_frames",
        3,
        /relay prefix disagrees with receiver waiting/,
      ],
      ["filler_wire_bytes", 1, /relay prefix disagrees with receiver waiting/],
      ["ack_frame_bytes", 87, /relay prefix disagrees with receiver waiting/],
      ["bytes_read", 65591, /relay prefix byte count disagrees/],
    ] as const)
      await control(
        `item-6: ${leg} ${field}=${value}`,
        leg,
        "late-ack",
        (t) => {
          Object.assign(relayRow(t, "submit_prefix"), { [field]: value });
        },
        "fail",
        reason,
      );
    await control(
      `item-6: ${leg} missing prefix field`,
      leg,
      "late-ack",
      (t) => {
        Object.assign(relayRow(t, "submit_prefix"), {
          ack_prefix_bytes: undefined,
        });
      },
      "unknown",
      /missing partial submit measurement/,
    );
    await control(
      `item-6: ${leg} missing receiver buffered measurement`,
      leg,
      "late-ack",
      (t) => {
        delete pending(t).buffered;
      },
      "unknown",
      /missing partial submit measurement/,
    );
    await control(
      `item-6: ${leg} completed ACK length disagrees`,
      leg,
      "late-ack",
      (t) => {
        for (const r of required(t.relay))
          if (r.stage === "submitted") r.length = 81;
      },
      "fail",
      /relay prefix disagrees with completed ACK length/,
    );
    for (const [label, predicate, reason] of [
      [
        "prefix",
        (r: RelayRecord) => r.event === "submit_prefix",
        /missing relay submit prefix/,
      ],
      [
        "end",
        (r: RelayRecord) => r.record === "end",
        /missing received\/forwarded relay end/,
      ],
      [
        "received end",
        (r: RelayRecord) => r.record === "end" && r.side === "received",
        /missing received\/forwarded relay end/,
      ],
      [
        "forwarded end",
        (r: RelayRecord) => r.record === "end" && r.side === "forwarded",
        /missing received\/forwarded relay end/,
      ],
      [
        "resume",
        (r: RelayRecord) => r.event === "resume",
        /missing relay resume/,
      ],
      [
        "prefix, end and resume",
        (r: RelayRecord) =>
          r.event === "submit_prefix" ||
          r.record === "end" ||
          r.event === "resume",
        /missing relay submit prefix/,
      ],
    ] as const)
      await control(
        `item-6: ${leg} missing ${label}`,
        leg,
        "late-ack",
        (t) => {
          t.relay = required(t.relay).filter((r) => !predicate(r));
        },
        "unknown",
        reason,
      );
    for (const event of ["submit_prefix", "resume"] as const)
      await control(
        `item-6: ${leg} duplicate ${event}`,
        leg,
        "late-ack",
        (t) => {
          const row = relayRow(t, event);
          required(t.relay).splice(required(t.relay).indexOf(row) + 1, 0, {
            ...row,
          });
        },
        "fail",
        /duplicate relay (submit prefix|resume)/,
      );
    await control(
      `item-6: ${leg} resume before end`,
      leg,
      "late-ack",
      (t) => {
        const r = relayRow(t, "resume");
        r.ordinal = 0;
        r.t_us = 0;
      },
      "fail",
      /relay reordered prefix, end, resume or ACK/,
    );
    await control(
      `item-6: ${leg} prefix after end`,
      leg,
      "late-ack",
      (t) => {
        const r = relayRow(t, "submit_prefix");
        r.ordinal = 99;
      },
      "fail",
      /relay reordered prefix, end, resume or ACK/,
    );
    await control(
      `item-6: ${leg} reversed end direction`,
      leg,
      "late-ack",
      (t) => {
        required(
          t.relay?.find((r) => r.record === "end" && r.side === "received"),
        ).direction = "receiver-to-host";
      },
      "fail",
      /wrong relay end direction or opcode/,
    );
    await control(
      `item-6: ${leg} changed forwarded end`,
      leg,
      "late-ack",
      (t) => {
        required(
          t.relay?.find((r) => r.record === "end" && r.side === "forwarded"),
        ).sha256 = "changed";
      },
      "fail",
      /relay changed end frame/,
    );
    await control(
      `item-6-extra: ${leg} ACK received before resume`,
      leg,
      "late-ack",
      (t) => {
        required(
          t.relay?.find(
            (r) =>
              r.seq === 2 && r.stage === "submitted" && r.side === "received",
          ),
        ).ordinal = relayRow(t, "resume").ordinal - 0.5;
      },
      "fail",
      /relay reordered prefix, end, resume or ACK/,
    );
    await control(
      `item-6-extra: ${leg} two received end frames`,
      leg,
      "late-ack",
      (t) => {
        required(
          t.relay?.find((r) => r.record === "end" && r.side === "forwarded"),
        ).side = "received";
      },
      "fail",
      /duplicate relay end/,
    );
    await control(
      `item-6-extra: ${leg} missing end direction`,
      leg,
      "late-ack",
      (t) => {
        delete required(t.relay?.find((r) => r.record === "end")).direction;
      },
      "unknown",
      /missing relay end frame identity/,
    );
    for (const opcode of [undefined, 2])
      await control(
        `item-6-extra: ${leg} submitted ACK opcode ${opcode}`,
        leg,
        "late-ack",
        (t) => {
          required(
            t.relay?.find((r) => r.seq === 2 && r.stage === "submitted"),
          ).opcode = opcode;
        },
        opcode === undefined ? "unknown" : "fail",
        opcode === undefined
          ? /missing relay ACK frame identity/
          : /relay prefix disagrees with completed ACK length or frame type/,
      );
    if (leg === "late-ack-close") {
      for (const field of ["side", "direction"] as const)
        await control(
          `item-6-extra: CLOSE wrong ${field}`,
          leg,
          "late-ack",
          (t) => {
            const row = required(t.relay?.find((r) => r.relay_made));
            if (field === "side") row.side = "received";
            else row.direction = "receiver-to-host";
          },
          "fail",
          /relay-made CLOSE was not forwarded host-to-receiver/,
        );
      await control(
        "item-6-extra: CLOSE missing direction",
        leg,
        "late-ack",
        (t) => {
          delete required(t.relay?.find((r) => r.relay_made)).direction;
        },
        "unknown",
        /missing relay-made CLOSE identity/,
      );
      await control(
        "item-6: reversed relay-made CLOSE",
        leg,
        "late-ack",
        (t) => {
          const close = required(t.relay?.find((r) => r.relay_made));
          close.side = "received";
          close.direction = "receiver-to-host";
        },
        "fail",
        /relay-made CLOSE was not forwarded host-to-receiver/,
      );
      await control(
        "item-6: relay-made CLOSE after resume",
        leg,
        "late-ack",
        (t) => {
          required(t.relay?.find((r) => r.relay_made)).ordinal =
            relayRow(t, "resume").ordinal + 0.5;
        },
        "fail",
        /relay reordered prefix, end, resume or ACK/,
      );
    } else {
      for (const direction of ["receiver-to-host", "host-to-receiver"] as const)
        await control(
          `item-6: end-only ${direction} CLOSE before resume`,
          leg,
          "late-ack",
          (t) => {
            const resume = relayRow(t, "resume");
            required(t.relay).splice(required(t.relay).indexOf(resume), 0, {
              event: "frame",
              ordinal: resume.ordinal - 0.5,
              t_us: resume.t_us - 0.5,
              opcode: 8,
              side: "received",
              direction,
              close_code: 1000,
            });
          },
          "fail",
          /CLOSE before resume in end-only leg/,
        );
      await control(
        "item-6: end-only host end after resume",
        leg,
        "late-ack",
        (t) => {
          required(t.live[0].records.find((r) => r.event === "end")).t_us =
            relayRow(t, "resume").t_us + 0.5;
        },
        "fail",
        /host end did not precede relay resume/,
      );
    }
  }
  for (const leg of ["live", "direct"] as const)
    await control(
      `item-2: ${leg} release after submit abort`,
      leg,
      "no-input-after-fault",
      (t) => {
        const up = required(t.driver.find((r) => r.kind === "up"));
        const draw = required(
          t.receiver.find((r) => r.event === "draw" && r.seq === 2),
        );
        const index = t.receiver.indexOf(draw);
        const abort = {
          ...draw,
          event: "submit_aborted",
          ordinal: draw.ordinal + 0.5,
          end_offset: required(draw.end_offset) + 1,
        };
        t.receiver.splice(index + 1, 0, abort);
        up.journal_offset = abort.end_offset;
        up.reason = "superseded";
      },
      "fail",
      /payload .* sent after observed terminal invalidation/,
    );
  for (const leg of ["fault-disconnect", "live"] as const) {
    for (const afterMarker of [false, true]) {
      await control(
        `item-4: ${leg} transaction ${afterMarker ? "after" : "before"} cut marker`,
        leg,
        leg === "live" ? "reconnect" : "no-input-after-fault",
        (t) => {
          const relay = required(t.relay);
          const marker = required(
            relay.find((r) => r.event === "cut" || r.event === "fault"),
          );
          const index = relay.indexOf(marker) + Number(afterMarker);
          relay.splice(index, 0, {
            event: "frame",
            ordinal: 0,
            t_us: marker.t_us,
            direction: "host-to-receiver",
            side: "forwarded",
            record: "transaction",
            seq: leg === "live" ? required(marker.seq) + 1 : 2,
          });
          for (const [i, row] of relay.entries()) row.ordinal = i + 1;
        },
        "fail",
        /transaction forwarded after submitted/,
      );
    }
  }
  const malformedFrame = (
    t: Transcript,
    seq: number,
    side: RelayRecord["side"],
  ) =>
    required(
      t.relay?.find(
        (r) => r.record === "transaction" && r.seq === seq && r.side === side,
      ),
    );
  for (const [label, change, verdict, reason, overall = verdict] of [
    [
      "unchanged target",
      (t: Transcript) => {
        malformedFrame(t, 2, "forwarded").sha256 = malformedFrame(
          t,
          2,
          "received",
        ).sha256;
      },
      "fail",
      /malformed transaction 2 digest did not change/,
    ],
    [
      "wrong failed seq",
      (t: Transcript) => {
        required(
          t.receiver.find((r) => r.reason === "rigid3d-world"),
        ).failed_seq = 3;
      },
      "fail",
      /malformed fault did not target seq 2/,
    ],
    [
      "marker without transaction or send",
      (t: Transcript) => {
        t.host = t.host.filter((r) => r.event !== "selected" || r.seq !== 2);
        t.live[0].records = t.live[0].records.filter((r) => r.sent?.seq !== 2);
        t.relay = required(t.relay).filter((r) => r.seq !== 2);
      },
      "unknown",
      /missing malformed transaction 2 relay frames/,
    ],
    [
      "missing selection",
      (t: Transcript) => {
        t.host = t.host.filter((r) => r.event !== "selected" || r.seq !== 2);
      },
      "unknown",
      /missing malformed transaction 2 selection/,
    ],
    [
      "missing live send",
      (t: Transcript) => {
        t.live[0].records = t.live[0].records.filter((r) => r.sent?.seq !== 2);
      },
      "unknown",
      /missing malformed transaction 2 live send/,
      // The rule reads the send beside the relay frames of that transaction,
      // and a forwarded frame the host never sent is a contradiction of its own.
      "fail",
    ],
    [
      "changed length",
      (t: Transcript) => {
        malformedFrame(t, 2, "forwarded").length = 101;
      },
      "fail",
      /malformed transaction 2 length changed/,
    ],
    [
      "marker after forward",
      (t: Transcript) => {
        const marker = required(t.relay?.find((r) => r.event === "fault"));
        marker.ordinal =
          required(malformedFrame(t, 2, "forwarded").ordinal) + 0.5;
      },
      "fail",
      /malformed transaction 2 marker out of order/,
    ],
    [
      "other transaction changed",
      (t: Transcript) => {
        malformedFrame(t, 1, "forwarded").sha256 = "unexpected";
      },
      "fail",
      /unexpected relay frame change/,
    ],
    [
      "other direction changed",
      (t: Transcript) => {
        required(
          t.relay?.find((r) => r.opcode === 8 && r.side === "forwarded"),
        ).sha256 = "unexpected";
      },
      "fail",
      /unexpected relay frame change/,
    ],
    [
      "second marker",
      (t: Transcript) => {
        const relay = required(t.relay);
        relay.push({
          event: "fault",
          kind: "malformed",
          transaction: 1,
          ordinal: relay.length + 1,
          t_us: 99999,
        });
      },
      "fail",
      /duplicate malformed transaction 2 relay marker/,
    ],
  ] as const)
    await control(
      `item-7: ${label}`,
      "fault-malformed",
      "no-input-after-fault",
      change,
      verdict,
      reason,
      { overall },
    );
  for (const leg of legs) {
    for (const second of leg === "direct" ? [false, true] : [false]) {
      for (const mutation of [
        "wrong",
        "missing-field",
        "missing-row",
      ] as const) {
        await control(
          `item-14: ${leg}${second ? " second receiver" : ""} ${mutation} replay policy`,
          leg,
          "policies",
          (t) => {
            const rows = second ? required(t.receiver2) : t.receiver;
            const policy = required(rows.find((r) => r.event === "policies"));
            if (mutation === "missing-row")
              rows.splice(rows.indexOf(policy), 1);
            else if (mutation === "missing-field") delete policy.replay_control;
            else
              policy.replay_control = policy.replay_control
                ? ""
                : "send-failure";
          },
          mutation === "wrong" ? "fail" : "unknown",
          mutation === "wrong"
            ? /wrong receiver replay control/
            : /missing receiver policy observation/,
        );
      }
    }
  }
  await control(
    "item-14: direct missing second receiver journal",
    "direct",
    "policies",
    (t) => {
      delete t.receiver2;
    },
    "unknown",
    /missing receiver policy observation/,
  );
  await control(
    "sole-rule: 3D API without opt-in",
    "unarmed-peer",
    "policies",
    (t) => {
      required(t.host.find((r) => r.event === "start")).set_rigid3d_view = true;
    },
    "fail",
    /^rigid3d API exposed without opt-in$/,
  );
  await control(
    "sole-rule: active arm policy",
    "live",
    "policies",
    (t) => {
      required(t.host.find((r) => r.event === "armed")).shader_mode = "full";
    },
    "fail",
    /^wrong active arm policy$/,
  );
  await control(
    "sole-rule: receiver policy off",
    "live",
    "policies",
    (t) => {
      required(t.receiver.find((r) => r.event === "policies")).parameters_only =
        false;
    },
    "fail",
    /^receiver policies disabled$/,
  );
  for (const leg of ["fault-draw", "fault-none"] as const)
    await control(
      `item-14: ${leg} conflicting policy row`,
      leg,
      "policies",
      (t) => {
        const policy = required(t.receiver.find((r) => r.event === "policies"));
        t.receiver.push({
          ...policy,
          ordinal: t.receiver.length + 1,
          replay_control: policy.replay_control ? "" : "send-failure",
        });
      },
      "fail",
      /duplicate receiver policy observations/,
    );
  for (const detail of ["post-draw readback failed", undefined])
    await control(
      `item-14: draw failure detail ${detail ?? "missing"}`,
      "fault-draw",
      "no-input-after-fault",
      (t) => {
        required(t.receiver.find((r) => r.reason === "rigid3d-draw")).detail =
          detail;
      },
      detail ? "fail" : "unknown",
      detail
        ? /expected injected readback failure/
        : /missing draw failure detail/,
    );
  const trackMessage = (t: Transcript) =>
    required(
      t.host.find((r) => r.event === "track_message" && r.kind === "move"),
    );
  const unexpectedCredit = (t: Transcript) => {
    const records = t.live[0].records;
    records.push({
      event: "ack",
      frame: required(records.at(-1)).frame,
      t_us: required(records.at(-1)).t_us + 1,
      stream_id: records[0].stream_id,
      seq: 2,
      stage: "submitted",
      credited: true,
      ignored: null,
    });
  };
  await control(
    "credited ACK without receiver submit",
    "fault-submit",
    "sample-join",
    (t) => {
      unexpectedCredit(t);
      // The capture reads an ACK only before it closes.
      const records = t.live[0].records;
      const ack = required(records.pop());
      const close = records.findIndex((r) => r.event === "close");
      ack.t_us = required(records[close - 1]).t_us;
      records.splice(close, 0, ack);
    },
    "unknown",
    /missing receiver submitted outcome/,
  );
  await control(
    "first post-registration selection uses old sample",
    "invalid-camera",
    "recovery",
    (t) => {
      const registered = required(t.host.find((r) => r.cause === "register"));
      const invalid = required(
        t.host.find((r) => r.cause === "invalidate-camera"),
      );
      const sample = required(
        t.host
          .filter((r) => r.event === "sample" && r.ordinal < invalid.ordinal)
          .at(-1),
      );
      const selected = required(
        t.host.find(
          (r) => r.event === "selected" && r.ordinal > registered.ordinal,
        ),
      );
      selected.frame = sample.frame;
      selected.version = sample.version;
      const sent = t.live[0].records.find(
        (r) => r.sent?.seq === selected.seq,
      )?.sent;
      assert(sent);
      sent.sample_frame = sample.frame;
      for (const row of t.receiver)
        if (row.seq === selected.seq) row.frame = sample.frame;
      const resumed = required(t.driver.find((r) => r.event === "resumed"));
      const press = required(
        t.driver.find(
          (r) =>
            r.event === "send" &&
            r.kind === "down" &&
            r.ordinal > resumed.ordinal,
        ),
      );
      assert.notEqual(press.ready?.seq, selected.seq);
    },
    "fail",
    /post-registration selection.*sample from before fresh registration/,
  );
  await control(
    "center-stuck third gesture at 350",
    "center-stuck",
    "center-stuck-pattern",
    (t) => {
      const sent = t.driver.filter((r) => r.event === "send" && r.position);
      const ingress = t.host.filter((r) => r.event === "ingress");
      const picks = t.host.filter((r) => r.event === "pick" && r.pressed);
      for (const row of [
        ...sent.slice(-3),
        ...ingress.slice(-3),
        ...picks.slice(-1),
      ])
        row.position = [350, 180];
    },
    "fail",
    /outbound observation 7 at 350,180, expected 320,180 within 0.5 px/,
  );
  await control(
    "press and state change precede down ingress",
    "live",
    "one-transition-per-press",
    (t) => {
      const down = required(
        t.host.find((r) => r.event === "ingress" && r.kind === "down"),
      );
      const up = required(
        t.host.find((r) => r.event === "ingress" && r.kind === "up"),
      );
      const pick = required(
        t.host.find((r) => r.event === "pick" && r.pressed),
      );
      const state = required(
        t.host.find((r) => r.event === "state" && r.cause === "pick"),
      );
      const slots = [down, up, pick, state].sort(
        (a, b) => a.ordinal - b.ordinal,
      );
      const ordered = [state, pick, down, up];
      const indices = slots.map((row) => t.host.indexOf(row));
      for (let i = 0; i < slots.length; i++) {
        const { ordinal, us, process_frame, physics_frame } = slots[i];
        t.host[indices[i]] = {
          ...ordered[i],
          ordinal,
          us,
          process_frame,
          physics_frame,
        };
      }
    },
    "fail",
    /press 1 and its state change must follow down ingress and precede closure/,
  );
  for (const label of [
    "moved leg uses its own PNGs",
    "moved leg missing PNGs",
  ]) {
    if (!selected(label)) continue;
    const t = copy(required(baseline.get("pose")));
    const original = join(directory, "original");
    const moved = join(directory, "moved");
    const images = new Map<string, string>();
    const host = join(original, "host");
    const receiver = join(original, "receiver");
    await mkdir(host, { recursive: true });
    await mkdir(receiver, { recursive: true });
    for (const row of t.host)
      if (row.path) {
        const path = join(
          host,
          `host-${String(row.version).padStart(4, "0")}.png`,
        );
        images.set(path, row.path);
        row.path = path;
      }
    for (const row of t.receiver)
      if (row.png) {
        const path = join(receiver, `draw-${row.generation}-${row.seq}.png`);
        images.set(path, row.png);
        row.png = path;
      }
    for (const [path, source] of images) await copyFile(source, path);
    const journal = (rows: object[]) =>
      `${rows.map((row) => JSON.stringify(row)).join("\n")}\n`;
    // Longer PNG paths move the row boundaries the driver recorded.
    const moves = new Map<number | undefined, number>();
    let boundary = 0;
    for (const row of t.receiver) {
      boundary += Buffer.byteLength(journal([row]));
      moves.set(row.end_offset, boundary);
    }
    for (const row of t.driver)
      row.journal_offset = moves.get(row.journal_offset);
    await writeFile(join(host, "host.jsonl"), journal(t.host));
    await writeFile(join(receiver, "observations.jsonl"), journal(t.receiver));
    await writeFile(join(original, "driver.jsonl"), journal(t.driver));
    await writeFile(join(original, "live-1.jsonl"), journal(t.live[0].records));
    await writeFile(
      join(original, "live-summary.json"),
      JSON.stringify({
        connections: [{ connection: 1, acks_ignored: t.live[0].acks_ignored }],
      }),
    );
    await rename(original, moved);
    await mkdir(host, { recursive: true });
    await mkdir(receiver, { recursive: true });
    const missing = label === "moved leg missing PNGs";
    const wrong = await pictures.image(expectedWorld(1));
    for (const [path, source] of images) {
      await copyFile(missing ? source : wrong, path);
      if (missing) await rm(join(moved, path.slice(original.length + 1)));
    }
    const report = await checkLeg("pose", await readLeg(moved, "pose"), scores);
    const checked = report.checks.filter((c) =>
      ["host-pixels", "receiver-pixels"].includes(c.name),
    );
    console.log(`${label}: ${report.verdict}; ${JSON.stringify(checked)}`);
    assert.equal(report.verdict, missing ? "unknown" : "pass");
    assert.equal(checked.length, 2);
    for (const check of checked) {
      assert.equal(check.verdict, missing ? "unknown" : "pass");
      assert.match(
        check.reason,
        missing
          ? /missing or unreadable PNG.*moved/
          : /pictures match interiors and visible edges/,
      );
    }
    if (!missing) {
      const hostRow = required(t.host.find((row) => row.path));
      const savedHostPath = hostRow.path;
      const movedHostJournal = join(moved, "host", "host.jsonl");
      hostRow.path = "host-0002.png";
      await writeFile(movedHostJournal, journal(t.host));
      const misnamed = async (reason: RegExp) => {
        const flaws = (await readLeg(moved, "pose")).pictureFlaws;
        assert.equal(flaws?.length, 1);
        assert.equal(flaws[0].verdict, "fail");
        assert.match(flaws[0].reason, reason);
      };
      await misnamed(
        /invalid PNG name host-0002\.png; expected host-0001\.png/,
      );
      hostRow.path = savedHostPath;
      await writeFile(movedHostJournal, journal(t.host));
      const draw = required(t.receiver.find((row) => row.event === "draw"));
      const savedDrawPath = required(draw.png);
      const movedReceiverJournal = join(
        moved,
        "receiver",
        "observations.jsonl",
      );
      for (const name of ["draw-2-1.png", "../host/draw-1-1.png"]) {
        draw.png = name;
        await writeFile(movedReceiverJournal, journal(t.receiver));
        await misnamed(/invalid PNG name .*; expected draw-1-1\.png/);
      }
      draw.png = savedDrawPath;
      await writeFile(movedReceiverJournal, journal(t.receiver));
      const movedDraw = join(moved, "receiver", "draw-1-1.png");
      await rm(movedDraw);
      await symlink(savedDrawPath, movedDraw);
      const linked = await checkLeg(
        "pose",
        await readLeg(moved, "pose"),
        scores,
      );
      const receiverCheck = required(
        linked.checks.find((c) => c.name === "receiver-pixels"),
      );
      assert.equal(linked.verdict, "unknown");
      assert.equal(receiverCheck.verdict, "unknown");
      assert.match(
        receiverCheck.reason,
        /missing or unreadable PNG.*moved\/receiver\/draw-1-1\.png/,
      );
      console.log(
        `rejected mismatched and escaping PNG names; symlink: ${receiverCheck.reason}`,
      );
    }
    await rm(original, { recursive: true });
    await rm(moved, { recursive: true });
    controls++;
  }
  await control(
    "truncated no-send receiver journal",
    "no-send",
    "sample-join",
    (t) => {
      assert.equal(
        t.live[0].records.filter((r) => r.stage === "submitted").length,
        13,
      );
      t.receiver = t.receiver.slice(0, 9);
    },
    "unknown",
    /missing receiver submitted outcome/,
  );
  await control(
    "duplicate credited late ACK",
    "late-ack-end",
    "sample-join",
    unexpectedCredit,
    "fail",
    /duplicate host submitted ACK/,
  );
  for (const leg of ["late-ack-close", "late-ack-end"] as const)
    await control(
      `${leg} without relay journal`,
      leg,
      "late-ack",
      (t) => {
        delete t.relay;
      },
      "unknown",
      /missing late ACK relay journal/,
    );
  await control(
    "end-only revocation before end read",
    "late-ack-end",
    "late-ack",
    (t) => {
      const end = required(t.receiver.find((r) => r.event === "end_read"));
      const revoke = required(
        t.receiver.find((r) => r.event === "invalidated" && r.reason === "end"),
      );
      const endIndex = t.receiver.indexOf(end);
      const revokeIndex = t.receiver.indexOf(revoke);
      t.receiver[endIndex] = {
        ...end,
        event: "invalidated",
        reason: "disconnect",
      };
      t.receiver[revokeIndex] = {
        ...revoke,
        event: "end_read",
        reason: undefined,
      };
      required(t.driver.find((r) => r.event === "stopped")).reason =
        "disconnect";
    },
    "fail",
    /end read must precede revocation/,
  );
  await control(
    "received ACK failure instead of submitted",
    "fault-submit",
    "no-input-after-fault",
    (t) => {
      t.receiver = t.receiver.filter(
        (r) => r.seq !== 2 || !["draw", "ack_sent"].includes(r.event),
      );
      required(t.receiver.find((r) => r.reason === "rigid3d-send")).detail =
        "received ACK: Connection error";
    },
    "fail",
    /expected submitted ACK failure/,
  );
  await control(
    "submitted failure without draw",
    "fault-submit",
    "no-input-after-fault",
    (t) => {
      t.receiver = t.receiver.filter((r) => r.seq !== 2 || r.event !== "draw");
    },
    "unknown",
    /missing seq 2 draw/,
  );
  await control(
    "malformed fault without transaction or marker",
    "fault-malformed",
    "no-input-after-fault",
    (t) => {
      t.host = t.host.filter((r) => r.event !== "selected" || r.seq !== 2);
      t.live[0].records = t.live[0].records.filter((r) => r.sent?.seq !== 2);
      t.relay = required(t.relay).filter(
        (r) => r.seq !== 2 && r.event !== "fault",
      );
    },
    "unknown",
    /missing malformed transaction 2 relay marker/,
  );
  await control(
    "disconnect fault without drop marker",
    "fault-disconnect",
    "no-input-after-fault",
    (t) => {
      t.relay = required(t.relay).filter((r) => r.event !== "fault");
    },
    "unknown",
    /missing drop after submitted 1 relay marker/,
  );
  await control(
    "lost message",
    "live",
    "track-pairs",
    (t) => {
      const row = trackMessage(t);
      t.host = t.host.filter(
        (r) =>
          !(
            r.source_ordinal === row.source_ordinal &&
            ["track_message", "track_received"].includes(r.event)
          ),
      );
    },
    "fail",
    /lost, duplicate or out-of-order message ordinal 3 after 1/,
  );
  await control(
    "duplicate message",
    "live",
    "track-pairs",
    (t) => {
      const row = trackMessage(t);
      t.host.splice(t.host.indexOf(row), 0, { ...row });
    },
    "fail",
    /lost, duplicate or out-of-order message ordinal 2 after 2/,
  );
  await control(
    "outbound sequence mismatch",
    "live",
    "track-pairs",
    (t) => {
      const row = trackMessage(t);
      row.seq = 99;
    },
    "fail",
    /outbound and received order\/seq\/kind\/epoch disagree at message 2/,
  );
  await control(
    "out-of-order message",
    "live",
    "track-pairs",
    (t) => {
      const messages = t.host.filter((r) => r.event === "track_message");
      const a = messages[1],
        b = messages[2];
      const i = t.host.indexOf(a),
        j = t.host.indexOf(b);
      [a.ordinal, b.ordinal] = [b.ordinal, a.ordinal];
      [t.host[i], t.host[j]] = [b, a];
    },
    "fail",
    /lost, duplicate or out-of-order message ordinal 3 after 1/,
  );
  await control(
    "failed injection",
    "live",
    "track-pairs",
    (t) => {
      required(
        t.host.find(
          (r) => r.event === "track_received" && r.source_ordinal === 2,
        ),
      ).result = "injection failed";
    },
    "fail",
    /failed injection at source ordinal 2: injection failed/,
  );
  const regressOffset = (t: Transcript) => {
    required(
      t.driver.find((r) => r.event === "send" && r.kind === "move"),
    ).journal_offset = 0;
  };
  await control(
    "premature input",
    "live",
    "no-input-after-fault",
    (t) => {
      const session = required(t.receiver.find((r) => r.event === "session"));
      const accepted = required(t.receiver.find((r) => r.event === "accepted"));
      const hello = required(
        t.driver.find((r) => r.event === "send" && r.kind === "hello"),
      );
      const move = required(
        t.driver.find((r) => r.event === "send" && r.kind === "move"),
      );
      hello.journal_offset = session.end_offset;
      move.journal_offset = accepted.end_offset;
    },
    "fail",
    /lacks current ready picture/,
  );
  await control(
    "sole-rule: press licensed by the wrong picture",
    "live",
    "no-input-after-fault",
    async (t) => {
      const initial = expectedWorld(0);
      const old = await pictures.image(initial);
      const next = await pictures.image({
        ...initial,
        hud: expectedWorld(1).hud,
      });
      for (const r of t.receiver) if (r.png === old) r.png = next;
      for (const r of t.driver)
        if (r.png_sha256 === pictures.hash(old))
          r.png_sha256 = pictures.hash(next);
    },
    "fail",
    /^payload \d+ was licensed by the wrong picture for gesture 1$/,
  );
  await control(
    "sole-rule: PNG bytes differ from the verdict",
    "live",
    "no-input-after-fault",
    (t) => {
      required(t.driver.find((r) => r.event === "consider")).png_sha256 =
        "other-bytes";
    },
    "fail",
    /^driver used PNG bytes different from its verdict for \["receiver",1,"stream-1",1\]$/,
  );
  await control(
    "sole-rule: picture used for a second press",
    "live",
    "no-input-after-fault",
    (t) => {
      const at = t.driver.findIndex(
        (r) => r.event === "send" && r.kind === "down",
      );
      // After the release, so that no press is held and only the used picture
      // can refuse the copy.
      const up = t.driver.findIndex(
        (r) => r.event === "send" && r.kind === "up",
      );
      t.driver.splice(up + 1, 0, { ...required(t.driver[at]) });
      t.driver.forEach((r, i) => {
        r.ordinal = i + 1;
      });
    },
    "fail",
    /^payload \d+ reuses readiness or overlaps a press$/,
  );
  await control(
    "sole-rule: second press while one is held",
    "live",
    "no-input-after-fault",
    async (t) => {
      const builder = new Builder("live", pictures);
      builder.overlapPress = true;
      Object.assign(t, await builder.run());
    },
    "fail",
    /^payload \d+ reuses readiness or overlaps a press$/,
  );
  await control(
    "sole-rule: press in a fault leg",
    "fault-submit",
    "no-input-after-fault",
    async (t) => {
      // Give the picture shown before the fault every licence a press needs.
      const png = await pictures.image(expectedWorld(0));
      const shown = required(t.receiver.find((r) => r.event === "ready"));
      shown.png = png;
      const common = {
        journal_offset: shown.end_offset,
        ready: {
          run: required(shown.run),
          generation: required(shown.generation),
          stream_id: required(shown.stream_id),
          seq: required(shown.seq),
        },
        step: 0,
        ordinal: 0,
      };
      required(t.driver.find((r) => r.event === "stopped")).count = 1;
      t.driver.unshift(
        {
          ...common,
          event: "consider",
          verdict: "pass",
          png_sha256: pictures.hash(png),
        },
        {
          ...common,
          event: "send",
          kind: "down",
          seq: 0,
          epoch: 19,
          step: 0,
          run: shown.run,
        },
      );
      t.driver.push({ event: "unresolved", ordinal: 0, run: shown.run });
      t.driver.forEach((r, i) => {
        r.ordinal = i + 1;
      });
    },
    "fail",
    /^fault-before-gesture leg emitted a press$/,
  );
  await control(
    "offset regression",
    "live",
    "no-input-after-fault",
    regressOffset,
    "fail",
    /driver observation offset moved backwards/,
  );
  await control(
    "stale ready in judge",
    "live",
    "no-input-after-fault",
    (t) => {
      const old = required(t.receiver.find((r) => r.event === "ready"));
      const accepted = required(
        t.receiver.find((r) => r.event === "accepted" && r.seq === 2),
      );
      const index = t.receiver.indexOf(accepted) + 1;
      for (const row of t.receiver.slice(index)) row.ordinal++;
      const stale = {
        ...old,
        ordinal: accepted.ordinal + 1,
        end_offset: required(accepted.end_offset) + 1,
      };
      t.receiver.splice(index, 0, stale);
      for (const send of t.driver.filter((r) => r.event === "send").slice(0, 4))
        send.journal_offset = stale.end_offset;
    },
    "fail",
    /lacks current ready picture/,
  );
  const sentRow = (t: Transcript, event: string) => {
    const ready = required(
      t.driver.find((r) => r.event === "send" && r.kind === "move")?.ready,
    );
    return required(
      t.receiver.find(
        (r) =>
          r.event === event &&
          r.seq === ready.seq &&
          r.generation === ready.generation &&
          (event !== "ack_sent" || r.stage === "submitted"),
      ),
    );
  };
  await control(
    "sent picture without its submitted row",
    "live",
    "no-input-after-fault",
    (t) => {
      t.receiver.splice(t.receiver.indexOf(sentRow(t, "ack_sent")), 1);
    },
    "unknown",
    /missing submitted ACK row before the ready/,
  );
  await control(
    "item-3: sent picture whose submitted row has no frame",
    "live",
    "no-input-after-fault",
    (t) => {
      delete sentRow(t, "ack_sent").frame;
    },
    "unknown",
    /missing submitted ACK frame/,
  );
  await control(
    "sent picture accepted at another frame",
    "live",
    "no-input-after-fault",
    (t) => {
      const accepted = sentRow(t, "accepted");
      accepted.frame = required(accepted.frame) + 15;
    },
    "fail",
    /lacks current ready picture/,
  );
  await control(
    "press on an observation older than the driver's latest",
    "live",
    "no-input-after-fault",
    (t) => {
      const down = required(
        t.driver.find((r) => r.event === "send" && r.kind === "down"),
      );
      const newer = required(
        t.driver.find(
          (r) =>
            r.event === "consider" &&
            required(r.journal_offset) > required(down.journal_offset),
        ),
      );
      t.driver.splice(t.driver.indexOf(newer), 1);
      t.driver.splice(t.driver.indexOf(down), 0, newer);
      t.driver.forEach((r, i) => {
        r.ordinal = i + 1;
      });
    },
    "fail",
    /driver observation offset moved backwards/,
  );
  await control(
    "release offset one byte past a record",
    "live",
    "no-input-after-fault",
    (t) => {
      const up = required(
        t.driver.find((r) => r.event === "send" && r.kind === "up"),
      );
      up.journal_offset = required(up.journal_offset) + 1;
    },
    "fail",
    /driver send offset \d+ is not a receiver record boundary/,
  );
  await control(
    "second driver offset inside a record",
    "direct",
    "no-input-after-fault",
    (t) => {
      const row = required(
        t.driver2?.find((r) => r.journal_offset !== undefined),
      );
      row.journal_offset = required(row.journal_offset) - 1;
    },
    "fail",
    /offset \d+ is not a receiver record boundary/,
  );
  await control(
    "stop on unresolved prefix",
    "late-ack-close",
    "no-input-after-fault",
    (t) => {
      const unresolved = required(
        t.receiver.find((r) => r.event === "submit_unresolved"),
      );
      const stopped = required(t.driver.find((r) => r.event === "stopped"));
      stopped.journal_offset = unresolved.end_offset;
      stopped.reason = "submit_unresolved";
    },
    "pass",
    /0 payloads checked against observed readiness prefixes/,
  );
  await control(
    "error in send prefix",
    "live",
    "no-input-after-fault",
    (t) => {
      const first = required(t.receiver.find((r) => r.event === "ready"));
      const index = t.receiver.indexOf(first) + 1;
      for (const row of t.receiver.slice(index)) row.ordinal++;
      t.receiver.splice(index, 0, {
        ...first,
        event: "error",
        ordinal: first.ordinal + 1,
        end_offset: required(first.end_offset) + 1,
      });
    },
    "fail",
    /sent after observed terminal invalidation/,
  );
  await control(
    "missing primary completion",
    "live",
    "completion",
    (t) => {
      t.driver = t.driver.filter((r) => r.event !== "complete");
    },
    "unknown",
    /missing primary driver final record/,
  );
  for (const leg of ["pose", "local-reference", "no-send", "direct"] as const) {
    const label = leg === "direct" ? "second observer" : "primary driver";
    await control(
      `item-9: ${leg} observer send with matching count`,
      leg,
      "completion",
      (t) => {
        const rows = leg === "direct" ? required(t.driver2) : t.driver;
        const final = required(rows.pop());
        rows.push({
          event: "send",
          kind: "down",
          ordinal: final.ordinal,
          step: 0,
        });
        rows.push({ ...final, ordinal: final.ordinal + 1, count: 1 });
      },
      "fail",
      new RegExp(`${label} must record zero sends`),
    );
  }
  await control(
    "item-9: unarmed peer with driver journal",
    "unarmed-peer",
    "completion",
    (t) => {
      t.driver.push({ event: "complete", ordinal: 1, step: 0, count: 0 });
    },
    "fail",
    /unarmed peer must have no driver records/,
  );
  await control(
    "item-9-extra: unarmed peer with second observer journal",
    "unarmed-peer",
    "completion",
    (t) => {
      t.driver2 = [{ event: "complete", ordinal: 1, step: 0, count: 0 }];
    },
    "fail",
    /unarmed peer must have no driver records/,
  );
  for (const leg of [
    "live",
    "direct",
    "delay",
    "fault-none",
    "invalid-camera",
    "invalid-geometry",
    "center-stuck",
  ] as const) {
    await control(
      `item-10: ${leg} complete immediately after last release`,
      leg,
      "completion",
      (t) => {
        const up = required(t.driver.filter((r) => r.kind === "up").at(-1));
        const bye = required(t.driver.find((r) => r.kind === "bye"));
        const final = required(t.driver.at(-1));
        t.driver = t.driver.filter((r) => r.ordinal <= up.ordinal);
        t.driver.push({
          ...bye,
          ordinal: up.ordinal + 1,
          journal_offset: up.journal_offset,
        });
        t.driver.push({
          ...final,
          ordinal: up.ordinal + 2,
          journal_offset: up.journal_offset,
        });
      },
      "unknown",
      /missing favorable step 3 consideration after last release/,
    );
  }
  // Every variant names the one rule that refuses it, so losing that rule shows.
  const outsidePrefix =
    /^step 3 consideration is outside the release-to-bye observation prefix$/;
  const noIdentity =
    /^missing step 3 consideration picture identity or PNG hash$/;
  const finalReasons = {
    "wrong hash": /^step 3 PNG hash differs from the driver verdict$/,
    "missing hash": noIdentity,
    "outside prefix": outsidePrefix,
    "wrong picture": /^step 3 picture does not match the final click state$/,
    "wrong step": /^missing favorable step 3 consideration after last release$/,
    "after bye":
      /^step 3 consideration was outside the release-to-bye driver records$/,
  };
  for (const variant of [
    "wrong hash",
    "missing hash",
    "outside prefix",
    "wrong picture",
    "wrong step",
    "after bye",
  ] as const) {
    await control(
      `item-10: live final consideration ${variant}`,
      "live",
      "completion",
      async (t) => {
        const considered = required(
          t.driver.find((r) => r.event === "consider" && r.step === 3),
        );
        const up = required(t.driver.filter((r) => r.kind === "up").at(-1));
        const bye = required(t.driver.find((r) => r.kind === "bye"));
        if (variant === "wrong hash") considered.png_sha256 = "wrong";
        if (variant === "missing hash") delete considered.png_sha256;
        if (variant === "outside prefix")
          considered.journal_offset = up.journal_offset;
        if (variant === "wrong picture") {
          const first = required(t.receiver.find((r) => r.event === "ready"));
          const last = required(
            t.receiver.find(
              (r) =>
                r.event === "ready" &&
                r.seq === considered.ready?.seq &&
                r.generation === considered.ready?.generation,
            ),
          );
          last.png = first.png;
          considered.png_sha256 = required(
            await t.readPicture(required(first.png)),
          ).sha256;
        }
        if (variant === "wrong step") {
          // The gate's own answer for that step, so only the step is missing.
          considered.step = 2;
          considered.verdict = "fail";
        }
        if (variant === "after bye") {
          considered.ordinal = bye.ordinal + 1;
          t.driver.splice(t.driver.indexOf(considered), 1);
          t.driver.splice(t.driver.indexOf(bye) + 1, 0, considered);
        }
      },
      variant === "missing hash" || variant === "wrong step"
        ? "unknown"
        : "fail",
      finalReasons[variant],
    );
  }
  const extraReasons = {
    "stale ready":
      /^step 3 picture was not a current ready newer than the last release in the driver prefix$/,
    "foreign run": outsidePrefix,
    rejected: /^step 3 consideration rejected the final picture$/,
    "missing identity": noIdentity,
    "after bye offset": outsidePrefix,
  };
  for (const variant of [
    "stale ready",
    "foreign run",
    "rejected",
    "missing identity",
    "after bye offset",
  ] as const) {
    await control(
      `item-10-extra: live final consideration ${variant}`,
      "live",
      "completion",
      (t) => {
        const considered = required(
          t.driver.find((r) => r.event === "consider" && r.step === 3),
        );
        if (variant === "stale ready") required(considered.ready).seq--;
        if (variant === "foreign run")
          required(considered.ready).run = "receiver-2";
        if (variant === "rejected") considered.verdict = "fail";
        if (variant === "missing identity") delete considered.ready;
        if (variant === "after bye offset")
          considered.journal_offset = required(t.receiver.at(-1)?.end_offset);
      },
      variant === "missing identity" ? "unknown" : "fail",
      extraReasons[variant],
    );
  }
  for (const variant of [
    "seq",
    "run",
    "generation",
    "stream_id",
    "duplicate",
    "missing",
    "after session",
    "second generation",
  ] as const) {
    await control(
      `item-11: live disconnect ${variant}`,
      "live",
      "reconnect",
      (t) => {
        const row = required(t.receiver.find((r) => r.reason === "disconnect"));
        const second = required(
          t.receiver.find((r) => r.event === "session" && r.generation === 2),
        );
        if (variant === "seq") row.seq = 1;
        if (variant === "run") row.run = "other";
        if (variant === "generation") row.generation = 2;
        if (variant === "stream_id") row.stream_id = second.stream_id;
        if (variant === "duplicate")
          t.receiver.splice(t.receiver.indexOf(row), 0, { ...row });
        if (variant === "missing")
          t.receiver.splice(t.receiver.indexOf(row), 1);
        if (variant === "after session") {
          t.receiver.splice(t.receiver.indexOf(row), 1);
          t.receiver.splice(t.receiver.indexOf(second) + 1, 0, row);
          row.ordinal = second.ordinal + 1;
        }
        if (variant === "second generation") {
          const last = required(
            t.receiver.filter((r) => r.event === "accepted").at(-1),
          );
          t.receiver.push({
            ...last,
            event: "invalidated",
            reason: "disconnect",
            ordinal: required(t.receiver.at(-1)).ordinal + 1,
          });
        }
      },
      variant === "missing" ? "unknown" : "fail",
      /disconnect revocation/,
    );
  }
  for (const second of [false, true]) {
    await control(
      `item-11: direct ${second ? "second" : "first"} receiver disconnect`,
      "direct",
      "reconnect",
      (t) => {
        const rows = second ? required(t.receiver2) : t.receiver;
        const last = required(
          rows.filter((r) => r.event === "accepted").at(-1),
        );
        rows.push({
          ...last,
          event: "invalidated",
          reason: "disconnect",
          ordinal: required(rows.at(-1)).ordinal + 1,
        });
      },
      "fail",
      /unexpected direct disconnect revocation/,
    );
  }
  for (const variant of [
    "missing seq",
    "physical order",
    "ordinal order",
  ] as const) {
    await control(
      `item-11-extra: live disconnect ${variant}`,
      "live",
      "reconnect",
      (t) => {
        const row = required(t.receiver.find((r) => r.reason === "disconnect"));
        const session = required(
          t.receiver.find((r) => r.event === "session" && r.generation === 2),
        );
        if (variant === "missing seq") delete row.seq;
        if (variant === "physical order") {
          t.receiver.splice(t.receiver.indexOf(row), 1);
          t.receiver.splice(t.receiver.indexOf(session) + 1, 0, row);
        }
        if (variant === "ordinal order") row.ordinal = session.ordinal + 1;
      },
      variant === "missing seq" ? "unknown" : "fail",
      /disconnect revocation/,
    );
  }
  for (const leg of legs.filter((leg) => leg !== "unarmed-peer")) {
    for (const second of leg === "live" || leg === "direct"
      ? [false, true]
      : [false]) {
      for (const variant of ["patch", "missing"] as const) {
        await control(
          `item-12: ${leg}${second ? " second stream" : ""} first encoding ${variant}`,
          leg,
          "sample-join",
          (t) => {
            const rows =
              leg === "direct" && second ? required(t.receiver2) : t.receiver;
            const accepted = required(
              rows.find(
                (r) =>
                  r.event === "accepted" &&
                  (leg !== "live" || r.generation === (second ? 2 : 1)),
              ),
            );
            const sent = required(
              t.live[second ? 1 : 0].records.find(
                (r) => r.sent?.seq === accepted.seq,
              )?.sent ?? undefined,
            );
            if (variant === "patch")
              accepted.encoding = sent.encoding = "patch";
            else {
              delete accepted.encoding;
              Reflect.deleteProperty(sent, "encoding");
            }
          },
          variant === "missing" ? "unknown" : "fail",
          /missing .* encoding|first accepted picture.*seq 1 full/,
        );
      }
    }
  }
  for (const variant of [
    "missing receiver",
    "missing host",
    "unsupported",
    "mismatch",
  ] as const) {
    await control(
      `item-12: live later picture ${variant} encoding`,
      "live",
      "sample-join",
      (t) => {
        const accepted = required(
          t.receiver.find((r) => r.event === "accepted" && r.seq === 2),
        );
        const sent = required(
          t.live[0].records.find((r) => r.sent?.seq === 2)?.sent ?? undefined,
        );
        if (variant === "missing receiver") delete accepted.encoding;
        if (variant === "missing host")
          Reflect.deleteProperty(sent, "encoding");
        if (variant === "unsupported")
          accepted.encoding = sent.encoding = "other";
        if (variant === "mismatch") sent.encoding = "full";
      },
      variant.startsWith("missing") ? "unknown" : "fail",
      /missing .* encoding|unsupported .* encoding|live send disagrees with accepted sample/,
    );
  }
  await control(
    "item-12-extra: pose first accepted full is seq 2",
    "pose",
    "sample-join",
    (t) => {
      for (const row of t.receiver) if (row.seq === 1) row.seq = 2;
      for (const row of t.host)
        if (row.event === "selected" && row.seq === 1) row.seq = 2;
      for (const row of t.live[0].records) {
        if (row.seq === 1) row.seq = 2;
        if (row.sent?.seq === 1) row.sent.seq = 2;
      }
      for (const row of t.driver) if (row.ready?.seq === 1) row.ready.seq = 2;
    },
    "fail",
    /first accepted picture.*seq 1 full/,
  );
  await control(
    "empty pose journal",
    "pose",
    "completion",
    (t) => {
      t.driver = [];
    },
    "unknown",
    /missing primary driver final record/,
  );
  await control(
    "missing second observer",
    "direct",
    "completion",
    (t) => {
      delete t.driver2;
    },
    "unknown",
    /missing second observer final record/,
  );
  await control(
    "stopped second observer",
    "direct",
    "completion",
    (t) => {
      required(t.driver2?.at(-1)).event = "stopped";
    },
    "fail",
    /second observer ended with stopped; expected complete/,
  );
  await control(
    "wrong primary count",
    "live",
    "completion",
    (t) => {
      required(t.driver.at(-1)).count = 0;
    },
    "fail",
    /primary driver count .* differs from .* sends/,
  );
  await control(
    "wrong second observer count",
    "direct",
    "completion",
    (t) => {
      required(t.driver2?.at(-1)).count = 1;
    },
    "fail",
    /second observer count .* differs from .* sends/,
  );
  await control(
    "missing driver count",
    "live",
    "completion",
    (t) => {
      delete required(t.driver.at(-1)).count;
    },
    "unknown",
    /missing primary driver final count/,
  );
  await control(
    "completed fault driver",
    "fault-submit",
    "completion",
    (t) => {
      required(t.driver.at(-1)).event = "complete";
    },
    "fail",
    /primary driver ended with complete; expected stopped/,
  );
  if (selected("read second observer journal")) {
    const leg = join(directory, "read-direct");
    const receiver2 = join(leg, "receiver-2");
    await mkdir(receiver2, { recursive: true });
    await writeFile(join(receiver2, "observations.jsonl"), "");
    const record: DriverRecord = {
      event: "complete",
      ordinal: 1,
      step: 0,
      count: 0,
    };
    const bytes = `${JSON.stringify(record)}\n`;
    await writeFile(join(receiver2, "observer-driver.jsonl"), bytes);
    const loaded = await readLeg(leg, "direct");
    if (focus)
      console.log(`loaded second observer: ${JSON.stringify(loaded.driver2)}`);
    assert.deepEqual(
      loaded.driver2,
      parseJsonl<DriverRecord>(Buffer.from(bytes)),
      "second observer journal was not loaded",
    );
    console.log("pass read second observer journal");
  }
  await control(
    "reversed callback order",
    "live",
    "track-pairs",
    (t) => {
      for (const row of t.host.filter((r) => r.event === "track_message")) {
        const received = required(
          t.host.find(
            (r) =>
              r.event === "track_received" &&
              r.source_ordinal === row.source_ordinal,
          ),
        );
        const a = t.host.indexOf(row),
          b = t.host.indexOf(received);
        [row.ordinal, received.ordinal] = [received.ordinal, row.ordinal];
        [t.host[a], t.host[b]] = [t.host[b], t.host[a]];
      }
    },
    "pass",
    /11 successful per-source pairs match the outbound sequence/,
  );
  const replacePicture = async (
    t: Transcript,
    step: number,
    world: WorldValues,
    negativeDepth = false,
  ) => {
    const expected = expectedWorld(step);
    const old = await pictures.image(expected),
      next = await pictures.image(world, negativeDepth);
    for (const r of t.receiver)
      if (r.png === old && (r.event === "draw" || r.event === "ready"))
        r.png = next;
  };
  await control(
    "stale placement",
    "live",
    "stale-placement",
    (t) =>
      replacePicture(t, 1, {
        ...expectedWorld(1),
        front: expectedWorld(0).front,
      }),
    "fail",
    /receiver .*"placement":[1-9]\d*.* mismatches/,
  );
  await control(
    "frozen camera",
    "live",
    "camera-pose",
    (t) =>
      replacePicture(t, 2, {
        ...expectedWorld(2),
        camera: expectedWorld(0).camera,
      }),
    "fail",
    /receiver .*"camera":[1-9]\d*.* mismatches/,
  );
  await control(
    "missing HUD",
    "live",
    "hud",
    (t) => replacePicture(t, 0, { ...expectedWorld(0), hud: [0, 0, 0, 255] }),
    "fail",
    /receiver .*"hud":[1-9]\d*.* mismatches/,
  );
  await control(
    "swapped layer association",
    "live",
    "layer-association",
    (t) =>
      replacePicture(t, 1, { ...expectedWorld(1), hud: expectedWorld(0).hud }),
    "fail",
    /receiver .*"association":[1-9]\d*.* mismatches/,
  );
  await control(
    "wrong depth order",
    "live",
    "depth-order",
    (t) => replacePicture(t, 0, expectedWorld(0), true),
    "fail",
    /receiver .*"depth":[1-9]\d*.* mismatches/,
  );
  await control(
    "lost click",
    "live",
    "recipients",
    (t) => {
      const row = required(t.host.find((r) => r.event === "pick"));
      t.host.splice(t.host.indexOf(row), 1);
    },
    "fail",
    /expected 3 collision presses, got 2/,
  );
  await control(
    "sole-rule: click reaches the wrong object",
    "live",
    "recipients",
    (t) => {
      required(
        t.host.filter((r) => r.event === "pick" && r.pressed)[1],
      ).recipient = "front";
    },
    "fail",
    /^collision order front,front,front$/,
  );
  await control(
    "duplicate click",
    "live",
    "one-transition-per-press",
    (t) => {
      const row = required(t.host.find((r) => r.event === "pick"));
      t.host.splice(t.host.indexOf(row), 0, { ...row });
    },
    "fail",
    /expected 3 presses and 3 transitions, got 4 and 3/,
  );
  await control(
    "center-stuck preserves recipients",
    "live",
    "outbound-coordinates",
    (t) => {
      for (const r of t.driver)
        if (r.position?.[0] === 340) r.position = [320, 180];
    },
    "fail",
    /outbound observation 7 at 320,180, expected 340,180 within 0.5 px/,
  );
  for (const leg of [
    "fault-submit",
    "fault-malformed",
    "fault-disconnect",
  ] as const)
    await control(
      `input after ${leg}`,
      leg,
      "no-input-after-fault",
      (t) => {
        const stopped = required(t.driver.find((r) => r.event === "stopped"));
        t.driver.push({
          ...stopped,
          event: "send",
          kind: "hello",
          seq: 0,
          epoch: 19,
          step: 0,
          ordinal: stopped.ordinal + 1,
        });
      },
      "fail",
      /payload 0 sent after observed terminal invalidation/,
    );
  function reusePaused(t: Transcript, kind: "move" | "down"): void {
    const paused = required(t.driver.find((r) => r.event === "paused"));
    const send = required(
      t.driver.find(
        (r) =>
          r.event === "send" && r.kind === kind && r.ordinal > paused.ordinal,
      ),
    );
    send.ready = paused.ready;
    send.journal_offset = paused.journal_offset;
  }
  await control(
    "queued repeat from before refusal",
    "invalid-camera",
    "recovery",
    (t) => reusePaused(t, "down"),
    "fail",
    /resumed press used a sample from before fresh registration/,
  );
  await control(
    "gesture licensed by pre-pause picture",
    "invalid-camera",
    "pause-single-use",
    (t) => reusePaused(t, "move"),
    "fail",
    /resumed payload 4 reused a pre-pause\/resume picture/,
  );
  await control(
    "relay CLOSE before host end",
    "late-ack-close",
    "late-ack",
    (t) => {
      required(t.relay?.find((r) => r.relay_made)).t_us = 0;
    },
    "fail",
    /relay-made CLOSE preceded host end/,
  );
  await control(
    "relay changed ACK",
    "late-ack-close",
    "late-ack",
    (t) => {
      required(
        t.relay?.find(
          (r) =>
            r.side === "forwarded" && r.seq === 2 && r.stage === "submitted",
        ),
      ).sha256 = "changed";
    },
    "fail",
    /relay changed or reordered the late submitted ACK/,
  );
  await control(
    "direct missing second full",
    "direct",
    "reconnect",
    (t) => {
      t.receiver2 = required(t.receiver2).filter((r) => r.event !== "accepted");
    },
    "fail",
    /second receiver did not accept a fresh full first/,
  );
  await control(
    "sole-rule: reconnect shows an earlier state",
    "direct",
    "reconnect",
    (t) => {
      const selected = required(
        t.host.find(
          (r) => r.event === "selected" && r.stream_id === "stream-2",
        ),
      );
      const sample = required(
        t.host.find((r) => r.event === "sample" && r.frame === selected.frame),
      );
      selected.version = sample.version = 1;
    },
    "fail",
    /^second receiver did not present the fresh full of the last state$/,
  );
  await control(
    "selection frame disagrees with acceptance",
    "live",
    "sample-join",
    (t) => {
      required(t.host.find((r) => r.event === "selected")).frame = 999;
    },
    "fail",
    /selection and acceptance disagree on session\/frame/,
  );
  await control(
    "missing sample join",
    "live",
    "sample-join",
    (t) => {
      const sample = required(t.host.find((r) => r.event === "sample"));
      t.host.splice(t.host.indexOf(sample), 1);
    },
    "unknown",
    /missing sample .* for /,
  );
  await control(
    "missing closure",
    "live",
    "closure",
    (t) => {
      const row = required(t.host.find((r) => r.event === "closed"));
      t.host.splice(t.host.indexOf(row), 1);
    },
    "unknown",
    /missing gesture closure or release ingress/,
  );
  await control(
    "sole-rule: closure barrier not flushed",
    "live",
    "closure",
    (t) => {
      required(t.host.find((r) => r.event === "closed")).flushed = false;
    },
    "fail",
    /^failed closure barrier at ordinal \d+$/,
  );
  await control(
    "equal sample and delivery frames",
    "delay",
    "delay",
    (t) => {
      for (const c of t.live)
        for (const r of c.records)
          if (r.sent) r.sent.delivery_frame = r.sent.sample_frame;
    },
    "fail",
    /all delivery and sample frames are equal/,
  );
  await control(
    "sole-rule: delayed picture mixes layers",
    "delay",
    "delay",
    async (t) => {
      required(t.receiver.find((r) => r.event === "ready")).png =
        await pictures.image({
          ...expectedWorld(-1),
          hud: expectedWorld(0).hud,
        });
    },
    "fail",
    /^delayed picture mixes old and new layers$/,
  );
  await control(
    "sole-rule: no newer world before the delayed delivery",
    "delay",
    "delay",
    (t) => {
      // The first picture goes out before the next sample: none intervenes.
      const sending = required(
        t.live[0].records.find((r) => r.sent?.seq === 1),
      );
      const sent = required(sending.sent ?? undefined);
      sending.frame = sent.delivery_frame = required(sent.sample_frame) + 1;
    },
    "unknown",
    /^no differently posed and colored intervening sample before delayed delivery$/,
  );
  await control(
    "late ACK without unresolved",
    "late-ack-close",
    "late-ack",
    (t) => {
      t.receiver = t.receiver.filter((r) => r.event !== "submit_unresolved");
      // The driver stops at the revocation, which here names no failed picture:
      // a submitted ACK for one would contradict the relay.
      required(t.driver.find((r) => r.event === "stopped")).reason =
        "disconnect";
      delete required(
        t.receiver.find(
          (r) => r.event === "invalidated" && r.reason === "disconnect",
        ),
      ).failed_seq;
    },
    "unknown",
    /missing receiver submitted\/unresolved outcome/,
  );
  await control(
    "late ACK receiver-first close",
    "late-ack-close",
    "late-ack",
    (t) => {
      t.live[0].records.unshift({
        event: "close",
        frame: 0,
        t_us: 0,
        closed_by: "receiver",
      });
    },
    "fail",
    /receiver closed first in host journal/,
  );
  await control(
    "sole-rule: late ACK credited",
    "late-ack-close",
    "late-ack",
    (t) => {
      required(
        t.live[0].records.find((r) => r.ignored === "closing"),
      ).credited = true;
    },
    "fail",
    /^late submitted ACK granted credit or was not ignored as closing$/,
  );
  await control(
    "late ACK decided only by closed_by",
    "late-ack-end",
    "late-ack",
    (t) => {
      t.live[0].records = t.live[0].records.filter((r) => r.event !== "end");
      required(t.live[0].records.find((r) => r.event === "close")).closed_by =
        "host";
      required(t.live[0].summaryClose).closedBy = "host";
    },
    "unknown",
    /no host end event proving host-first close/,
  );
  const endRead = (t: Transcript) =>
    required(t.receiver.find((r) => r.event === "end_read"));
  const beforeRevocation = (t: Transcript, row: ReceiverRecord) => {
    const revoked = t.receiver.map((r) => r.event).lastIndexOf("invalidated");
    t.receiver.splice(revoked, 0, row);
    t.receiver.forEach((r, i) => {
      r.ordinal = i + 1;
    });
  };
  await control(
    "ready after end read",
    "late-ack-end",
    "late-ack",
    (t) => beforeRevocation(t, { ...endRead(t), event: "ready" }),
    "fail",
    /ready .* published after end read/,
  );
  await control(
    "sweep-receiver-end: end read omits pending picture seq",
    "late-ack-end",
    "late-ack",
    (t) => {
      delete endRead(t).seq;
    },
    "unknown",
    /missing pending picture seq on end read/,
  );
  await control(
    "end read of another connection",
    "late-ack-end",
    "late-ack",
    (t) => {
      const row = endRead(t);
      delete row.seq;
      row.generation = 9;
    },
    "fail",
    /end read does not identify the pending picture's connection/,
  );
  await control(
    "drained late send without a journaled end read",
    "late-ack-end",
    "late-ack",
    (t) => {
      t.receiver = t.receiver.filter((r) => r.event !== "end_read");
      for (const r of t.receiver)
        if (r.event === "invalidated" && r.reason === "end")
          r.reason = "disconnect";
      required(t.driver.find((r) => r.event === "stopped")).reason =
        "disconnect";
    },
    "unknown",
    /missing journaled end read/,
  );
  await control(
    "late picture revoked twice",
    "late-ack-end",
    "late-ack",
    (t) =>
      beforeRevocation(t, {
        ...endRead(t),
        event: "invalidated",
        reason: "end",
      }),
    "fail",
    /late picture needs one revocation with reason end, got end, end/,
  );
  // `edit` changes receiver rows before their ends are measured.
  const closeAfterRead = (t: Transcript, reason: string, edit?: () => void) => {
    const unresolved = required(
      t.receiver.find((r) => r.event === "submit_unresolved"),
    );
    // The end is read from a packet, so while the socket is open: a poll with
    // packets and bytes still queued, the read, then the poll that found the
    // socket closed.
    const closed = required(
      t.receiver.find((r) => r.event === "submit_race_poll"),
    );
    const { socket_state: _, ...picture } = unresolved;
    // Nothing is sent after the wait, so the open socket still queues the same
    // bytes. A closed one reports none.
    const { buffered } = required(
      t.receiver.find((r) => r.event === "submit_waiting"),
    );
    t.receiver.splice(
      t.receiver.indexOf(closed),
      0,
      {
        ...closed,
        // Over before the next poll began, as two iterations' polls are.
        returned_us: closed.entered_us,
        open: true,
        packets: 1,
        buffered_before: buffered,
        buffered_after: buffered,
      },
      { ...picture, event: "end_read", observer_us: closed.observer_us },
    );
    closed.buffered_before = buffered;
    unresolved.buffered = 0;
    // The revocation's reason changes its length, so set it before the ends.
    for (const r of t.receiver)
      if (r.event === "invalidated" && r.seq === unresolved.seq)
        r.reason = reason;
    edit?.();
    // Number the rows and place their ends as the journal would.
    const moved = new Map<number, number>();
    let end = 0;
    t.receiver.forEach((r, i) => {
      const before = required(r.end_offset);
      r.ordinal = i + 1;
      delete r.end_offset;
      end += Buffer.byteLength(`${JSON.stringify(r)}\n`);
      r.end_offset = end;
      moved.set(before, end);
    });
    for (const r of t.driver)
      r.journal_offset = required(moved.get(required(r.journal_offset)));
    // The driver stops at the first terminal row it reads.
    required(t.driver.find((r) => r.event === "stopped")).reason = "end_read";
  };
  await control(
    "CLOSE leg that read the end first",
    "late-ack-close",
    "late-ack",
    (t) => closeAfterRead(t, "end"),
    "pass",
    /host end preceded the unresolved late submitted ACK; closing ACK ignored with no credit or readiness/,
  );
  await control(
    "sweep-receiver-end: CLOSE read has no pending seq",
    "late-ack-close",
    "late-ack",
    (t) => {
      closeAfterRead(t, "end", () => {
        delete endRead(t).seq;
      });
    },
    "unknown",
    /missing pending picture seq on end read/,
  );
  await control(
    "CLOSE leg with a reason that contradicts its order",
    "late-ack-close",
    "late-ack",
    (t) => closeAfterRead(t, "disconnect"),
    "fail",
    /late picture needs one revocation with reason end, got disconnect/,
  );
  await control(
    "input after end read",
    "fault-disconnect",
    "no-input-after-fault",
    (t) => {
      const last = required(t.receiver.at(-1));
      const row: ReceiverRecord = {
        ...last,
        event: "end_read",
        reason: undefined,
      };
      t.receiver[t.receiver.length - 1] = row;
      t.driver.unshift({
        event: "send",
        ordinal: 0,
        kind: "hello",
        seq: 0,
        epoch: 1,
        step: 0,
        run: row.run,
        journal_offset: row.end_offset,
      });
    },
    "fail",
    /payload 0 sent after observed terminal invalidation/,
  );
  await control(
    "late picture revoked for another reason",
    "late-ack-end",
    "late-ack",
    (t) => {
      for (const r of t.receiver)
        if (r.event === "invalidated" && r.reason === "end")
          r.reason = "disconnect";
    },
    "fail",
    /late picture needs one revocation with reason end, got disconnect/,
  );
  // A send that drained: the receiver records it, then the poll that saw the
  // open socket with nothing left.
  const drainedCloseSend = (t: Transcript) => {
    const at = t.receiver.findIndex((r) => r.event === "submit_race_poll");
    const poll = required(t.receiver[at]);
    const outcome = required(t.receiver[at + 1]);
    t.receiver.splice(
      at,
      2,
      {
        ...outcome,
        event: "ack_sent",
        stage: "submitted",
        sent_us: poll.observer_us,
        ordinal: poll.ordinal,
        observer_us: poll.observer_us,
        end_offset: poll.end_offset,
      },
      {
        ...poll,
        open: true,
        buffered_after: 0,
        ordinal: outcome.ordinal,
        observer_us: outcome.observer_us,
        end_offset: outcome.end_offset,
      },
    );
    // A drained send is not a fault: the driver stops at the revocation.
    required(t.driver.find((r) => r.event === "stopped")).reason = "disconnect";
  };
  await control(
    "CLOSE leg that only shows a drained send",
    "late-ack-close",
    "late-ack",
    (t) => {
      drainedCloseSend(t);
    },
    "unknown",
    /late ACK was journaled as submitted; no unresolved send with a host-ignored ACK/,
  );
  const only = (t: Transcript, event: string) =>
    required(t.receiver.find((r) => r.event === event));
  for (const [label, change] of [
    [
      "closed",
      (poll: ReceiverRecord) => {
        poll.open = false;
      },
    ],
    [
      "with bytes still buffered",
      (poll: ReceiverRecord) => {
        poll.buffered_after = 104;
      },
    ],
  ] as const)
    await control(
      `drained late send whose final poll is ${label}`,
      "late-ack-end",
      "late-ack",
      (t) => change(only(t, "submit_race_poll")),
      "fail",
      /submitted ACK has no drained final poll/,
    );
  await control(
    "unresolved late send on an open socket with no end read",
    "late-ack-close",
    "late-ack",
    (t) => {
      only(t, "submit_unresolved").socket_state = 1;
    },
    "fail",
    /unresolved send on an open socket needs an earlier end read/,
  );
  for (const leg of ["late-ack-close", "late-ack-end"] as const)
    await control(
      `${leg} without its replay poll`,
      leg,
      "late-ack",
      (t) => {
        t.receiver = t.receiver.filter((r) => r.event !== "submit_race_poll");
        t.receiver.forEach((r, i) => {
          r.ordinal = i + 1;
        });
      },
      "unknown",
      /missing replay submit poll/,
    );
  for (const [leg, event] of [
    ["late-ack-end", "end_read"],
    ["late-ack-close", "submit_unresolved"],
  ] as const) {
    await control(
      `${leg} ${event} without its time`,
      leg,
      "late-ack",
      (t) => {
        delete (only(t, event) as Partial<ReceiverRecord>).observer_us;
      },
      "unknown",
      new RegExp(`missing observer_us on late ${event}`),
    );
    await control(
      `${leg} ${event} stamped before the row it follows`,
      leg,
      "late-ack",
      (t) => {
        const row = only(t, event);
        row.observer_us =
          required(t.receiver[t.receiver.indexOf(row) - 1]).observer_us - 1;
      },
      "fail",
      new RegExp(`late ${event} observer_us decreased`),
    );
  }
  await control(
    "queued send drained by a poll after the end was read",
    "late-ack-end",
    "late-ack",
    (t) => {
      const poll = only(t, "submit_race_poll");
      const read = only(t, "end_read");
      const sent = required(
        t.receiver.find(
          (r) =>
            r.event === "ack_sent" &&
            r.stage === "submitted" &&
            r.seq === poll.seq,
        ),
      );
      // The first poll delivers end with the send still queued; the next one
      // drains what the first left.
      const rows = [
        {
          ...poll,
          returned_us: poll.entered_us,
          buffered_after: 104,
          packets: 1,
        },
        { ...read },
        { ...sent },
        { ...poll, buffered_before: 104, packets: 0 },
      ];
      const at = t.receiver.indexOf(sent);
      const slots = [sent, poll, read, read];
      for (const [i, row] of rows.entries()) {
        row.observer_us = required(slots[i]).observer_us;
        row.end_offset = required(slots[i]).end_offset;
      }
      t.receiver.splice(at, 3, ...rows);
      t.receiver.forEach((r, i) => {
        r.ordinal = i + 1;
      });
    },
    "pass",
    /host end preceded the drained late submitted ACK; ignored with no credit, no readiness after end was read/,
  );
  // The self-test copy shares the loaded live reference, so each control that
  // changes it takes its own.
  const ownReference = (t: Transcript) => {
    t.relayedLive = copy(required(t.relayedLive));
    return t.relayedLive;
  };
  // Each break leaves every compared picture and its joined state intact.
  for (const [label, change, reason] of [
    [
      "driver count",
      (live: Transcript) => {
        required(live.driver.at(-1)).count = 99;
      },
      /completion fail: primary driver count 99 differs/,
    ],
    [
      "host png frame",
      (live: Transcript) => {
        required(live.host.find((r) => r.event === "png")).frame = undefined;
      },
      /host-png unknown: /,
    ],
    [
      "applied stage",
      (live: Transcript) => {
        live.receiver.splice(
          live.receiver.indexOf(
            required(
              live.receiver.find(
                (r) => r.event === "ack_sent" && r.stage === "applied",
              ),
            ),
          ),
          1,
        );
      },
      /receiver-stages unknown: /,
    ],
    [
      "capture close",
      (live: Transcript) => {
        const connection = required(live.live[0]);
        connection.records = connection.records.filter(
          (r) => r.event !== "close",
        );
      },
      /live-close unknown: /,
    ],
  ] as const)
    await control(
      `sweep-reference-proof: live reference ${label}`,
      "direct",
      "direct-matches-live",
      (t) => change(ownReference(t)),
      "unknown",
      new RegExp(`^live reference does not pass: .*${reason.source}`),
    );
  await control(
    "sweep-reference-proof-positive: intact live reference, each picture loaded once",
    "direct",
    "direct-matches-live",
    (t) => {
      const live = ownReference(t),
        load = live.readPicture,
        loaded = new Set<string>();
      // A second load would judge bytes the comparison never saw.
      live.readPicture = async (path) => {
        if (loaded.has(path)) return undefined;
        loaded.add(path);
        return load(path);
      };
    },
    "pass",
    /byte-identical/,
  );
  await control(
    "sweep-reference-proof: missing live reference",
    "direct",
    "direct-matches-live",
    (t) => {
      t.relayedLive = undefined;
    },
    "unknown",
    /^missing sibling live leg for direct equivalence$/,
  );
  await control(
    "sweep-reference-proof: comparison failure keeps its reason",
    "direct",
    "direct-matches-live",
    (t) => {
      required(ownReference(t).driver.at(-1)).count = 99;
      const pictures = t.host.filter((r) => r.event === "png");
      required(pictures[0]).path = required(pictures.at(-1)).path;
    },
    "fail",
    /^host direct state \d+ does not match the model$/,
  );
  await borderCases(pictures, scores);
  await receiverFolderCases(baseline, directory);
  console.log(`${legs.length} legitimate legs and ${controls} controls passed`);
  await judgeCases(baseline, pictures, scores);
  return pictures;
}

/** Controls for the late-ACK socket history and the relayed acknowledgements. */
async function ackRuleControls(
  baseline: Map<Leg, Transcript>,
  scores: PictureScoreCache,
): Promise<number> {
  let passed = 0;
  async function control(
    label: string,
    leg: Leg,
    name: string,
    change: (t: Transcript) => void,
    verdict: Verdict,
    reason: RegExp,
    { overall = verdict } = {},
  ): Promise<void> {
    if (!selected(`acks: ${label}`)) return;
    await focusedCheck(`acks: ${label}`, async () => {
      const transcript = copy(required(baseline.get(leg)));
      change(transcript);
      const report = await checkLeg(leg, transcript, scores);
      const checked = report.checks.find((c) => c.name === name);
      assert.deepEqual(
        [checked?.verdict, report.verdict],
        [verdict, overall],
        `${label}: ${JSON.stringify(report.checks.filter((c) => c.verdict !== "pass"))}`,
      );
      assert.match(
        required(checked).reason,
        reason,
        `${label}: ${checked?.reason}`,
      );
      passed++;
      console.log(`${verdict} acks: ${label} -> ${name}: ${checked?.reason}`);
    });
  }
  const only = (t: Transcript, event: string) =>
    required(t.receiver.find((r) => r.event === event));
  // Number the rows and place their ends as the journal would, and keep the
  // driver's offsets on the rows they named.
  const rewrite = (t: Transcript, edit: () => void) => {
    const before = new Map(t.receiver.map((r) => [required(r.end_offset), r]));
    edit();
    let end = 0;
    t.receiver.forEach((r, i) => {
      r.ordinal = i + 1;
      delete r.end_offset;
      end += Buffer.byteLength(`${JSON.stringify(r)}\n`);
      r.end_offset = end;
    });
    for (const r of t.driver)
      r.journal_offset = required(
        before.get(required(r.journal_offset))?.end_offset,
      );
  };
  /** Adds a row, stamped like the row it then precedes or else follows. */
  const insert = (t: Transcript, at: number, row: ReceiverRecord) => {
    const next = required(t.receiver[at] ?? t.receiver[at - 1]);
    rewrite(t, () => {
      t.receiver.splice(at, 0, {
        ...row,
        observer_us: next.observer_us,
        end_offset: undefined,
      });
    });
  };
  // A poll that left the queued send where it was, over before the leg's own
  // poll began.
  const pendingPoll = (t: Transcript): ReceiverRecord => {
    const buffered = required(only(t, "submit_waiting").buffered);
    const poll = only(t, "submit_race_poll");
    return {
      ...poll,
      returned_us: poll.entered_us,
      open: true,
      packets: 0,
      buffered_before: buffered,
      buffered_after: buffered,
    };
  };
  // Before the outcome: a pending poll, then what the leg itself recorded.
  const pending = (t: Transcript, change: Partial<ReceiverRecord> = {}) =>
    insert(t, t.receiver.findIndex((r) => r.event === "submit_waiting") + 1, {
      ...pendingPoll(t),
      ...change,
    });
  const endRow = (t: Transcript): ReceiverRecord => {
    const { socket_state: _, ...picture } = only(t, "submit_unresolved");
    return { ...picture, event: "end_read" };
  };
  const revokedFor = (t: Transcript, reason: string) => {
    for (const r of t.receiver)
      if (r.event === "invalidated" && r.seq === 2) r.reason = reason;
  };
  // The CLOSE leg whose send stayed queued on the open socket after the end.
  const openUnresolved = (t: Transcript, buffered: unknown, packets = 1) => {
    // The poll whose drain reads the end holds its packet.
    const held = { ...pendingPoll(t), packets };
    const read = endRow(t);
    rewrite(t, () => {
      const at = t.receiver.findIndex((r) => r.event === "submit_race_poll");
      const unresolved = required(t.receiver[at + 1]);
      Object.assign(unresolved, { socket_state: 1, buffered });
      t.receiver.splice(at, 1, held, {
        ...read,
        observer_us: held.observer_us,
        end_offset: undefined,
      });
      for (const r of t.receiver)
        if (r.event === "invalidated" && r.seq === unresolved.seq)
          r.reason = "end";
    });
    required(t.driver.find((r) => r.event === "stopped")).reason = "end_read";
  };
  for (const [leg, reason] of [
    ["late-ack-end", /host end preceded the drained late submitted ACK/],
    ["late-ack-close", /host end preceded the unresolved late submitted ACK/],
  ] as const) {
    await control(
      `${leg} with a pending poll`,
      leg,
      "late-ack",
      (t) => pending(t),
      "pass",
      reason,
    );
    await control(
      `${leg} poll of a closed socket before the final poll`,
      leg,
      "late-ack",
      (t) => pending(t, { open: false }),
      "fail",
      /late poll found the socket closed before the final poll/,
    );
  }
  await control(
    "drained send after a poll of a closed socket",
    "late-ack-close",
    "late-ack",
    (t) => {
      const row = only(t, "submit_unresolved");
      Object.assign(row, { event: "ack_sent", stage: "submitted" });
      row.sent_us = row.observer_us;
      required(t.driver.find((r) => r.event === "stopped")).reason =
        "disconnect";
    },
    "fail",
    /submitted ACK followed a poll that found the socket closed/,
  );
  for (const [label, buffered_after] of [
    ["no bytes", 0],
    ["bytes below zero", -1],
  ] as const)
    await control(
      `open poll with ${label} before an unresolved send`,
      "late-ack-close",
      "late-ack",
      (t) => pending(t, { buffered_after }),
      "fail",
      /late poll left no bytes before an unresolved send/,
    );
  await control(
    "unresolved send on an open socket with bytes left",
    "late-ack-close",
    "late-ack",
    (t) => openUnresolved(t, 104),
    "pass",
    /host end preceded the unresolved late submitted ACK/,
  );
  await control(
    "unresolved send on an open socket with no bytes left",
    "late-ack-close",
    "late-ack",
    (t) => openUnresolved(t, 0),
    "fail",
    /unresolved send on an open socket had no bytes left/,
  );
  for (const buffered of [undefined, null, "104"])
    await control(
      `unresolved send on an open socket with bytes ${JSON.stringify(buffered)}`,
      "late-ack-close",
      "late-ack",
      (t) => openUnresolved(t, buffered),
      "unknown",
      /missing unresolved send buffered bytes/,
    );
  await control(
    "end-only leg with an unresolved send and no bytes left",
    "late-ack-end",
    "late-ack",
    (t) => {
      const held = { ...pendingPoll(t), packets: 1 };
      rewrite(t, () => {
        const at = t.receiver.findIndex(
          (r) =>
            r.event === "ack_sent" && r.stage === "submitted" && r.seq === 2,
        );
        const sent = required(t.receiver[at]);
        const read = only(t, "end_read");
        // The receiver reads the end, then gives the send up.
        const { stage: _, sent_us: __, ...picture } = sent;
        t.receiver.splice(
          at,
          3,
          { ...held, observer_us: sent.observer_us, end_offset: undefined },
          { ...read, observer_us: sent.observer_us, end_offset: undefined },
          {
            ...picture,
            event: "submit_unresolved",
            socket_state: 1,
            buffered: 0,
            observer_us: read.observer_us,
          },
        );
      });
      required(t.driver.find((r) => r.event === "stopped")).reason = "end_read";
    },
    "fail",
    /unresolved send on an open socket had no bytes left/,
  );
  // Rows the receiver cannot write once its socket has closed.
  await control(
    "end read after the unresolved send",
    "late-ack-close",
    "receiver-revoke",
    (t) => insert(t, t.receiver.length, endRow(t)),
    "fail",
    /end read after the receiver's socket had closed/,
  );
  await control(
    "end read after the poll of a closed socket",
    "late-ack-close",
    "receiver-revoke",
    (t) => {
      insert(
        t,
        t.receiver.findIndex((r) => r.event === "submit_unresolved"),
        endRow(t),
      );
      revokedFor(t, "end");
      required(t.driver.find((r) => r.event === "stopped")).reason = "end_read";
    },
    "fail",
    /end read after the receiver's socket had closed/,
  );
  await control(
    "ready after end read outside the late-ACK legs",
    "live",
    "receiver-revoke",
    (t) => {
      const at = t.receiver.map((r) => r.event).lastIndexOf("ready");
      const { png: _, ...picture } = required(t.receiver[at]);
      insert(t, at, { ...picture, event: "end_read" });
    },
    "fail",
    /ready published after the end was read on its connection/,
  );

  // Relayed ACKs against the receiver's sends and the host's records.
  const relay = (t: Transcript) => required(t.relay);
  const numbered = (t: Transcript, rows: RelayRecord[]) => {
    t.relay = rows.map((r, i) => ({ ...r, ordinal: i + 1 }));
  };
  const isAck = (row: RelayRecord, seq: number, stage?: string) =>
    row.direction === "receiver-to-host" &&
    row.seq === seq &&
    (stage === undefined ? row.stage !== undefined : row.stage === stage);
  // Every row of a picture's ACKs on the first stream the relay read.
  const ackRows = (t: Transcript, seq: number, stage?: string) => {
    const stream = required(relay(t).find((r) => r.stage)).stream_id;
    const rows = relay(t).filter(
      (r) => isAck(r, seq, stage) && r.stream_id === stream,
    );
    assert(rows.length);
    return rows;
  };
  const drop = (t: Transcript, rows: RelayRecord[]) =>
    numbered(
      t,
      relay(t).filter((r) => !rows.includes(r)),
    );
  await control(
    "a submitted ACK removed from between the relayed ones",
    "late-ack-end",
    "relay-leg",
    (t) => drop(t, ackRows(t, 1, "submitted")),
    "unknown",
    /^missing relayed ACK before \S+:2 received$/,
  );
  await control(
    "every relayed ACK removed",
    "fault-submit",
    "relay-leg",
    (t) =>
      drop(
        t,
        relay(t).filter((r) => r.stage !== undefined),
      ),
    "unknown",
    /^missing forwarded relay ACK for host ACK \S+:1 received$/,
  );
  await control(
    "every relayed ACK of one picture removed",
    "live",
    "relay-leg",
    (t) => drop(t, ackRows(t, 1)),
    "unknown",
    /^missing relayed ACK before /,
  );
  await control(
    "the last host ACK without a relayed one",
    "fault-none",
    "relay-leg",
    (t) => {
      const last = required(
        relay(t)
          .filter((r) => r.stage === "submitted")
          .at(-1),
      );
      drop(t, ackRows(t, required(last.seq), "submitted"));
    },
    "unknown",
    /^missing forwarded relay ACK for host ACK \S+ submitted$/,
  );
  // The same tail with no host record of it is what a send the relay never
  // read leaves.
  await control(
    "an unread last ACK the host did not record",
    "fault-none",
    "relay-leg",
    (t) => {
      const last = required(
        relay(t)
          .filter((r) => r.stage === "submitted")
          .at(-1),
      );
      drop(t, ackRows(t, required(last.seq), "submitted"));
      for (const connection of t.live)
        connection.records = connection.records.filter(
          (r) =>
            !(
              r.event === "ack" &&
              r.stream_id === last.stream_id &&
              r.seq === last.seq &&
              r.stage === "submitted"
            ),
        );
    },
    "pass",
    /^relay stream and fault markers belong to the leg$/,
  );
  // Adds rows to the relay journal ahead of the row now at `at`.
  const place = (t: Transcript, at: number, rows: RelayRecord[]) =>
    numbered(t, [...relay(t).slice(0, at), ...rows, ...relay(t).slice(at)]);
  const doubled = (t: Transcript, change: Partial<RelayRecord> = {}) => {
    const rows = ackRows(t, 1, "submitted");
    const at = relay(t).indexOf(required(rows.at(-1))) + 1;
    place(
      t,
      at,
      rows.map((r) => ({ ...r, ...change })),
    );
  };
  await control(
    "a relayed submitted ACK doubled",
    "fault-submit",
    "relay-leg",
    (t) => doubled(t),
    "fail",
    /^relayed ACK repeated or out of order \S+:1 submitted$/,
  );
  await control(
    "a relayed submitted ACK ahead of the received one",
    "late-ack-end",
    "relay-leg",
    (t) => {
      const moved = ackRows(t, 1, "submitted");
      const first = required(ackRows(t, 1, "received")[0]);
      const rest = relay(t).filter((r) => !moved.includes(r));
      const at = rest.indexOf(first);
      numbered(t, rest);
      place(
        t,
        at,
        moved.map((r) => ({ ...r, t_us: first.t_us })),
      );
    },
    "fail",
    /^relayed ACK repeated or out of order /,
  );
  // An ACK whose number or stage is unusable is not placed against the others.
  const uncoercible = { toString: null };
  for (const field of ["seq", "stage"] as const)
    await control(
      `a doubled ACK with an unusable ${field}`,
      "fault-submit",
      "relay-leg",
      (t) => doubled(t, { [field]: uncoercible as never }),
      "unknown",
      /^missing ACK relay frame identity$/,
    );
  // The failed send's picture, with the send then journaled as unresolved.
  const unresolved = (t: Transcript) => {
    const at = t.receiver.findIndex(
      (r) => r.event === "invalidated" && r.failed_seq === 2,
    );
    const draw = required(
      t.receiver.find((r) => r.event === "draw" && r.seq === 2),
    );
    const { png: _, ...picture } = draw;
    insert(t, at, { ...picture, event: "submit_unresolved", socket_state: 2 });
    // The driver stops at the first row that ends the picture.
    required(t.driver.find((r) => r.event === "stopped")).reason =
      "submit_unresolved";
  };
  const readSubmitted = (t: Transcript) => {
    const rows = ackRows(t, 2, "applied");
    const at = relay(t).indexOf(required(rows.at(-1))) + 1;
    place(
      t,
      at,
      rows.map((r) => ({
        ...r,
        stage: "submitted" as const,
        sha256: "ack-submitted-2",
      })),
    );
  };
  await control(
    "the relay reading the ACK whose send failed, journaled unresolved",
    "fault-submit",
    "no-input-after-fault",
    (t) => {
      unresolved(t);
      readSubmitted(t);
    },
    "fail",
    /^relay read the submitted ACK whose send failed$/,
  );
  await control(
    "a numeric draw failure detail",
    "fault-draw",
    "no-input-after-fault",
    (t) =>
      Object.assign(
        required(t.receiver.filter((r) => r.event === "invalidated").at(-1)),
        { detail: 1 },
      ),
    "unknown",
    /^missing draw failure detail$/,
  );

  // Relay rows under a name the relay does not write, on the receiver's CLOSE.
  // The builder's late-ACK journals do not carry that frame.
  const closePair = (t: Transcript, at?: number) => {
    const last = required(relay(t).at(-1));
    const row: RelayRecord = {
      event: "frame",
      ordinal: 0,
      t_us: at ?? required(last.t_us) + 1,
      direction: "receiver-to-host",
      opcode: 8,
      close_code: 1000,
      length: 2,
      sha256: "receiver-close",
    };
    place(t, relay(t).length, [
      { ...row, side: "received" },
      { ...row, side: "forwarded" },
    ]);
    return relay(t).slice(-2);
  };
  const withConnections = (t: Transcript) => {
    for (const row of relay(t))
      if (row.event === "frame") {
        row.connection = 1;
        if (row.side === "forwarded") row.sent_us = row.t_us;
      }
  };
  const unnamed = /^unknown relay event name$/;
  for (const leg of ["late-ack-end", "late-ack-close"] as const) {
    await control(
      `${leg} CLOSE row under an unknown name with no time`,
      leg,
      "relay-pair",
      (t) => {
        Object.assign(required(closePair(t)[1]), { event: "fram", t_us: "1" });
      },
      "unknown",
      unnamed,
    );
    await control(
      `${leg} CLOSE row under an unknown name`,
      leg,
      "relay-pair",
      (t) => {
        Object.assign(required(closePair(t)[1]), { event: "fram" });
      },
      "unknown",
      unnamed,
    );
    await control(
      `${leg} numbered CLOSE pair under an unknown name`,
      leg,
      "relay-pair",
      (t) => {
        closePair(t);
        withConnections(t);
        for (const row of relay(t).slice(-2))
          Object.assign(row, { event: "fram", t_us: "1" });
      },
      "unknown",
      unnamed,
    );
    await control(
      `${leg} numbered CLOSE pair`,
      leg,
      "relay-pair",
      (t) => {
        closePair(t);
        withConnections(t);
      },
      "pass",
      /relay frames pair/,
    );
    await control(
      `${leg} CLOSE before a numeric host end`,
      leg,
      "late-ack",
      (t) => {
        const end = required(
          t.live[0].records.find((r) => r.event === "end")?.t_us,
        );
        closePair(t, end - 1);
      },
      "fail",
      /^receiver initiated close before host end$/,
    );
  }
  await control(
    "a relay event that cannot become text",
    "late-ack-end",
    "relay-pair",
    (t) => {
      Object.assign(required(closePair(t)[1]), { event: uncoercible });
    },
    "unknown",
    unnamed,
  );
  // An undelivered row is read without its ordinal, which journal-ordinals
  // answers for: the changed frame stays the one the fault marker explains.
  await control(
    "the undelivered malformed frame without its ordinal",
    "fault-malformed",
    "relay-pair",
    (t) => {
      withConnections(t);
      const row = required(
        relay(t).find(
          (r) =>
            r.side === "forwarded" && r.record === "transaction" && r.seq === 2,
        ),
      );
      delete row.side;
      delete row.sent_us;
      Object.assign(row, {
        event: "undelivered",
        ordinal: undefined,
        error: "BrokenPipeError",
        failed_us: row.t_us,
      });
    },
    "pass",
    /relay frames pair/,
    { overall: "unknown" },
  );

  // A contradiction beside a gap, and numbers that cannot be compared.
  const hostRows = (t: Transcript) => required(t.live[0]).records;
  await control(
    "the next picture sent before the previous credit",
    "live",
    "host-ack",
    (t) => {
      const rows = hostRows(t);
      const [credit] = rows.splice(
        rows.findIndex((r) => r.event === "ack" && r.credited),
        1,
      );
      const next = rows.findIndex((r) => r.sent?.seq === 2);
      rows.splice(next + 1, 0, required(credit));
    },
    "fail",
    /^host sent the next picture before the previous credit$/,
  );
  // The CLOSE leg's unresolved send, with no end row to place its ACK against.
  const unplaced = (t: Transcript, credited: boolean) => {
    const connection = required(t.live[0]);
    connection.records = connection.records.filter((r) => r.event !== "end");
    const ack = required(
      connection.records.find((r) => r.event === "ack" && r.ignored),
    );
    if (!credited) return;
    Object.assign(ack, { credited: true, ignored: null });
    connection.acks_ignored = 0;
  };
  await control(
    "a credited unresolved send with no host end",
    "late-ack-close",
    "sample-join",
    (t) => unplaced(t, true),
    "fail",
    /^host credited an unresolved ACK /,
  );
  await control(
    "an uncredited unresolved send with no host end",
    "late-ack-close",
    "sample-join",
    (t) => unplaced(t, false),
    "unknown",
    /^missing host end for unresolved ACK /,
  );
  const lastSend = (t: Transcript) =>
    required(
      hostRows(t)
        .flatMap((r) => (r.sent ? [r.sent] : []))
        .at(-1),
    );
  for (const [what, seq] of [
    ["no", undefined],
    ["an uncoercible", uncoercible],
  ] as const) {
    for (const [name, reason] of [
      ["host-ack", /^missing host send sequence$/],
      [
        "relay-leg",
        /^missing host send sequence for relayed transaction \S+:5$/,
      ],
    ] as const)
      await control(
        `the last acknowledged send with ${what} number: ${name}`,
        "fault-none",
        name,
        (t) => Object.assign(lastSend(t), { seq }),
        "unknown",
        reason,
      );
  }
  await control(
    "a host ACK of a picture the host never sent",
    "fault-none",
    "host-ack",
    (t) => {
      const ack = required(
        hostRows(t)
          .filter((r) => r.event === "ack")
          .at(-1),
      );
      ack.seq = required(ack.seq) + 1;
    },
    "fail",
    /^host ACK names unsent picture$/,
  );
  await control(
    "a relayed transaction the host never sent",
    "fault-none",
    "relay-leg",
    (t) => {
      const row = required(
        relay(t)
          .filter((r) => r.side === "forwarded" && r.record === "transaction")
          .at(-1),
      );
      const last = relay(t).indexOf(row);
      place(
        t,
        last + 1,
        (["received", "forwarded"] as const).map((side) => ({
          ...row,
          side,
          seq: required(row.seq) + 1,
        })),
      );
    },
    "fail",
    /^relay forwarded a transaction the host never sent /,
  );

  // Track messages numbered without a gap, so that the rules past the running
  // number answer for a lost, doubled or swapped one.
  const lastMessage = (t: Transcript) => {
    const message = required(
      t.host.filter((r) => r.event === "track_message").at(-1),
    );
    const rows = t.host.filter(
      (r) =>
        (r.event === "track_message" || r.event === "track_received") &&
        r.source_ordinal === message.source_ordinal,
    );
    assert.equal(rows.length, 2);
    return { message, rows };
  };
  await control(
    "the last message lost",
    "live",
    "track-pairs",
    (t) => {
      const { rows } = lastMessage(t);
      t.host = t.host.filter((r) => !rows.includes(r));
    },
    "fail",
    /^outbound (\d+) messages, host observed (?!\1$)\d+$/,
  );
  await control(
    "the last message doubled under the next number",
    "live",
    "track-pairs",
    (t) => {
      const { message, rows } = lastMessage(t);
      const next = required(message.source_ordinal) + 1;
      t.host.splice(
        t.host.indexOf(required(rows.at(-1))) + 1,
        0,
        ...rows.map((r) => ({ ...r, source_ordinal: next })),
      );
    },
    "fail",
    /^outbound (\d+) messages, host observed (?!\1$)\d+$/,
  );
  await control(
    "two messages swapped under their numbers",
    "live",
    "track-pairs",
    (t) => {
      const [, a, b] = t.host.filter((r) => r.event === "track_message");
      const first = required(a);
      const second = required(b);
      const { seq, kind, epoch } = first;
      Object.assign(first, {
        seq: second.seq,
        kind: second.kind,
        epoch: second.epoch,
      });
      Object.assign(second, { seq, kind, epoch });
    },
    "fail",
    /^outbound and received order\/seq\/kind\/epoch disagree at message 2$/,
  );
  // Where the relay's ACK rows can stand, and what they are.
  const receiptOf = (t: Transcript, seq: number, stage: string) => {
    const rows = ackRows(t, seq, stage);
    assert.equal(rows.length, 2);
    return rows;
  };
  const moveTo = (
    t: Transcript,
    rows: RelayRecord[],
    before: RelayRecord,
    t_us = required(before.t_us),
  ) => {
    const rest = relay(t).filter((r) => !rows.includes(r));
    rest.splice(
      rest.indexOf(before),
      0,
      ...rows.map((r) => Object.assign(r, { t_us })),
    );
    numbered(t, rest);
  };
  const afterCut = (t: Transcript) => {
    const cut = required(relay(t).find((r) => r.event === "cut"));
    const last = required(
      relay(t)
        .filter((r) => r.stage !== undefined)
        .at(-1),
    ).stream_id;
    const rows = relay(t).filter(
      (r) => r.stream_id === last && r.seq === 1 && r.stage === "received",
    );
    assert.equal(rows.length, 2);
    assert(relay(t).indexOf(cut) < relay(t).indexOf(required(rows[0])));
    return { cut, rows };
  };
  const liveNumbers = (t: Transcript) => {
    let connection = 1;
    for (const row of relay(t)) {
      if (row.event === "cut") connection = 2;
      if (row.event !== "frame") continue;
      row.connection = connection;
      if (row.side === "forwarded") row.sent_us = row.t_us;
    }
  };
  const legBelongs = /^relay stream and fault markers belong to the leg$/;
  const otherSide = /^relayed ACK names the stream of the other side/;
  const early = /^relayed ACK precedes the delivery of its transaction$/;
  const notText = /^relayed ACK is not a text frame$/;
  const repeated = /^relayed ACK repeated or out of order /;
  await control(
    "a second connection's ACK ahead of the cut",
    "live",
    "relay-leg",
    (t) => {
      const { cut, rows } = afterCut(t);
      moveTo(t, rows, cut);
    },
    "fail",
    otherSide,
  );
  await control(
    "a second connection's ACK ahead of a cut under no name",
    "live",
    "relay-leg",
    (t) => {
      const { cut, rows } = afterCut(t);
      moveTo(t, rows, cut);
      Object.assign(required(relay(t).find((r) => r.event === "cut")), {
        event: null,
      });
    },
    "unknown",
    /^missing relay cut marker$/,
  );
  await control(
    "a numbered live journal",
    "live",
    "relay-leg",
    liveNumbers,
    "pass",
    legBelongs,
  );
  await control(
    "a numbered second connection's ACK ahead of the cut",
    "live",
    "relay-leg",
    (t) => {
      liveNumbers(t);
      const { cut, rows } = afterCut(t);
      moveTo(t, rows, cut);
    },
    "fail",
    early,
  );
  const transactionRows = (t: Transcript, seq: number) => {
    const rows = relay(t).filter(
      (r) => r.record === "transaction" && r.seq === seq,
    );
    assert.equal(rows.length, 2);
    return rows;
  };
  const beforeAll = (t: Transcript) => {
    const first = required(relay(t)[0]);
    moveTo(t, receiptOf(t, 1, "received"), first);
  };
  await control(
    "an ACK ahead of its transaction",
    "fault-none",
    "relay-leg",
    beforeAll,
    "fail",
    early,
  );
  await control(
    "an ACK ahead of a transaction with no usable number",
    "fault-none",
    "relay-leg",
    (t) => {
      const rows = transactionRows(t, 1);
      beforeAll(t);
      for (const row of relay(t).filter(
        (r) => r.sha256 === rows[0]?.sha256 && r.record === "transaction",
      ))
        if (row.seq === 1) Object.assign(row, { seq: null });
    },
    "unknown",
    /^missing transaction relay frame sequence$/,
  );
  await control(
    "an ACK between its transaction's receipt and forwarding",
    "fault-none",
    "relay-leg",
    (t) => {
      const forwarded = required(
        transactionRows(t, 1).find((r) => r.side === "forwarded"),
      );
      moveTo(t, receiptOf(t, 1, "received"), forwarded);
    },
    "fail",
    early,
  );
  // The receiver can acknowledge a picture before the relay's send returned.
  await control(
    "an ACK read before the send of its transaction returned",
    "fault-none",
    "relay-leg",
    (t) => {
      withConnections(t);
      const forwarded = required(
        transactionRows(t, 1).find((r) => r.side === "forwarded"),
      );
      const ack = required(receiptOf(t, 1, "received")[0]);
      assert(relay(t).indexOf(forwarded) < relay(t).indexOf(ack));
      forwarded.sent_us = required(ack.t_us) + 10;
    },
    "pass",
    legBelongs,
  );
  const withOpcode = (t: Transcript, opcode: unknown) => {
    for (const row of receiptOf(t, 1, "submitted"))
      Object.assign(row, { opcode });
  };
  await control(
    "an ACK in a binary frame",
    "fault-none",
    "relay-leg",
    (t) => withOpcode(t, 2),
    "fail",
    notText,
  );
  for (const [label, opcode] of [
    ["absent", undefined],
    ["null", null],
    ["a string", "1"],
    ["no text", { toString: null, valueOf: null }],
  ] as const)
    await control(
      `an ACK whose opcode is ${label}`,
      "fault-none",
      "relay-pair",
      (t) => withOpcode(t, opcode),
      "unknown",
      /opcode|relay frame identity/,
    );
  const oneSide = (t: Transcript, side: "received" | "forwarded") =>
    required(receiptOf(t, 1, "applied").find((r) => r.side === side));
  const twice = (t: Transcript, side: "received" | "forwarded") => {
    const row = oneSide(t, side);
    place(t, relay(t).indexOf(row) + 1, [{ ...row }]);
  };
  for (const side of ["received", "forwarded"] as const) {
    await control(
      `the ${side} row of an ACK doubled`,
      "fault-none",
      "relay-leg",
      (t) => twice(t, side),
      "fail",
      repeated,
    );
    await control(
      `the ${side} row of an ACK doubled in a numbered journal`,
      "fault-none",
      "relay-leg",
      (t) => {
        withConnections(t);
        twice(t, side);
      },
      "fail",
      repeated,
    );
    await control(
      `the ${side} row of an ACK doubled, its send not in the journal`,
      "fault-none",
      "relay-leg",
      (t) => {
        twice(t, side);
        delete required(
          t.receiver.find(
            (r) => r.event === "ack_sent" && r.stage === "applied",
          ),
        ).stage;
      },
      "fail",
      repeated,
    );
    await control(
      `the ${side} row of an ACK removed`,
      "fault-none",
      "relay-leg",
      (t) => drop(t, [oneSide(t, side)]),
      "unknown",
      /^missing (relayed ACK before|forwarded relay ACK for host ACK) /,
    );
  }
  await control(
    "forwarded ACK rows out of the order of the sends",
    "fault-none",
    "relay-leg",
    (t) => {
      const row = oneSide(t, "forwarded");
      moveTo(
        t,
        [row],
        required(
          receiptOf(t, 1, "received").find((r) => r.side === "forwarded"),
        ),
      );
    },
    "fail",
    repeated,
  );

  // The host forms no send before it read the ACK that released the last one.
  const readEarly = (t: Transcript) => {
    const transaction = relay(t)
      .filter((r) => r.record === "transaction" && r.seq === 2)
      .slice(0, 2);
    assert.deepEqual(
      transaction.map((r) => r.side),
      ["received", "forwarded"],
    );
    const ack = required(receiptOf(t, 1, "submitted")[0]);
    assert.equal(ack.side, "received");
    assert(relay(t).indexOf(ack) < relay(t).indexOf(required(transaction[0])));
    moveTo(t, transaction, ack);
  };
  const beforeRelease =
    /^relay received the transaction of \S+:2 before it forwarded the ACK that released it$/;
  for (const [leg, number] of [
    ["live", liveNumbers],
    ["fault-none", withConnections],
  ] as const) {
    for (const [label, numbers] of [
      ["", false],
      [" in a numbered journal", true],
    ] as const)
      await control(
        `${leg} next transaction read before the releasing ACK${label}`,
        leg,
        "relay-leg",
        (t) => {
          readEarly(t);
          if (numbers) number(t);
        },
        "fail",
        beforeRelease,
      );
  }
  await control(
    "a next transaction and a releasing ACK whose relay ordinal is no number",
    "fault-none",
    "journal-ordinals",
    (t) => {
      readEarly(t);
      Object.assign(required(receiptOf(t, 1, "submitted")[1]), {
        ordinal: null,
      });
    },
    "unknown",
    /ordinal/,
  );

  // The receiver sends a picture's stages in one order, one socket carries them.
  const withoutSend = (t: Transcript, stage: string) =>
    rewrite(t, () => {
      const at = t.receiver.findIndex(
        (r) => r.event === "ack_sent" && r.stage === stage && r.seq === 1,
      );
      assert(at >= 0);
      t.receiver.splice(at, 1);
    });
  await control(
    "relayed stages reversed, one send not in the journal",
    "fault-none",
    "relay-leg",
    (t) => {
      moveTo(
        t,
        receiptOf(t, 1, "applied"),
        required(receiptOf(t, 1, "received")[0]),
      );
      withoutSend(t, "applied");
    },
    "fail",
    repeated,
  );
  await control(
    "relayed stages in order, one send not in the journal",
    "fault-none",
    "relay-leg",
    (t) => withoutSend(t, "applied"),
    "unknown",
    /^missing receiver send for relayed ACK \S+:1 applied$/,
  );

  // What the relay writes on an ACK row, and on no other.
  const extraAck = (
    t: Transcript,
    change: (row: RelayRecord) => void,
    stage = "submitted",
  ): void => {
    const original = receiptOf(t, 1, stage);
    const rows = original.map((r) => ({ ...r }));
    for (const row of rows) change(row);
    place(t, relay(t).indexOf(required(original[1])) + 1, rows);
  };
  const toReceiver = (row: RelayRecord) => {
    row.direction = "host-to-receiver";
  };
  for (const leg of ["live", "fault-none"] as const)
    await control(
      `${leg} ACK sent to the receiver`,
      leg,
      "relay-leg",
      (t) => extraAck(t, toReceiver),
      "fail",
      /^relayed ACK was sent to the receiver$/,
    );
  for (const [label, change, stage] of [
    [
      "with no stage and no stream",
      (r: RelayRecord) => {
        delete r.stage;
        delete r.stream_id;
      },
    ],
    [
      "with an empty stage and stream",
      (r: RelayRecord) => Object.assign(r, { stage: "", stream_id: "" }),
    ],
    [
      "with an empty stream",
      (r: RelayRecord) => Object.assign(r, { stream_id: "" }),
      // A submitted ACK under no stream already has no receiver outcome.
      "applied",
    ],
    [
      "with an empty stage",
      (r: RelayRecord) => Object.assign(r, { stage: "" }),
    ],
  ] as const)
    await control(
      `a text row ${label} beside its seq`,
      "fault-none",
      "relay-leg",
      (t) => extraAck(t, change, stage),
      "unknown",
      /^missing ACK relay frame identity$/,
    );

  // A connection or a stream that cannot be compared or named.
  const noText = () => ({ toString: null, valueOf: null });
  const onReceipt = (t: Transcript, change: Record<string, unknown>) =>
    Object.assign(required(receiptOf(t, 1, "submitted")[0]), change);
  for (const name of ["relay-pair", "relay-leg"] as const) {
    for (const [label, connection] of [
      ["no text", noText()],
      ["a string", "1"],
    ] as const)
      await control(
        `an ACK whose connection is ${label}, for ${name}`,
        "fault-none",
        name,
        (t) => {
          withConnections(t);
          onReceipt(t, { connection });
        },
        "unknown",
        /^missing connection on relay frame row$/,
      );
    for (const field of ["stream_id", "stage"] as const)
      await control(
        `an ACK whose ${field} is no text, for ${name}`,
        "fault-none",
        name,
        (t) => {
          withConnections(t);
          onReceipt(t, { [field]: noText() });
        },
        "unknown",
        /^missing ACK relay frame identity$/,
      );
  }
  await control(
    "a transaction whose connection is no text",
    "fault-none",
    "relay-leg",
    (t) => {
      withConnections(t);
      Object.assign(required(transactionRows(t, 1)[1]), {
        connection: noText(),
      });
    },
    "unknown",
    /^missing connection on relay frame row$/,
  );
  await control(
    "an ACK naming another stream",
    "fault-none",
    "relay-leg",
    (t) => {
      withConnections(t);
      onReceipt(t, { stream_id: "stream-9" });
    },
    "fail",
    /^relay ACK names unknown stream$/,
  );
  await control(
    "an ACK under another connection number",
    "fault-none",
    "relay-pair",
    (t) => {
      withConnections(t);
      onReceipt(t, { connection: 3 });
    },
    "fail",
    /^unexpected relay connection number 3$/,
  );

  // Every relayed leg's own record passes with connection numbers too.
  for (const [leg, record] of baseline) {
    if (leg === "live" || leg === "direct" || leg === "pose") continue;
    if (!record.relay?.length) continue;
    await control(
      `a numbered ${leg} journal`,
      leg,
      "relay-leg",
      withConnections,
      "pass",
      legBelongs,
    );
  }

  // What the replay polls of the queued send can show.
  const drained = (t: Transcript) => only(t, "submit_race_poll");
  const submittedRow = (t: Transcript) =>
    required(
      t.receiver.find(
        (r) => r.event === "ack_sent" && r.stage === "submitted" && r.seq === 2,
      ),
    );
  const beforeDrained = (t: Transcript, change: Partial<ReceiverRecord>) =>
    insert(t, t.receiver.indexOf(drained(t)), {
      ...pendingPoll(t),
      ...change,
    });
  const oneDrained =
    /^replay poll after the recorded send is not its one drained poll$/;
  await control(
    "a second drained poll after the recorded send",
    "late-ack-end",
    "late-ack",
    (t) => beforeDrained(t, { buffered_after: 0 }),
    "fail",
    oneDrained,
  );
  await control(
    "a pending poll after the recorded send",
    "late-ack-end",
    "late-ack",
    (t) => beforeDrained(t, {}),
    "fail",
    oneDrained,
  );
  await control(
    "a closed poll after the recorded send",
    "late-ack-close",
    "late-ack",
    (t) => {
      const poll = drained(t);
      const row = only(t, "submit_unresolved");
      rewrite(t, () => {
        const { socket_state: _, ...picture } = row;
        const at = t.receiver.indexOf(poll);
        t.receiver.splice(
          at,
          2,
          {
            ...picture,
            event: "ack_sent",
            stage: "submitted",
            sent_us: poll.observer_us,
            observer_us: poll.observer_us,
            end_offset: undefined,
          },
          { ...poll, observer_us: row.observer_us, end_offset: undefined },
        );
      });
      required(t.driver.find((r) => r.event === "stopped")).reason =
        "disconnect";
    },
    "fail",
    oneDrained,
  );
  const sentOutside =
    /^submitted ACK was recorded as sent outside its drained poll$/;
  await control(
    "a drained poll that returned after the send was recorded",
    "late-ack-end",
    "late-ack",
    (t) => {
      drained(t).returned_us = required(submittedRow(t).sent_us) + 1;
    },
    "fail",
    sentOutside,
  );
  await control(
    "a send stamped after its own row",
    "late-ack-end",
    "late-ack",
    (t) => {
      const row = submittedRow(t);
      row.sent_us = required(row.observer_us) + 1;
    },
    "fail",
    sentOutside,
  );
  const nothingQueued = /^late poll began with nothing queued$/;
  for (const buffered_before of [0, -1]) {
    await control(
      `a pending poll that began with ${buffered_before} bytes queued`,
      "late-ack-end",
      "late-ack",
      (t) => pending(t, { buffered_before }),
      "fail",
      nothingQueued,
    );
    for (const leg of ["late-ack-end", "late-ack-close"] as const)
      await control(
        `${leg} final poll that began with ${buffered_before} bytes queued`,
        leg,
        "late-ack",
        (t) => {
          drained(t).buffered_before = buffered_before;
        },
        "fail",
        nothingQueued,
      );
  }
  const changed = /^queued bytes changed between late polls$/;
  const queuedOf = (t: Transcript) =>
    required(only(t, "submit_waiting").buffered);
  // Fewer bytes than the send left queued.
  const fewer = (t: Transcript) => queuedOf(t) - 10;
  await control(
    "a first poll with other bytes queued than the send left",
    "late-ack-end",
    "late-ack",
    (t) => {
      drained(t).buffered_before = fewer(t);
    },
    "fail",
    changed,
  );
  await control(
    "bytes drained between two polls",
    "late-ack-end",
    "late-ack",
    // The second poll starts with less than the first one left.
    (t) => beforeSend(t, { buffered_after: 104 }),
    "fail",
    changed,
  );
  // Adds a pending poll ahead of the send's record.
  function beforeSend(t: Transcript, change: Partial<ReceiverRecord>): void {
    insert(t, t.receiver.indexOf(submittedRow(t)), {
      ...pendingPoll(t),
      ...change,
    });
  }
  // Two polls of the send: what the first left, the second began with.
  const partly = (t: Transcript, left = queuedOf(t)) => {
    beforeSend(t, { buffered_after: left });
    required(
      t.receiver.filter((r) => r.event === "submit_race_poll").at(-1),
    ).buffered_before = left;
  };
  await control(
    "a send drained over two polls",
    "late-ack-end",
    "late-ack",
    (t) => partly(t),
    "pass",
    /host end preceded the drained late submitted ACK/,
  );
  await control(
    "a send drained over two polls, the first under no name",
    "late-ack-end",
    "late-ack",
    (t) => {
      // Only the unnamed poll accounts for the bytes the second began with.
      partly(t, 104);
      Object.assign(drained(t), { event: null });
    },
    "pass",
    /host end preceded the drained late submitted ACK/,
    { overall: "unknown" },
  );
  await control(
    "a poll that began before the one ahead of it returned",
    "late-ack-end",
    "late-ack",
    (t) => beforeSend(t, { returned_us: required(drained(t).returned_us) + 1 }),
    "fail",
    /^late polls overlap$/,
  );
  await control(
    "a poll with another send deadline",
    "late-ack-end",
    "late-ack",
    (t) => {
      drained(t).deadline_us = required(drained(t).deadline_us) + 1;
    },
    "fail",
    /^late poll deadline is not that of the queued send$/,
  );
  for (const [label, times] of [
    [
      "began before the send was queued",
      (t: Transcript) => ({
        entered_us: required(only(t, "submit_waiting").queued_us) - 1,
      }),
    ],
    [
      "returned before it began",
      (t: Transcript) => ({
        returned_us: required(drained(t).entered_us) - 1,
      }),
    ],
    [
      "began at the send deadline",
      (t: Transcript) => ({
        entered_us: drained(t).deadline_us,
        returned_us: drained(t).deadline_us,
      }),
    ],
  ] as const)
    await control(
      `a poll that ${label}`,
      "late-ack-close",
      "late-ack",
      (t) => Object.assign(drained(t), times(t)),
      "fail",
      /^late poll times are outside the queued send$/,
    );
  const noPacket = /^end read after a replay poll that found no packet$/;
  await control(
    "end read after a drained poll with no packet",
    "late-ack-end",
    "late-ack",
    (t) => {
      drained(t).packets = 0;
    },
    "fail",
    noPacket,
  );
  await control(
    "end read after a held poll with no packet",
    "late-ack-close",
    "late-ack",
    (t) => openUnresolved(t, 104, 0),
    "fail",
    noPacket,
  );
  await control(
    "the poll that read the end under no name",
    "late-ack-close",
    "late-ack",
    (t) => {
      openUnresolved(t, 104);
      const held = drained(t);
      beforeDrained(t, {});
      Object.assign(held, { event: null });
    },
    "pass",
    /host end preceded the unresolved late submitted ACK/,
    { overall: "unknown" },
  );
  // Part of the queued message never leaves the count.
  await control(
    "a send counted partly out after a poll",
    "late-ack-end",
    "late-ack",
    (t) => partly(t, fewer(t)),
    "fail",
    /^late poll left part of the queued ACK counted$/,
  );

  // One end per connection, in each receiver journal.
  const endTwice = /^end read twice on one connection$/;
  const doubledEnd = (t: Transcript) => {
    const row = only(t, "end_read");
    insert(t, t.receiver.indexOf(row) + 1, { ...row });
  };
  for (const leg of ["late-ack-end", "fault-none", "live"] as const)
    await control(
      `${leg} with its end read twice`,
      leg,
      "receiver-revoke",
      doubledEnd,
      "fail",
      endTwice,
    );
  // The second receiver's journal and driver, rewritten as the first ones are.
  const rewriteSecond = (
    t: Transcript,
    edit: (rows: ReceiverRecord[]) => void,
  ) => {
    const rows = required(t.receiver2);
    rewrite({ ...t, receiver: rows, driver: required(t.driver2) }, () =>
      edit(rows),
    );
  };
  await control(
    "the second receiver with its end read twice",
    "direct",
    "receiver-revoke",
    (t) =>
      rewriteSecond(t, (rows) => {
        const at = rows.findIndex((r) => r.event === "end_read");
        assert.ok(at >= 0);
        rows.splice(at + 1, 0, { ...rows[at], end_offset: undefined });
      }),
    "fail",
    endTwice,
  );
  await control(
    "an end read between the recorded send and its poll",
    "late-ack-end",
    "late-ack",
    (t) => {
      beforeSend(t, { packets: 1 });
      const sent = submittedRow(t);
      const read = only(t, "end_read");
      const poll = required(
        t.receiver.filter((r) => r.event === "submit_race_poll").at(-1),
      );
      poll.packets = 0;
      rewrite(t, () => {
        t.receiver.splice(t.receiver.indexOf(read), 1);
        t.receiver.splice(t.receiver.indexOf(poll), 0, {
          ...read,
          observer_us: sent.observer_us,
          end_offset: read.end_offset,
        });
      });
    },
    "fail",
    /^end read between the recorded send and its poll$/,
  );

  // A socket that is not open counts nothing and is closing or closed.
  const unsentRow = (t: Transcript) => only(t, "submit_unresolved");
  const closedCounts =
    /^late poll of a closed socket reports packets or buffered bytes$/;
  for (const [label, change] of [
    ["a packet", { packets: 1 }],
    ["buffered bytes", { buffered_after: 104 }],
  ] as const)
    await control(
      `a closed poll with ${label}`,
      "late-ack-close",
      "late-ack",
      (t) => Object.assign(drained(t), change),
      "fail",
      closedCounts,
    );
  for (const socket_state of [0, 7])
    await control(
      `an unresolved send in socket state ${socket_state}`,
      "late-ack-close",
      "late-ack",
      (t) => Object.assign(unsentRow(t), { socket_state }),
      "fail",
      /^unresolved send reports a socket state no connected socket has$/,
    );
  await control(
    "an unresolved send on a closing socket",
    "late-ack-close",
    "late-ack",
    (t) => Object.assign(unsentRow(t), { socket_state: 2, buffered: 0 }),
    "pass",
    /host end preceded the unresolved late submitted ACK/,
  );
  await control(
    "an unresolved send on a closed socket with buffered bytes",
    "late-ack-close",
    "late-ack",
    (t) => Object.assign(unsentRow(t), { buffered: 104 }),
    "fail",
    /^unresolved send reports bytes its socket cannot hold$/,
  );
  await control(
    "an unresolved send on a closed socket with unusable bytes",
    "late-ack-close",
    "late-ack",
    (t) => Object.assign(unsentRow(t), { buffered: "104" }),
    "unknown",
    /^invalid unresolved send buffered bytes$/,
  );
  for (const [field, value] of [
    ["packets", 0.1],
    ["packets", -1],
    ["buffered_after", -1],
  ] as const)
    await control(
      `a drained poll with ${field} ${value}`,
      "late-ack-end",
      "late-ack",
      (t) => Object.assign(drained(t), { [field]: value }),
      "fail",
      /^late poll counts are not whole numbers$/,
    );

  // The return, the send's row and the poll's row, in that order.
  await control(
    "a poll row stamped before the poll returned",
    "late-ack-close",
    "late-ack",
    (t) => {
      drained(t).returned_us = required(drained(t).observer_us) + 10;
    },
    "fail",
    /^late poll row is stamped before the poll returned$/,
  );
  await control(
    "a poll row stamped before its send",
    "late-ack-end",
    "late-ack",
    (t) => {
      drained(t).observer_us = required(submittedRow(t).sent_us) - 1;
    },
    "fail",
    /^late poll row is stamped before the send it saw$/,
  );
  await control(
    "a poll that returned after its deadline",
    "late-ack-close",
    "late-ack",
    (t) => {
      const poll = drained(t);
      poll.returned_us = required(poll.deadline_us) + 1;
      const later = t.receiver.slice(t.receiver.indexOf(poll));
      const shift = poll.returned_us - required(poll.observer_us);
      rewrite(t, () => {
        for (const r of later) r.observer_us = required(r.observer_us) + shift;
      });
    },
    "pass",
    /host end preceded the unresolved late submitted ACK/,
  );

  // A probe says the send never queued.
  const probe = (t: Transcript): ReceiverRecord => {
    const {
      queued_us: _queued,
      filler_frames: _frames,
      ...picture
    } = only(t, "submit_waiting");
    return { ...picture, event: "submit_probe", buffered: 0 };
  };
  await control(
    "a probe beside the wait of one picture",
    "late-ack-end",
    "late-ack",
    (t) =>
      insert(
        t,
        t.receiver.findIndex((r) => r.event === "submit_waiting") + 1,
        probe(t),
      ),
    "fail",
    /^submit probe for the picture that waited in the queue$/,
  );
  await control(
    "a probe in place of the wait",
    "late-ack-end",
    "late-ack",
    (t) => Object.assign(only(t, "submit_waiting"), { event: "submit_probe" }),
    "unknown",
    /^missing unique pending-submit observation$/,
  );

  // A receiver row under a name the receiver does not write.
  const unknownRow = (t: Transcript, event: unknown = "fram") => {
    const { run, process_frame } = only(t, "policies");
    insert(t, 1, { run, process_frame, event } as ReceiverRecord);
  };
  const unknownName = /^unknown receiver event name "fram"$/;
  for (const leg of ["late-ack-end", "fault-none", "live"] as const)
    await control(
      `${leg} with a receiver row under an unknown name`,
      leg,
      "receiver-stages",
      (t) => unknownRow(t),
      "unknown",
      unknownName,
    );
  await control(
    "the second receiver with a row under an unknown name",
    "direct",
    "receiver-stages",
    (t) =>
      rewriteSecond(t, (rows) => {
        // Stamped as the row it follows.
        const last = required(rows.at(-1));
        const { run, process_frame, observer_us, ordinal } = last;
        rows.push({ run, process_frame, observer_us, ordinal, event: "fram" });
      }),
    "unknown",
    unknownName,
  );
  await control(
    "a receiver row whose name is no text",
    "fault-none",
    "receiver-stages",
    (t) => unknownRow(t, 7),
    "pass",
    /^observed receiver stages follow/,
    { overall: "unknown" },
  );
  await control(
    "a draw written twice beside an unknown name",
    "fault-none",
    "receiver-stages",
    (t) => {
      const row = only(t, "draw");
      insert(t, t.receiver.indexOf(row) + 1, { ...row });
      unknownRow(t);
    },
    "fail",
    /^duplicate receiver stage draw /,
  );
  await control(
    "another host end reason beside an unknown name",
    "late-ack-end",
    "late-ack",
    (t) => {
      const end = required(
        t.live.flatMap((c) => c.records).find((r) => r.event === "end"),
      );
      Object.assign(end, { reason: "shutdown" });
      unknownRow(t);
    },
    "fail",
    /^host end reason disagrees with disarm$/,
  );
  for (const [event, field] of [
    ["submit_waiting", "queued_us"],
    ["submit_waiting", "buffered"],
    ["submit_race_poll", "buffered_before"],
    ["submit_race_poll", "deadline_us"],
    ["submit_race_poll", "entered_us"],
    ["submit_race_poll", "returned_us"],
    ["submit_race_poll", "packets"],
    ["ack_sent", "sent_us"],
  ] as const)
    for (const value of [undefined, null, "1"])
      await control(
        `${event} ${field} ${JSON.stringify(value)}`,
        "late-ack-end",
        "late-ack",
        (t) =>
          Object.assign(
            event === "ack_sent" ? submittedRow(t) : only(t, event),
            { [field]: value },
          ),
        "unknown",
        new RegExp(`field ${field}|${field}`),
      );

  // The live journal with the first connection cut after picture 1 and the
  // second run on through picture 2. A relay that did not number its rows could
  // record the cut connection's receipt of transaction 2 after the cut marker.
  const shortLive = (t: Transcript, { stale = true } = {}) => {
    const stream = required(relay(t).find((r) => r.stage)).stream_id;
    const later = (seq: unknown) => typeof seq === "number" && seq > 1;
    const mark = relay(t).findIndex((r) => r.event === "cut");
    const head = relay(t).slice(0, mark);
    const cut = { ...required(relay(t)[mark]), seq: 1 };
    const tail = relay(t).slice(mark + 1);
    const ended = tail.filter((r) => r.record === "end");
    const open = tail.filter((r) => r.record !== "end");
    const t_us = required(tail.at(-1)).t_us;
    const old = required(
      head.find(
        (r) =>
          r.record === "transaction" && r.seq === 2 && r.side === "received",
      ),
    );
    const next = open.map((r) => ({
      ...r,
      t_us,
      seq: 2,
      sha256: `second-${r.sha256}`,
    }));
    numbered(t, [
      ...head.filter((r) => !later(r.seq)),
      cut,
      ...(stale ? [{ ...old, t_us: cut.t_us }] : []),
      ...open,
      ...next,
      ...ended.map((r) => ({ ...r, t_us })),
    ]);
    const [first, second] = t.live;
    required(first).records = required(first).records.filter(
      (r) => !later(r.sent?.seq ?? r.seq),
    );
    const records = required(second).records;
    records.splice(
      records.findIndex((r) => r.event === "end"),
      0,
      ...records
        .filter((r) => r.sent || r.event === "ack")
        .map((r) =>
          r.sent ? { ...r, sent: { ...r.sent, seq: 2 } } : { ...r, seq: 2 },
        ),
    );
    rewrite(t, () => {
      t.receiver = t.receiver.filter(
        (r) => r.stream_id !== stream || !later(r.seq),
      );
      t.receiver.push(
        ...t.receiver
          .filter((r) => r.event === "ack_sent" && r.stream_id !== stream)
          .map((r) => ({ ...r, seq: 2, end_offset: undefined })),
      );
    });
  };
  for (const [label, stale] of [
    ["", false],
    [" after the cut connection's late receipt", true],
  ] as const)
    await control(
      `a second connection's next picture${label}`,
      "live",
      "relay-leg",
      (t) => shortLive(t, { stale }),
      "pass",
      legBelongs,
      // The other rules still read the pictures taken from the first one.
      { overall: "fail" },
    );
  await control(
    "a second connection's next transaction read early after that receipt",
    "live",
    "relay-leg",
    (t) => {
      shortLive(t);
      const rows = relay(t).filter(
        (r) => r.record === "transaction" && r.sha256?.startsWith("second-"),
      );
      assert.equal(rows.length, 2);
      const ack = required(
        relay(t).find(
          (r) =>
            r.stream_id === relay(t).at(-3)?.stream_id &&
            r.seq === 1 &&
            r.stage === "submitted",
        ),
      );
      moveTo(t, rows, ack);
    },
    "fail",
    beforeRelease,
  );

  // A stream is an identity only as a string that names one.
  const appliedRows = (t: Transcript) => receiptOf(t, 1, "applied");
  for (const [label, change] of [
    [
      "one row of an ACK",
      (t: Transcript) => {
        required(appliedRows(t)[0]).stream_id = "";
      },
    ],
    [
      "both rows of an ACK",
      (t: Transcript) => {
        for (const row of appliedRows(t)) row.stream_id = "";
      },
    ],
  ] as const)
    await control(
      `an empty stream on ${label}`,
      "live",
      "relay-leg",
      change,
      "unknown",
      /stream|relay frame identity/,
    );

  // The receiver writes the ACK stages only as the stage of ack_sent.
  const drawUnder = (t: Transcript, event: string) => {
    const row = only(t, "draw");
    insert(t, t.receiver.indexOf(row) + 1, {
      ...row,
      event: event as ReceiverRecord["event"],
    });
  };
  for (const event of ["received", "applied", "submitted"])
    await control(
      `a draw row again under the event name ${event}`,
      "fault-none",
      "receiver-stages",
      (t) => drawUnder(t, event),
      "unknown",
      new RegExp(`^unknown receiver event name "${event}"$`),
    );
  await control(
    "a draw written twice beside a row under a stage's name",
    "fault-none",
    "receiver-stages",
    (t) => {
      drawUnder(t, "draw");
      drawUnder(t, "applied");
    },
    "fail",
    /^duplicate receiver stage draw /,
  );

  // A poll under a name the receiver does not write is a gap like a nameless one.
  await control(
    "a send drained over two polls, the first under an unknown name",
    "late-ack-end",
    "late-ack",
    (t) => {
      partly(t, 104);
      Object.assign(drained(t), { event: "fram" });
    },
    "pass",
    /host end preceded the drained late submitted ACK/,
    { overall: "unknown" },
  );
  await control(
    "the poll that read the end under an unknown name",
    "late-ack-close",
    "late-ack",
    (t) => {
      openUnresolved(t, 104);
      const held = drained(t);
      beforeDrained(t, {});
      Object.assign(held, { event: "fram" });
    },
    "pass",
    /host end preceded the unresolved late submitted ACK/,
    { overall: "unknown" },
  );
  return passed;
}

/** Controls for the posed camera, sub-pixel strips and failed or cut relay rows. */
async function judgeCases(
  baseline: Map<Leg, Transcript>,
  pictures: Pictures,
  scores: PictureScoreCache,
) {
  let controls = 0;
  async function judged(
    label: string,
    leg: Leg,
    transcript: () => Transcript | Promise<Transcript>,
    test: (report: CheckReport) => void,
  ) {
    if (!selected(label)) return;
    const report = await checkLeg(leg, await transcript(), scores);
    const failures = focusedFailures.length;
    await focusedCheck(label, () => test(report));
    if (focusedFailures.length !== failures) return;
    controls++;
    console.log(`judged ${label}: ${report.verdict}`);
  }
  const others = (report: CheckReport) =>
    report.checks
      .filter((c) => c.verdict !== "pass")
      .map((c) => `${c.verdict} ${c.name}`);

  const ordinary: CameraArgument = [0, 0, 0, 0, 0, 0];
  const built = new Map<string, Transcript>();
  const posed = async (camera: CameraArgument) => {
    const key = camera.map((v) => (Object.is(v, -0) ? "-0" : v)).join(",");
    const transcript =
      built.get(key) ?? (await new Builder("pose", pictures, camera).run());
    built.set(key, transcript);
    return copy(transcript);
  };
  // A pose leg in which every host and receiver picture is the given one.
  const drawn = async (camera: CameraArgument, path: string) => {
    const transcript = await posed(camera);
    for (const row of transcript.host) if (row.event === "png") row.path = path;
    for (const row of transcript.receiver) if (row.png) row.png = path;
    for (const row of transcript.driver)
      if (row.png_sha256) row.png_sha256 = pictures.hash(path);
    return transcript;
  };
  const pixelChecks = (
    report: CheckReport,
    verdict: Verdict,
    reason: RegExp,
  ) => {
    for (const name of ["host-pixels", "receiver-pixels"]) {
      const checked = required(report.checks.find((c) => c.name === name));
      assert.equal(checked.verdict, verdict, `${name}: ${checked.reason}`);
      assert.match(checked.reason, reason, name);
    }
    assert.equal(report.verdict, verdict);
  };
  for (const [label, camera] of [
    ["zeros", ordinary],
    ["negative zeros", [-0, -0, -0, -0, -0, -0]],
    ["a full turn", [0, 0, 0, 360, 0, 0]],
  ] as const)
    await judged(
      `posed-camera: ${label} with a right picture`,
      "pose",
      () => posed([...camera]),
      (report) => {
        assert.equal(report.verdict, "unknown", label);
        assert.deepEqual(others(report), ["unknown posed-camera"], label);
      },
    );
  await judged(
    "posed-camera: zeros with a wrong picture",
    "pose",
    async () => drawn(ordinary, await pictures.image(expectedWorld(2))),
    (report) => {
      assert.equal(report.verdict, "fail");
      for (const name of ["receiver-pixels", "host-pixels", "posed-camera"])
        assert.equal(
          report.checks.find((c) => c.name === name)?.verdict,
          name === "posed-camera" ? "unknown" : "fail",
          name,
        );
    },
  );
  await judged(
    "posed-camera: the example pose is judged and not listed",
    "pose",
    () => copy(required(baseline.get("pose"))),
    (report) => {
      assert.equal(report.verdict, "pass");
      assert.equal(
        report.checks.some((c) => c.name === "posed-camera"),
        false,
      );
    },
  );
  // Below the HUD a strip of the rear quad is too thin to hold a pixel center.
  const strip: CameraArgument = [-0.3, 0.22, -0.21, -7.93, 2.55, -1.13];
  const stripWorld = expectedWorld(0, strip);
  const moved: CameraArgument = [-0.25, 0.22, -0.21, -7.93, 2.55, -1.13];
  const shifted = () => {
    const right = modelRgba(makeModel(stripWorld));
    const data = new Uint8Array(right.length);
    for (let i = 3; i < data.length; i += 4) data[i] = 255;
    for (let y = 0; y < HEIGHT; y++)
      data.set(
        right.subarray(y * WIDTH * 4, ((y + 1) * WIDTH - 3) * 4),
        (y * WIDTH + 3) * 4,
      );
    return pictures.save(data);
  };
  await judged(
    "thin-strip: a right picture",
    "pose",
    () => posed(strip),
    (report) => {
      pixelChecks(report, "pass", /pictures match interiors and visible edges/);
    },
  );
  for (const [name, path] of [
    ["front missing", () => pictures.image({ ...stripWorld, front: null })],
    [
      "rear missing",
      () =>
        pictures.image({ ...stripWorld, rear: null } as unknown as WorldValues),
    ],
    ["camera moved", () => pictures.image(expectedWorld(0, moved))],
    ["picture shifted", shifted],
  ] as const)
    await judged(
      `thin-strip: ${name}`,
      "pose",
      async () => drawn(strip, await path()),
      (report) => {
        pixelChecks(report, "fail", /mismatches/);
      },
    );
  // Just in front of its plane the camera sees the front quad edge on, narrower
  // than a pixel: no picture can show whether it is there.
  const edgeOn: CameraArgument = [8, 0, -1.98, 90, 0, 0];
  const edgeOnWorld = expectedWorld(0, edgeOn);
  for (const [name, world] of [
    ["a right picture", edgeOnWorld],
    ["front missing", { ...edgeOnWorld, front: null }],
  ] as const)
    await judged(
      `edge-on quad: ${name}`,
      "pose",
      async () => drawn(edgeOn, await pictures.image(world)),
      (report) => {
        pixelChecks(
          report,
          "unknown",
          /the front quad has no edge point and no interior pixel to judge/,
        );
      },
    );
  // The rows of a relay that numbers its connections and times its deliveries.
  const numbered = (t: Transcript) => {
    let connection = 1;
    for (const row of required(t.relay)) {
      if (row.event === "cut") connection = 2;
      if (row.event !== "frame") continue;
      row.connection = connection;
      if (row.side === "forwarded") row.sent_us = row.t_us;
    }
    return t;
  };
  const find = (t: Transcript, match: (row: RelayRecord) => boolean) =>
    required(required(t.relay).find(match));
  // Writes rows after the first `at` rows and numbers the journal again.
  const insert = (
    t: Transcript,
    at: number,
    ...added: Partial<RelayRecord>[]
  ) => {
    const relay = required(t.relay);
    const { t_us } = relay[at - 1];
    relay.splice(
      at,
      0,
      ...added.map((row) => {
        const full = { connection: 1, t_us, ...row } as RelayRecord;
        if (full.side === "forwarded") full.sent_us ??= t_us;
        if (full.event === "undelivered") full.failed_us ??= t_us;
        return full;
      }),
    );
    for (const [index, row] of relay.entries()) row.ordinal = index + 1;
  };
  const append = (t: Transcript, ...added: Partial<RelayRecord>[]) =>
    insert(t, required(t.relay).length, ...added);
  const undeliver = (row: RelayRecord) => {
    delete row.side;
    delete row.sent_us;
    Object.assign(row, {
      event: "undelivered",
      error: "BrokenPipeError",
      failed_us: row.t_us,
    });
  };
  type Direction = NonNullable<RelayRecord["direction"]>;
  const toHost: Direction = "receiver-to-host";
  const toReceiver: Direction = "host-to-receiver";
  // A CLOSE the relay read and did or did not deliver, and a frame cut off.
  const close = (direction: Direction) => ({
    direction,
    opcode: 8,
    length: 2,
    sha256: "close",
  });
  const read = (direction: Direction) => ({
    ...close(direction),
    event: "frame",
    side: "received" as const,
  });
  const delivered = (direction: Direction) => ({
    ...close(direction),
    event: "frame",
    side: "forwarded" as const,
  });
  const lost = (direction: Direction) => ({
    ...close(direction),
    event: "undelivered",
    error: "discarded",
  });
  const cutOff = (direction: Direction) => ({
    event: "truncated",
    direction,
    bytes_read: 3,
  });
  const relayed = (
    label: string,
    leg: Leg,
    change: (t: Transcript) => void,
    name: string,
    verdict: Verdict,
    reason: RegExp,
  ) =>
    judged(
      `relay-rows: ${label}`,
      leg,
      () => {
        const transcript = copy(required(baseline.get(leg)));
        change(transcript);
        return transcript;
      },
      (report) => {
        const checked = required(report.checks.find((c) => c.name === name));
        const context = JSON.stringify(others(report).concat(checked.reason));
        assert.equal(checked.verdict, verdict, context);
        assert.match(checked.reason, reason, context);
        assert.equal(report.verdict, verdict, context);
      },
    );
  const pairs = /relay frames pair/;
  const passes = (label: string, leg: Leg, change: (t: Transcript) => void) =>
    relayed(label, leg, change, "relay-pair", "pass", pairs);
  const broken = (
    label: string,
    leg: Leg,
    change: (t: Transcript) => void,
    verdict: Verdict,
    reason: RegExp,
  ) => relayed(label, leg, change, "relay-pair", verdict, reason);

  for (const [leg, transcript] of baseline)
    if (transcript.relay)
      await passes(`numbered and timed ${leg}`, leg, numbered);

  // Endings a complete journal can have.
  await passes("final undelivered CLOSE", "unarmed-peer", (t) => {
    undeliver(find(numbered(t), (r) => r.side === "forwarded"));
  });
  await passes("final truncated frame", "fault-none", (t) => {
    append(numbered(t), cutOff(toReceiver));
  });
  await passes("truncated after undelivered", "fault-none", (t) => {
    append(numbered(t), read(toHost), lost(toHost), cutOff(toHost));
  });
  await passes("rows of connection 1 after the cut", "live", (t) => {
    const at = required(numbered(t).relay).findIndex((r) => r.event === "cut");
    insert(t, at + 1, read(toHost), lost(toHost), cutOff(toReceiver));
  });
  await passes("failed deliveries of connection 2", "live", (t) => {
    append(
      numbered(t),
      { ...read(toHost), connection: 2 },
      { ...lost(toHost), connection: 2 },
      { ...cutOff(toReceiver), connection: 2 },
    );
  });

  // Nothing follows the row that ends a connection's direction.
  const after = /row follows the (undelivered|truncated) row/;
  for (const [label, rows] of [
    [
      "frames after undelivered",
      [read(toHost), lost(toHost), read(toHost), delivered(toHost)],
    ],
    [
      "frames after truncated",
      [cutOff(toHost), read(toHost), delivered(toHost)],
    ],
    ["undelivered after truncated", [cutOff(toHost), lost(toHost)]],
    ["truncated after truncated", [cutOff(toHost), cutOff(toHost)]],
  ] as const)
    await broken(
      label,
      "fault-none",
      (t) => append(numbered(t), ...rows),
      "fail",
      after,
    );
  await broken(
    "the connection number decides, not the position",
    "live",
    (t) => {
      const at = required(numbered(t).relay).findIndex(
        (r) => r.event === "cut",
      );
      insert(t, at + 1, { ...cutOff(toReceiver), connection: 2 });
    },
    "fail",
    after,
  );

  // A received frame has its partner, apart from the old journal's cut.
  const unsent = (t: Transcript) => {
    const relay = required(t.relay);
    const at = relay.findIndex((r) => r.event === "cut");
    insert(t, at, {
      ...read(toReceiver),
      opcode: 2,
      record: "transaction",
      seq: 5,
    });
  };
  await passes("old journal, a frame unsent at the cut", "live", (t) => {
    unsent(t);
    for (const row of required(t.relay)) delete row.connection;
  });
  const partner = /missing forwarded or undelivered row/;
  await broken(
    "a frame unsent at the cut",
    "live",
    (t) => unsent(numbered(t)),
    "unknown",
    partner,
  );
  await broken(
    "a frame unsent at the cut, then a whole pair of its connection",
    "live",
    (t) => {
      unsent(numbered(t));
      const at = required(t.relay).findIndex((r) => r.event === "cut");
      insert(t, at + 1, read(toReceiver), delivered(toReceiver));
    },
    "unknown",
    /missing forwarded relay frame before next received frame/,
  );
  await broken(
    "a last frame without a partner",
    "fault-none",
    (t) => append(numbered(t), read(toHost)),
    "unknown",
    partner,
  );
  await broken(
    "truncated before the partner",
    "fault-none",
    (t) => append(numbered(t), read(toHost), cutOff(toHost)),
    "unknown",
    partner,
  );
  await broken(
    "undelivered without a received frame",
    "fault-none",
    (t) => append(numbered(t), lost(toHost)),
    "unknown",
    /missing received relay frame evidence/,
  );
  await broken(
    "undelivered of another connection",
    "live",
    (t) =>
      append(numbered(t), read(toHost), { ...lost(toHost), connection: 2 }),
    "unknown",
    /missing (received|forwarded)/,
  );
  await broken(
    "undelivered differs from the received frame",
    "fault-none",
    (t) =>
      append(numbered(t), read(toHost), { ...lost(toHost), sha256: "other" }),
    "fail",
    /unexpected relay frame change/,
  );
  await broken(
    "undelivered names a side",
    "fault-none",
    (t) =>
      append(numbered(t), read(toHost), { ...lost(toHost), side: "forwarded" }),
    "fail",
    /invalid relay frame direction or side/,
  );
  for (const [field, row] of [
    ["error", "undelivered"],
    ["direction", "undelivered"],
    ["sha256", "undelivered"],
    ["failed_us", "undelivered"],
    ["direction", "truncated"],
    ["bytes_read", "truncated"],
  ] as const)
    await broken(
      `${row} without ${field}`,
      "fault-none",
      (t) => {
        append(numbered(t), read(toHost), lost(toHost), cutOff(toHost));
        delete find(t, (r) => r.event === row)[field];
      },
      "unknown",
      /missing/,
    );
  for (const [label, bytes] of [
    ["0", 0],
    ["NaN", Number.NaN],
    ["Infinity", Number.POSITIVE_INFINITY],
    ["1.5", 1.5],
    ["2 ** 53", 2 ** 53],
  ] as const)
    await broken(
      `truncated after ${label} bytes`,
      "fault-none",
      (t) => append(numbered(t), { ...cutOff(toHost), bytes_read: bytes }),
      "fail",
      /invalid truncated relay frame/,
    );

  await broken(
    "truncated in no known direction",
    "fault-none",
    (t) => {
      append(numbered(t), cutOff("sideways" as Direction));
    },
    "fail",
    /invalid truncated relay frame/,
  );
  await broken(
    "undelivered without failed_us in a journal without delivery times",
    "fault-none",
    (t) => {
      append(numbered(t), read(toHost), lost(toHost));
      for (const row of required(t.relay)) {
        delete row.sent_us;
        delete row.failed_us;
      }
    },
    "unknown",
    /missing failed_us/,
  );

  // Connection numbers. Any one new field or event makes the journal a new one.
  const unnumbered = /missing connection on relay/;
  for (const [label, field, value] of [
    ["a delivery time", "sent_us", 0],
    ["an error", "error", "discarded"],
  ] as const)
    await broken(
      `${label} without connections`,
      "fault-none",
      (t) => {
        const row = find(t, (r) => r.side === "forwarded");
        Object.assign(row, { [field]: value });
      },
      "unknown",
      unnumbered,
    );
  await broken(
    "connections without delivery times",
    "fault-none",
    (t) => {
      append(numbered(t), read(toHost));
      for (const row of required(t.relay)) delete row.sent_us;
    },
    "unknown",
    /missing forwarded or undelivered row/,
  );
  await broken(
    "one frame without a connection",
    "fault-none",
    (t) => {
      delete find(numbered(t), (r) => r.side === "forwarded").connection;
    },
    "unknown",
    unnumbered,
  );
  for (const [label, row] of [
    ["undelivered", lost(toHost)],
    ["truncated", cutOff(toHost)],
  ] as const)
    await broken(
      `${label} in a journal without connections`,
      "fault-none",
      (t) => {
        append(t, read(toHost), { ...row, connection: undefined });
        delete find(t, (r) => r.sha256 === "close").connection;
      },
      "unknown",
      unnumbered,
    );
  for (const [leg, connection] of [
    ["fault-none", 2],
    ["live", 3],
    ["live", 0],
  ] as const)
    await broken(
      `connection ${connection} in ${leg}`,
      leg,
      (t) => {
        append(numbered(t), { ...cutOff(toHost), connection });
      },
      "fail",
      /unexpected relay connection number/,
    );

  // Delivery times.
  const forwarded = (t: Transcript) =>
    find(numbered(t), (r) => r.side === "forwarded");
  await broken(
    "one forwarded frame without sent_us",
    "fault-none",
    (t) => {
      delete forwarded(t).sent_us;
    },
    "unknown",
    /missing sent_us/,
  );
  await broken(
    "only failed_us is timed",
    "fault-none",
    (t) => {
      append(numbered(t), read(toHost), lost(toHost));
      for (const row of required(t.relay)) delete row.sent_us;
    },
    "unknown",
    /missing sent_us/,
  );
  for (const [label, offset] of [
    ["before t_us", -1],
    ["not finite", Number.POSITIVE_INFINITY],
  ] as const) {
    await broken(
      `sent_us ${label}`,
      "fault-none",
      (t) => {
        const row = forwarded(t);
        row.sent_us = row.t_us + offset;
      },
      "fail",
      /sent_us is not a time/,
    );
    await broken(
      `failed_us ${label}`,
      "fault-none",
      (t) => {
        append(numbered(t), read(toHost), lost(toHost));
        const row = find(t, (r) => r.event === "undelivered");
        row.failed_us = row.t_us + offset;
      },
      "fail",
      /failed_us is not a time/,
    );
  }

  // An accepted picture was delivered.
  const accepted = /did not deliver the transaction of accepted picture/;
  await relayed(
    "an accepted picture's transaction undelivered",
    "live",
    (t) => {
      undeliver(
        find(numbered(t), (r) => r.side === "forwarded" && r.seq === 4),
      );
    },
    "relay-leg",
    "fail",
    accepted,
  );
  await relayed(
    "the only transaction undelivered",
    "fault-none",
    (t) => {
      required(numbered(t).relay).splice(2);
      undeliver(find(t, (r) => r.side === "forwarded"));
    },
    "relay-leg",
    "fail",
    accepted,
  );

  // The row's number names its connection, before or after the cut marker.
  await judged(
    "relay-rows: the cut marker stands before connection 1's last transaction",
    "live",
    () => {
      const t = copy(required(baseline.get("live")));
      const relay = required(numbered(t).relay);
      const [cut] = relay.splice(
        relay.findIndex((r) => r.event === "cut"),
        1,
      );
      const last = relay
        .map(
          (r) =>
            r.connection === 1 &&
            r.side === "received" &&
            r.record === "transaction",
        )
        .lastIndexOf(true);
      relay.splice(last, 0, cut);
      for (const [index, row] of relay.entries()) row.ordinal = index + 1;
      return t;
    },
    (report) => {
      const checked = required(
        report.checks.find((c) => c.name === "relay-leg"),
      );
      assert.equal(checked.verdict, "pass", checked.reason);
    },
  );
  const second = required(
    required(baseline.get("live"))
      .live.flatMap((c) => c.records)
      .find((r) => r.event === "open" && r.connection === 2)?.stream_id,
  );
  await relayed(
    "the second connection's accepted transaction undelivered",
    "live",
    (t) => {
      undeliver(
        find(
          numbered(t),
          (r) =>
            r.connection === 2 &&
            r.side === "forwarded" &&
            r.record === "transaction",
        ),
      );
    },
    "relay-leg",
    "fail",
    new RegExp(`accepted picture ${second}:`),
  );

  // Where a leg needs a forwarded row, an undelivered one is not it.
  for (const leg of ["late-ack-close", "late-ack-end"] as const)
    await relayed(
      `${leg} submitted ACK undelivered`,
      leg,
      (t) => {
        undeliver(
          find(
            numbered(t),
            (r) =>
              r.side === "forwarded" && r.seq === 2 && r.stage === "submitted",
          ),
        );
      },
      "late-ack",
      "unknown",
      /missing original\/forwarded late ACK bytes/,
    );
  await relayed(
    "late-ack-end end undelivered",
    "late-ack-end",
    (t) => {
      undeliver(
        find(numbered(t), (r) => r.side === "forwarded" && r.record === "end"),
      );
    },
    "late-ack",
    "unknown",
    /missing received\/forwarded relay end/,
  );
  await relayed(
    "late-ack-close relay-made CLOSE undelivered",
    "late-ack-close",
    (t) => {
      undeliver(find(numbered(t), (r) => r.relay_made === true));
    },
    "late-ack",
    "unknown",
    /^missing relay-made CLOSE$/,
  );
  await relayed(
    "a second relay-made CLOSE, undelivered",
    "late-ack-close",
    (t) => {
      append(numbered(t), {
        ...lost(toReceiver),
        relay_made: true,
        close_code: 1000,
      });
    },
    "late-ack",
    "fail",
    /duplicate relay-made CLOSE/,
  );
  await relayed(
    "late-ack-end with an undelivered relay-made CLOSE",
    "late-ack-end",
    (t) => {
      append(numbered(t), {
        ...lost(toReceiver),
        relay_made: true,
        close_code: 1000,
      });
    },
    "late-ack",
    "fail",
    /unexpected relay-made CLOSE/,
  );
  await relayed(
    "fault-disconnect submitted 1 undelivered",
    "fault-disconnect",
    (t) => {
      undeliver(
        find(
          numbered(t),
          (r) => r.side === "forwarded" && r.stage === "submitted",
        ),
      );
    },
    "no-input-after-fault",
    "unknown",
    /missing forwarded submitted 1/,
  );
  await relayed(
    "fault-malformed transaction 2 undelivered",
    "fault-malformed",
    (t) => {
      undeliver(
        find(numbered(t), (r) => r.side === "forwarded" && r.seq === 2),
      );
    },
    "no-input-after-fault",
    "unknown",
    /missing malformed transaction 2 relay frames/,
  );

  // A numbered ACK is for the stream of its own connection.
  const streams = required(baseline.get("live"))
    .live.map((c) => required(c.records.find((r) => r.event === "open")))
    .sort((a, b) => required(a.connection) - required(b.connection))
    .map((r) => required(r.stream_id));
  const cutSeq = required(
    required(required(baseline.get("live")).relay).find(
      (r) => r.event === "cut",
    )?.seq,
  );
  // Relabelled, the triggering ACK is also a row of connection 2 before the cut.
  for (const [label, stream, seq, connection, ...reconnect] of [
    [
      "the triggering ACK on connection 2",
      streams[0],
      cutSeq,
      2,
      "fail",
      /relay row of connection 2 precedes/,
    ],
    [
      "the reconnect ACK on connection 1",
      streams[1],
      1,
      1,
      "unknown",
      /missing submitted ACKs around/,
    ],
  ] as const)
    await judged(
      `relay-rows: ${label}`,
      "live",
      () => {
        const t = copy(required(baseline.get("live")));
        const rows = required(numbered(t).relay).filter(
          (r) =>
            r.stage === "submitted" && r.stream_id === stream && r.seq === seq,
        );
        assert.equal(rows.length, 2);
        for (const row of rows) row.connection = connection;
        return t;
      },
      (report) => {
        const context = JSON.stringify(others(report));
        assert.equal(report.verdict, "fail", context);
        for (const [name, verdict, reason] of [
          ["relay-leg", "fail", /relay ACK names unknown stream/],
          ["reconnect", ...reconnect],
        ] as const) {
          const checked = required(report.checks.find((c) => c.name === name));
          assert.equal(checked.verdict, verdict, context);
          assert.match(checked.reason, reason, context);
        }
      },
    );
  await judged(
    "relay-rows: connection 2 repeats the triggering ACK after the cut",
    "live",
    () => {
      const t = copy(required(baseline.get("live")));
      const rows = required(numbered(t).relay).filter(
        (r) =>
          r.stage === "submitted" &&
          r.stream_id === streams[0] &&
          r.seq === cutSeq,
      );
      append(t, ...rows.map((r) => ({ ...r, connection: 2 })));
      return t;
    },
    (report) => {
      const context = JSON.stringify(others(report));
      assert.equal(report.verdict, "fail", context);
      for (const [name, verdict] of [
        ["relay-leg", "fail"],
        ["reconnect", "pass"],
      ] as const)
        assert.equal(
          report.checks.find((c) => c.name === name)?.verdict,
          verdict,
          context,
        );
    },
  );
  await relayed(
    "an undelivered ACK of another stream",
    "fault-disconnect",
    (t) => {
      const row = find(
        numbered(t),
        (r) => r.side === "forwarded" && r.stage === "submitted",
      );
      undeliver(row);
      row.stream_id = "foreign";
    },
    "relay-leg",
    "fail",
    /relay ACK names unknown stream/,
  );
  await judged(
    "relay-rows: an ACK of a connection the host did not open",
    "fault-disconnect",
    () => {
      const t = copy(required(baseline.get("fault-disconnect")));
      const rows = required(numbered(t).relay).filter(
        (r) => r.stage === "submitted",
      );
      assert.ok(rows.length);
      for (const row of rows) row.connection = 2;
      return t;
    },
    (report) => {
      const checked = required(
        report.checks.find((c) => c.name === "relay-leg"),
      );
      assert.equal(checked.verdict, "unknown", checked.reason);
      assert.match(checked.reason, /missing capture open identity/);
      assert.equal(report.verdict, "fail");
    },
  );

  // A truncated row says nothing about a frame.
  for (const [field, value] of [
    ["side", "forwarded"],
    ["opcode", 8],
    ["length", 2],
    ["sha256", "close"],
    ["stream_id", "stream"],
    ["seq", 1],
    ["stage", "submitted"],
    ["record", "end"],
    ["relay_made", false],
    ["close_code", 1000],
    ["sent_us", Number.MAX_SAFE_INTEGER],
    ["failed_us", Number.MAX_SAFE_INTEGER],
    ["error", "discarded"],
  ] as const)
    await broken(
      `truncated with ${field}`,
      "fault-none",
      (t) => append(numbered(t), { ...cutOff(toHost), [field]: value }),
      "fail",
      /truncated relay row carries frame fields/,
    );

  // Nor does a truncated row stand in for the forwarded row a leg needs.
  const standIn = (
    label: string,
    leg: Leg,
    match: (row: RelayRecord) => boolean,
    name: string,
    reason: RegExp,
  ) =>
    judged(
      `relay-rows: a truncated row in place of ${label}`,
      leg,
      () => {
        const t = copy(required(baseline.get(leg)));
        const row = find(numbered(t), match);
        const copied = { ...row };
        undeliver(row);
        insert(t, required(t.relay).indexOf(row) + 1, {
          ...copied,
          event: "truncated",
          bytes_read: 1,
        });
        return t;
      },
      (report) => {
        const context = JSON.stringify(others(report));
        assert.equal(report.verdict, "fail", context);
        const checked = required(report.checks.find((c) => c.name === name));
        assert.equal(checked.verdict, "unknown", context);
        assert.match(checked.reason, reason, context);
      },
    );
  const submittedAck = (row: RelayRecord) =>
    row.side === "forwarded" && row.stage === "submitted";
  await standIn(
    "submitted 1 before the drop",
    "fault-disconnect",
    submittedAck,
    "no-input-after-fault",
    /missing forwarded submitted 1/,
  );
  await standIn(
    "the malformed transaction 2",
    "fault-malformed",
    (r) => r.side === "forwarded" && r.seq === 2 && r.record === "transaction",
    "no-input-after-fault",
    /missing malformed transaction 2 relay frames/,
  );
  for (const leg of ["late-ack-close", "late-ack-end"] as const)
    await standIn(
      `the ${leg} submitted ACK`,
      leg,
      (row) => submittedAck(row) && row.seq === 2,
      "late-ack",
      /missing original\/forwarded late ACK bytes/,
    );

  // An undelivered transaction was read off the host, so it is held to the
  // host's sends like a forwarded one.
  const lastSend = (t: Transcript) =>
    required(
      t.live[0].records.flatMap((r) => (r.sent ? [r.sent] : [])).at(-1),
    ) as { seq: number; bytes: number };
  const dropped = (t: Transcript, seq: number, length: number) => {
    const frame = {
      opcode: 2,
      length,
      sha256: "transaction",
      record: "transaction" as const,
      seq,
    };
    append(
      numbered(t),
      { ...read(toReceiver), ...frame },
      { ...lost(toReceiver), ...frame },
    );
  };
  const unaccepted = (t: Transcript, length: number) => {
    unacceptedSend(t, 0);
    dropped(t, lastSend(t).seq, length);
  };
  await judged(
    "relay-rows: an unaccepted last send undelivered",
    "fault-none",
    () => {
      const t = copy(required(baseline.get("fault-none")));
      unaccepted(t, 100);
      return t;
    },
    (report) => {
      assert.equal(report.verdict, "pass", JSON.stringify(others(report)));
    },
  );
  for (const [label, change, reason] of [
    [
      "a transaction the host never sent, undelivered",
      (t: Transcript) => dropped(t, lastSend(t).seq + 1, 100),
      /relay failed to deliver a transaction the host never sent/,
    ],
    [
      "an undelivered transaction of another length",
      (t: Transcript) => unaccepted(t, 99),
      /undelivered transaction length differs from the host send/,
    ],
    [
      "an undelivered transaction out of order",
      (t: Transcript) => dropped(t, 0, 100),
      /relay transaction order differs from the host's sends/,
    ],
  ] as const)
    await relayed(label, "fault-none", change, "relay-leg", "fail", reason);

  // A field the undelivered row lacks proves nothing against the host's sends.
  // After the cut its place does not tell its connection either.
  const lastAfterCut = (t: Transcript) => {
    unacceptedSend(t, 0);
    const frame = {
      opcode: 2,
      length: 100,
      sha256: "transaction",
      record: "transaction" as const,
      seq: lastSend(t).seq,
    };
    const at = required(numbered(t).relay).findIndex((r) => r.event === "cut");
    insert(
      t,
      at + 1,
      { ...read(toReceiver), ...frame },
      { ...lost(toReceiver), ...frame },
    );
  };
  await relayed(
    "an unaccepted last send undelivered after the cut",
    "live",
    lastAfterCut,
    "relay-leg",
    "pass",
    /./,
  );
  const undelivered = (t: Transcript) =>
    find(t, (r) => r.event === "undelivered" && r.record === "transaction");
  for (const [label, leg, change, reason] of [
    [
      "an undelivered transaction after the cut without its connection",
      "live",
      (t: Transcript) => {
        lastAfterCut(t);
        delete undelivered(t).connection;
      },
      /missing connection on undelivered transaction/,
    ],
    [
      "an undelivered transaction after the cut without its length",
      "live",
      (t: Transcript) => {
        lastAfterCut(t);
        delete undelivered(t).length;
      },
      /missing length of undelivered transaction/,
    ],
    [
      "an undelivered transaction without its length",
      "fault-none",
      (t: Transcript) => {
        unaccepted(t, 100);
        delete undelivered(t).length;
      },
      /missing length of undelivered transaction/,
    ],
  ] as const)
    await relayed(label, leg, change, "relay-leg", "unknown", reason);

  // The relay marks the cut before it accepts the second connection.
  const early = /relay row of connection 2 precedes the live relay cut/;
  await relayed(
    "connection 2's first transaction before the cut",
    "live",
    (t) => {
      const relay = required(numbered(t).relay);
      const at = relay.findIndex((r) => r.event === "cut");
      const rows = relay.filter(
        (r) => r.connection === 2 && r.record === "transaction" && r.seq === 1,
      );
      assert.equal(rows.length, 2);
      for (const row of rows) {
        relay.splice(relay.indexOf(row), 1);
        row.t_us = relay[at].t_us;
        if (row.sent_us !== undefined) row.sent_us = row.t_us;
      }
      relay.splice(at, 0, ...rows);
      for (const [index, row] of relay.entries()) row.ordinal = index + 1;
    },
    "reconnect",
    "fail",
    early,
  );
  await relayed(
    "a frame of connection 2 before the cut",
    "live",
    (t) => {
      const at = required(numbered(t).relay).findIndex(
        (r) => r.event === "cut",
      );
      insert(
        t,
        at,
        { ...read(toHost), connection: 2 },
        { ...delivered(toHost), connection: 2 },
      );
    },
    "reconnect",
    "fail",
    early,
  );

  // After its triggering ACK the first connection is owed no transaction.
  await relayed(
    "connection 1 transaction delivered after the next connection's ACK",
    "live",
    (t) => {
      const row = {
        ...delivered(toReceiver),
        opcode: 2,
        record: "transaction" as const,
        seq: 1,
      };
      append(numbered(t), { ...row, side: "received" }, row);
    },
    "reconnect",
    "fail",
    /transaction forwarded after submitted ACK/,
  );
  await relayed(
    "the first transaction after the cut belongs to connection 1",
    "live",
    (t) => {
      for (const row of required(numbered(t).relay))
        if (row.connection === 2 && row.record === "transaction")
          row.connection = 1;
    },
    "reconnect",
    "fail",
    /transaction forwarded after submitted ACK/,
  );
  // A point is asked of a picture only if a right one shows it however its
  // renderer rounds the pixel centers. Random poses, and poses that have an edge
  // within rounding of a center, a quad next to another or next to the border.
  const lehmer = (seed: number) => {
    let state = seed;
    return () => {
      state = (state * 48271) % 2147483647;
      return state / 2147483647;
    };
  };
  const draw = lehmer(1);
  const poses: [number, CameraArgument][] = [
    ...Array.from({ length: 24 }, (_, i): [number, CameraArgument] => {
      const [shift, yaw, tilt] = [
        [0.5, 15, 8],
        [1, 30, 15],
        [2, 45, 30],
      ][i % 3];
      const u = (reach: number) => (draw() * 2 - 1) * reach;
      return [i, [u(shift), u(shift), u(shift), u(yaw), u(tilt), u(tilt)]];
    }),
    // Numbered as the seed of the moved centers each was found with.
    [
      147,
      [
        0.1282732335982254, -0.12274098006204748, 0.1701514249062871,
        11.382949541501212, -7.276097170671493, 7.5134745163440115,
      ],
    ],
    [
      636,
      [
        0.4276680412831102, -0.035979222988700155, -0.7530728875440884,
        12.559360779151023, 6.4520851995107185, -11.395334418115826,
      ],
    ],
    [
      780,
      [
        -0.7187508529605116, -0.8224232568509985, 0.80696854545128,
        -24.640275637917348, 14.627341045824506, -3.6203770053667843,
      ],
    ],
    [
      818,
      [
        0.17688518072333426, 0.4245586960690835, -0.12718204927033838,
        23.858990144850214, -1.3433589676131297, 14.71927434658598,
      ],
    ],
    [
      1553,
      [
        0.41006613447269213, -0.4006311099047918, -0.7964593213035069,
        -2.775797283172513, 2.938322824397275, 0,
      ],
    ],
    [
      1576,
      [
        0.240727087827738, -2.7248225553761154, 0.010091823530426092,
        1.2848272744029885, 0, 0,
      ],
    ],
    [
      1626,
      [
        0.4276776793076088, 1.8826007621000316, 1.2060432598022945, 0, 0,
        0.7940483781481387,
      ],
    ],
    [
      1658,
      [
        -0.6640892248433499, 0.8632995839070853, 1.810635569882875,
        3.0648391689475796, 0.7942639108720542, 0,
      ],
    ],
    [
      1986,
      [
        1.0279743282720326, -0.5589295887468786, -0.5742688200316715, 0, 0,
        -0.575888055179216,
      ],
    ],
    [
      2067,
      [
        2.5290382522923935, -0.15476349888125596, -0.3832817456607156,
        0.06335175971656781, 0.5960852120053421, 0.8371484623463583,
      ],
    ],
    [
      2098,
      [
        -4.217120674996686, -0.43466461609800566, 0.9564744997566914, 0,
        -2.1032234593775234, 0,
      ],
    ],
    [
      2194,
      [
        -0.37476336717361736, -0.8171595630620516, -0.22485194319153767,
        -0.9514689505805589, -0.7967774000935153, 0,
      ],
    ],
    [
      1968,
      [
        1.872348035270349, 0.5309828424504879, -0.8908181087536822,
        1.6381447020164432, 3.5815988758493216, 0,
      ],
    ],
    [
      2103,
      [
        -2.459849132759175, 0.14508487430637929, -0.41204853514770434,
        -3.417467802491723, 1.6141409569485767, 0,
      ],
    ],
    [
      1568,
      [
        -0.7866130202480653, 5.870537797047837, -0.1331360312798695,
        -2.2187318211508598, -0.23968689573914148, 2.309798712520766,
      ],
    ],
    [
      1812,
      [
        0.4815106117080482, -3.4694937777435997, 1.5703738166812684, 0,
        -5.1607345180403135, -0.018122424612810106,
      ],
    ],
  ];
  const picture = (data: Uint8Array): Picture => ({
    width: WIDTH,
    height: HEIGHT,
    data,
    sha256: "",
  });
  // modelRgba a word at a time, which keeps these controls quick.
  const words = new Uint32Array(
    modelRgba({ pixels: Uint8Array.of(0, 1, 2, 3, 4, 5, 6, 7) }).buffer,
  );
  const rgba = (pixels: Uint8Array) => {
    const data = new Uint32Array(pixels.length);
    for (let i = 0; i < pixels.length; i++) data[i] = words[pixels[i]];
    return new Uint8Array(data.buffer);
  };
  const colorAt = (world: WorldValues, i: number) =>
    colorIndex(world, (i % WIDTH) + 0.5, Math.floor(i / WIDTH) + 0.5);
  const raster = (world: WorldValues) => {
    const pixels = new Uint8Array(WIDTH * HEIGHT);
    for (let i = 0; i < pixels.length; i++) pixels[i] = colorAt(world, i);
    return rgba(pixels);
  };
  const noGreen = (color: number) => (color === 3 ? 0 : color);
  type Tally = Partial<Record<Verdict, number>>;
  const right: Record<string, Tally> = {};
  const wrong: Record<string, Tally> = {};
  const tallies =
    selected("moved-centers: right pictures") ||
    selected("moved-centers: wrong pictures");
  for (const [index, pose] of tallies ? poses : []) {
    const world = expectedWorld(0, pose);
    const model = makeModel(world);
    const judge = (
      into: Record<string, Tally>,
      name: string,
      data: Uint8Array,
    ) => {
      const found = scorePicture(picture(data), model, 0);
      const verdict: Verdict =
        found.interior || found.edges
          ? "fail"
          : found.unresolved
            ? "unknown"
            : "pass";
      into[name] ??= {};
      into[name][verdict] = (into[name][verdict] ?? 0) + 1;
    };
    // Sample every pixel near an edge up to 0.01 px off its center: once all by
    // one offset, once each by its own. No interior pixel can change.
    const random = lehmer(1000 + index);
    const offset = () => (random() * 2 - 1) * 0.01;
    const [allX, allY] = [offset(), offset()];
    const all = model.pixels.slice();
    const each = model.pixels.slice();
    for (let i = 0; i < model.pixels.length; i++) {
      const [eachX, eachY] = [offset(), offset()];
      if (model.interiors[i]) continue;
      const x = (i % WIDTH) + 0.5;
      const y = Math.floor(i / WIDTH) + 0.5;
      all[i] = colorIndex(world, x + allX, y + allY);
      each[i] = colorIndex(world, x + eachX, y + eachY);
    }
    const exact = rgba(model.pixels);
    judge(right, "exact", exact);
    judge(right, "all moved", rgba(all));
    judge(right, "each moved", rgba(each));
    // Removing a quad can change only its own pixels.
    const without = (color: number, gone: WorldValues) =>
      rgba(model.pixels.map((c, i) => (c === color ? colorAt(gone, i) : c)));
    const moved = (axis: number, by: number) => {
      const to: CameraArgument = [...pose];
      to[axis] += by;
      return raster(expectedWorld(0, to));
    };
    const shifted = new Uint8Array(exact.length);
    for (let i = 3; i < shifted.length; i += 4) shifted[i] = 255;
    for (let y = 0; y < HEIGHT; y++)
      shifted.set(
        exact.subarray(y * WIDTH * 4, ((y + 1) * WIDTH - 3) * 4),
        (y * WIDTH + 3) * 4,
      );
    for (const [name, data] of [
      ["front missing", () => without(1, { ...world, front: null })],
      [
        "rear missing",
        () => without(2, { ...world, rear: null } as unknown as WorldValues),
      ],
      // At this state only the HUD is green, palette index 3.
      ["HUD black", () => rgba(model.pixels.map(noGreen))],
      ["next state", () => raster(expectedWorld(1, pose))],
      ["camera moved 0.02", () => moved(0, 0.02)],
      ["camera turned 0.3", () => moved(3, 0.3)],
      ["shifted 3 px", () => shifted],
    ] as const)
      judge(wrong, name, data());
  }
  // A change of the edge rule moves these counts: judge the change, then them.
  // One permitted shift draws all the pixels of each wrong picture that passes:
  // 3 with the camera moved and 1 with it turned. The 2 that pass without their
  // front quad show none of it and are the right pictures. The one unknown under
  // each camera change is of one pose, whose rear quad shows only next to the
  // border, so a picture cannot tell it from a missing quad.
  const sameRight = { pass: 38, unknown: 2 };
  for (const [name, found, expected] of [
    [
      "right pictures",
      right,
      { exact: sameRight, "all moved": sameRight, "each moved": sameRight },
    ],
    [
      "wrong pictures",
      wrong,
      {
        "front missing": { fail: 36, pass: 2, unknown: 2 },
        "rear missing": { fail: 39, unknown: 1 },
        "HUD black": { fail: 40 },
        "next state": { fail: 40 },
        "camera moved 0.02": { fail: 36, pass: 3, unknown: 1 },
        "camera turned 0.3": { fail: 38, pass: 1, unknown: 1 },
        "shifted 3 px": { fail: 40 },
      },
    ],
  ] as const) {
    const label = `moved-centers: ${name}`;
    if (!selected(label)) continue;
    const failures = focusedFailures.length;
    await focusedCheck(label, () => assert.deepEqual(found, expected, label));
    if (focusedFailures.length !== failures) continue;
    controls++;
    console.log(`judged ${label}: ${poses.length} poses`);
  }
  // The scripted states have edges that run exactly through pixel centers. A
  // right picture shows them in either color there, so none of the edge points
  // that the model's own pixels show may be left out: all of them, by state.
  const scripted = "moved-centers: scripted states";
  if (selected(scripted)) {
    const failures = focusedFailures.length;
    await focusedCheck(scripted, () =>
      assert.deepEqual(
        [-1, 0, 1, 2, 3].map(
          (step) => makeModel(expectedWorld(step)).samples.length,
        ),
        [1140, 1152, 1064, 1152, 792],
        scripted,
      ),
    );
    if (focusedFailures.length === failures) {
      controls++;
      console.log(`judged ${scripted}: every edge point asked`);
    }
  }
  console.log(`${controls} judge controls passed`);
}

class ScriptJournal implements Journal {
  readonly rows: ReceiverRecord[] = [];
  readonly pending: (() => void)[] = [];
  resume = false;
  private version = 0;
  private seq = 0;
  constructor(
    readonly pictures: Pictures,
    readonly paths: string[],
  ) {
    this.append("session");
  }
  read() {
    return [...this.rows];
  }
  revision() {
    return this.version;
  }
  resumed() {
    return this.resume;
  }
  unfinished() {
    return false;
  }
  append(event: string, details: Partial<ReceiverRecord> = {}) {
    const row: ReceiverRecord = {
      event,
      run: "script",
      ordinal: this.rows.length + 1,
      process_frame: this.rows.length + 1,
      observer_us: this.rows.length + 1,
      generation: 1,
      session_id: "session",
      stream_id: "stream",
      seq: this.seq,
      ...details,
    };
    row.end_offset =
      (this.rows.at(-1)?.end_offset ?? 0) +
      Buffer.byteLength(`${JSON.stringify(row)}\n`);
    this.rows.push(row);
    this.version++;
    return row;
  }
  publish(step: number) {
    if (this.seq) this.append("invalidated", { reason: "replacement" });
    this.seq++;
    this.append("accepted", { frame: this.seq });
    this.append("ack_sent", { frame: this.seq, stage: "submitted" });
    return this.append("ready", { frame: this.seq, png: this.paths[step] });
  }
  async changed(revision: number, timeoutMs: number) {
    if (revision !== this.version) return;
    const action = this.pending.shift();
    if (action) action();
    else await new Promise<void>((resolve) => setTimeout(resolve, timeoutMs));
  }
  async picture(
    row: ReceiverRecord,
    cache: Map<string, boolean>,
    step: number,
  ) {
    return judgeGatePicture(
      required(await this.pictures.read(required(row.png))),
      cache,
      step,
    );
  }
}

interface RecordedPayload {
  type: string;
  epoch: number;
  seq: number;
  events?: {
    event: string;
    pressed?: boolean;
    position: number[];
    button_mask: number;
  }[];
}

function payloadKind(payload: RecordedPayload) {
  if (payload.type !== "events") return payload.type;
  const event = required(payload.events?.[0]);
  return event.event === "mouse_motion"
    ? "move"
    : event.pressed
      ? "down"
      : "up";
}

async function recordDrive(
  journal: Journal,
  options: DriverOptions,
  hooks: {
    opening?: () => void;
    opened?: () => void;
    alive?: () => boolean;
    sent?: (payload: RecordedPayload) => void;
    emitted?: (row: DriverRecord) => void;
  } = {},
) {
  const payloads: RecordedPayload[] = [];
  const records: DriverRecord[] = [];
  let opened = 0;
  let closed = 0;
  const result = await drive(
    journal,
    async (beforeHello) => {
      hooks.opening?.();
      beforeHello();
      opened++;
      hooks.opened?.();
      return {
        send(text) {
          const payload = JSON.parse(text) as RecordedPayload;
          assert.equal(payload.seq, payloads.length);
          assert.equal(payload.epoch, 1);
          payloads.push(payload);
          hooks.sent?.(payload);
        },
        alive: () => !closed && (hooks.alive?.() ?? true),
        close: () => {
          closed++;
        },
      };
    },
    (row) => {
      records.push(row);
      hooks.emitted?.(row);
    },
    options,
  );
  assert.equal(closed, opened, "track must close exactly once if opened");
  assert.deepEqual(
    records.filter((r) => r.event === "send").map((r) => r.kind),
    payloads.map(payloadKind),
  );
  assert.equal(records.at(-1)?.event, result);
  assert.equal(records.at(-1)?.count, payloads.length);
  return { result, payloads, records, opened };
}

async function staleReadyCases(pictures: Pictures, timeoutMs: number) {
  const path = await pictures.image(expectedWorld(0));
  for (const replacement of [true, false]) {
    const label = replacement
      ? "stale ready after replacement"
      : "stale ready after session change";
    if (!selected(label)) continue;
    const journal = new ScriptJournal(pictures, [path]);
    const first = journal.publish(0);
    if (replacement) journal.append("invalidated", { reason: "replacement" });
    else journal.append("session", { generation: 2, stream_id: "new-stream" });
    // The newer picture is submitted and has the old one's frame, and the
    // repeated row is complete, so only its identity can refuse it.
    const newer: Partial<ReceiverRecord> = replacement
      ? { seq: 2, frame: first.frame }
      : { generation: 2, stream_id: "new-stream", seq: 1, frame: first.frame };
    journal.append("accepted", newer);
    journal.append("ack_sent", { ...newer, stage: "submitted" });
    journal.append("ready", {
      generation: first.generation,
      stream_id: first.stream_id,
      seq: first.seq,
      frame: first.frame,
      png: first.png,
    });
    const result = await recordDrive(journal, {
      plan: "clicks",
      transitionMs: timeoutMs,
    });
    console.log(
      `${label}: ${result.payloads.map(payloadKind).join(", ") || "zero payloads"}; ${result.records.at(-1)?.reason}`,
    );
    assert.deepEqual(
      result.payloads,
      [],
      "revoked ready row licensed payloads",
    );
    assert.equal(result.opened, 0, "revoked ready row opened input track");
    assert.equal(result.result, "inconclusive");
    assert.equal(result.records.at(-1)?.reason, "transition deadline");
    console.log(`pass driver ${label}`);
  }
}

async function terminalSubmitCases(pictures: Pictures) {
  const path = await pictures.image(expectedWorld(0));
  for (const event of ["submit_aborted", "submit_unresolved"]) {
    for (const when of ["after-down", "before-down", "before-track"] as const) {
      const label = `item-2: driver ${event} ${when}`;
      if (!selected(label)) continue;
      await focusedCheck(label, async () => {
        const journal = new ScriptJournal(pictures, [path]);
        journal.publish(0);
        const abort = () => {
          journal.append("invalidated", { reason: "replacement" });
          journal.append("accepted", { seq: 2, frame: 2 });
          journal.append("draw", { seq: 2, frame: 2, png: path });
          journal.append(event, { seq: 2, frame: 2 });
          journal.pending.push(() =>
            journal.append("invalidated", { reason: "rigid3d-send" }),
          );
        };
        if (when === "before-track") abort();
        const result = await recordDrive(
          journal,
          { plan: "clicks", transitionMs: HANG_MS },
          {
            sent(payload) {
              if (
                payloadKind(payload) ===
                (when === "after-down" ? "down" : "move")
              )
                abort();
            },
          },
        );
        console.log(
          `${label}: ${result.payloads.map(payloadKind)}; ${result.records.at(-2)?.event}; ${result.result} ${result.records.at(-1)?.reason}`,
        );
        assert.deepEqual(
          result.payloads.map(payloadKind),
          when === "after-down"
            ? ["hello", "move", "down"]
            : when === "before-down"
              ? ["hello", "move"]
              : [],
          label,
        );
        assert.equal(result.result, "stopped", label);
        assert.equal(result.records.at(-1)?.reason, event, label);
        if (when === "after-down")
          assert.equal(result.records.at(-2)?.event, "unresolved", label);
        console.log(`pass ${label}`);
      });
    }
    for (const plan of ["observe", "no-send"] as const) {
      const label = `item-2: ${plan} ${event}`;
      if (!selected(label)) continue;
      await focusedCheck(label, async () => {
        const journal = new ScriptJournal(pictures, [path]);
        journal.publish(0);
        journal.append(event);
        journal.resume = true;
        const result = await recordDrive(journal, {
          plan,
          transitionMs: HANG_MS,
        });
        console.log(
          `${label}: ${result.result} ${result.records.at(-1)?.reason}`,
        );
        assert.equal(result.result, "stopped", label);
        assert.equal(result.records.at(-1)?.reason, event, label);
        assert.deepEqual(result.payloads, [], label);
        console.log(`pass ${label}`);
      });
    }
  }
}

// FileJournal keeps what it has parsed. These hold each read against a parse of
// all the complete lines the file has at that moment.
async function journalReaderCases(pictures: Pictures) {
  const whole = (bytes: Buffer) =>
    parseJsonl<ReceiverRecord>(bytes.subarray(0, bytes.lastIndexOf(10) + 1));
  const lines = (...values: object[]) =>
    values.map((value) => `${JSON.stringify(value)}\n`).join("");
  let folders = 0;
  async function reader(
    label: string,
    test: (journal: FileJournal, file: string) => Promise<void>,
  ) {
    const name = `journal reader: ${label}`;
    if (!selected(name)) return;
    await focusedCheck(name, async () => {
      const folder = join(pictures.directory, `journal-reader-${folders++}`);
      await mkdir(folder);
      const journal = new FileJournal(folder);
      try {
        await test(journal, join(folder, "observations.jsonl"));
      } finally {
        journal.close();
        await rm(folder, { recursive: true });
      }
      console.log(`pass ${name}`);
    });
  }

  // Multi-byte characters, an empty line, a blank one and an unfinished one.
  const content = Buffer.from(
    `${lines({ event: "é", note: "€ 𝄞" })}\n${lines({ event: "draw" })}  \n${lines({ event: "ünï" }, { event: "ready" })}{"event":"ta`,
  );
  async function grow(
    journal: FileJournal,
    file: string,
    bytes: Buffer,
    size: () => number,
  ) {
    assert.deepEqual(journal.read(), [], "missing file");
    await writeFile(file, "");
    assert.deepEqual(journal.read(), [], "empty file");
    for (let start = 0; start < bytes.length; ) {
      const end = Math.min(bytes.length, start + size());
      appendFileSync(file, bytes.subarray(start, end));
      assert.deepEqual(
        journal.read(),
        whole(bytes.subarray(0, end)),
        `after byte ${end}`,
      );
      start = end;
    }
  }
  // A piece of one byte cuts at every place: inside a character, before and
  // after each newline, and into pieces that have none.
  await reader("pieces of one byte", (journal, file) =>
    grow(journal, file, content, () => 1),
  );
  await reader("pieces of uneven size", (journal, file) => {
    let state = 1;
    const size = () => {
      state = (state * 48_271) % 2_147_483_647;
      return 1 + (state % 90);
    };
    // Each copy finishes the line the one before it left open.
    const copy = Buffer.concat([content, Buffer.from('il"}\n')]);
    return grow(journal, file, Buffer.concat(Array(20).fill(copy)), size);
  });
  await reader("short reads", async (journal, file) => {
    const real = fs.readSync;
    let calls = 0;
    fs.readSync = ((
      fd: number,
      buffer: NodeJS.ArrayBufferView,
      offset: number,
      length: number,
      position: number,
    ) => {
      calls++;
      return real(fd, buffer, offset, Math.min(length, 7), position);
    }) as typeof fs.readSync;
    syncBuiltinESMExports();
    try {
      await writeFile(file, content);
      assert.deepEqual(journal.read(), whole(content));
      assert.ok(calls > content.length / 7, `${calls} reads`);
    } finally {
      fs.readSync = real;
      syncBuiltinESMExports();
    }
  });

  await reader("an array handed out stays", async (journal, file) => {
    await writeFile(file, lines({ event: "session" }));
    const first = journal.read();
    const kept = structuredClone(first);
    const second = journal.read();
    appendFileSync(file, lines({ event: "ready" }));
    assert.equal(journal.read().length, 2);
    assert.deepEqual(first, kept);
    assert.deepEqual(second, kept);
    assert.notEqual(first, second);
  });

  // Each new content differs from the first line on, so nothing kept fits it.
  const rows = (event: string, count: number) =>
    Buffer.from(lines(...Array(count).fill({ event })));
  async function changed(
    journal: FileJournal,
    file: string,
    change: () => Promise<void>,
  ) {
    await writeFile(file, rows("old", 3));
    assert.equal(journal.read().length, 3);
    await change();
    const expected = whole(await readFile(file));
    assert.deepEqual(journal.read(), expected);
  }
  await reader("a shorter file", (journal, file) =>
    changed(journal, file, () => writeFile(file, rows("new", 1))),
  );
  await reader("a longer file renamed over it", (journal, file) =>
    changed(journal, file, async () => {
      await writeFile(`${file}.next`, rows("new", 5));
      await rename(`${file}.next`, file);
    }),
  );
  await reader("a deleted file", (journal, file) =>
    changed(journal, file, async () => {
      await rm(file);
      assert.deepEqual(journal.read(), []);
      await writeFile(file, rows("new", 5));
    }),
  );
  await reader("a file deleted and written again", (journal, file) =>
    changed(journal, file, async () => {
      await rm(file);
      // The new file may get the old inode. Its birth time is a clock tick's,
      // so let one pass.
      await new Promise((resolve) => setTimeout(resolve, 30));
      await writeFile(file, rows("new", 5));
    }),
  );

  await reader("a malformed line", async (journal, file) => {
    const good = lines({ event: "session" }, { event: "accepted" });
    await writeFile(file, good);
    assert.equal(journal.read().length, 2);
    const bad = `${good}${lines({ event: "draw" })}{"event":"bad",}\n${lines({ event: "ready" })}`;
    await writeFile(file, bad);
    let message = "";
    assert.throws(
      () => whole(Buffer.from(bad)),
      (error: Error) => {
        message = error.message;
        return true;
      },
    );
    for (const read of ["first", "second"])
      assert.throws(
        () => journal.read(),
        { name: "SyntaxError", message },
        read,
      );
    // Mended in place at the same length: a row taken from the throwing piece
    // would now show twice, and a passed offset would lose one.
    const mended = bad.replace('"bad",}', '"bad" }');
    await writeFile(file, mended);
    assert.deepEqual(journal.read(), whole(Buffer.from(mended)));
  });

  const favorable = await pictures.image(expectedWorld(0));
  await reader("a long journal is read once", async (journal, file) => {
    const old = 32_000;
    const picture = (seq: number) => ({
      run: "run",
      generation: 1,
      stream_id: "stream",
      session_id: "session",
      seq,
      frame: seq,
    });
    const detail = "x".repeat(400);
    await writeFile(
      file,
      lines(
        ...Array.from({ length: old }, (_, i) => ({
          event: "draw",
          ...picture(i + 1),
          ordinal: i + 1,
          detail,
        })),
      ),
    );
    assert.ok((await readFile(file)).length > 15_000_000);
    assert.equal(journal.read().length, old);

    const png = `draw-1-${old + 1}.png`;
    await copyFile(favorable, join(dirname(file), png));
    const added = ["draw", "ack_sent", "ready"].map((event, i) => ({
      event,
      ...picture(old + 1),
      ordinal: old + 1 + i,
      png,
    }));
    appendFileSync(file, lines(...added));

    // What the process has read through any call, as the kernel counts it.
    const readSoFar = () =>
      Number(
        /^rchar: (\d+)$/m.exec(readFileSync("/proc/self/io", "utf8"))?.[1],
      );
    const parse = JSON.parse;
    let parsed = 0;
    let result: Awaited<ReturnType<FileJournal["picture"]>>;
    const before = readSoFar();
    JSON.parse = (...args: Parameters<typeof parse>) => {
      parsed++;
      return parse(...args);
    };
    try {
      // The reads of one checked picture.
      const rows = journal.read();
      result = await journal.picture(
        rows.at(-1) as ReceiverRecord,
        new Map(),
        0,
      );
      assert.equal(journal.read().length, old + added.length);
    } finally {
      JSON.parse = parse;
    }
    const bytes = readSoFar() - before;
    console.log(
      `journal reader: ${parsed} lines parsed, ${bytes} bytes read after ${old} old lines`,
    );
    assert.equal(result?.pass, true);
    assert.equal(parsed, added.length);
    assert.ok(bytes < 1_000_000, `${bytes} bytes read`);
  });
}

async function fileJournalCases(pictures: Pictures) {
  const favorable = await pictures.image(expectedWorld(0));
  const unfavorable = await pictures.image(expectedWorld(1));
  for (const mutation of [
    "absolute",
    "relative",
    "wrong-world",
    "stale-seq",
    "stale-generation",
    "nested-path",
    "missing-draw",
    "duplicate-draw",
    "late-draw",
    "different-draw-path",
    "different-frame",
    "missing-frame",
    "wrong-draw-stream",
    "symlink",
    "stale-ready-after-hello",
    "stale-ready-after-move",
    "accepted-frame",
    "missing-submitted",
    "submitted-frame",
    "missing-submitted-frame",
  ] as const) {
    const label = `item-3: FileJournal ${mutation}`;
    if (!selected(label)) continue;
    await focusedCheck(label, async () => {
      const dir = await mkdir(join(pictures.directory, `journal-${mutation}`), {
        recursive: true,
      });
      const directory = required(dir);
      const current = join(directory, "draw-1-30.png");
      const stale = join(directory, "draw-1-1.png");
      const prior = join(directory, "draw-2-30.png");
      const nested = join(directory, "nested", "draw-1-30.png");
      await copyFile(favorable, stale);
      await copyFile(favorable, prior);
      await mkdir(join(directory, "nested"));
      await copyFile(favorable, nested);
      if (mutation === "symlink") await symlink(stale, current);
      else
        await copyFile(
          mutation === "wrong-world" || mutation === "stale-seq"
            ? unfavorable
            : favorable,
          current,
        );
      const journalFile = join(directory, "observations.jsonl");
      const script = new ScriptJournal(pictures, [favorable]);
      const id = { seq: 30, frame: 31 };
      script.append("accepted", {
        ...id,
        frame: mutation === "accepted-frame" ? id.frame + 15 : id.frame,
      });
      const png =
        mutation === "relative"
          ? "draw-1-30.png"
          : mutation === "stale-seq"
            ? stale
            : mutation === "stale-generation"
              ? prior
              : mutation === "nested-path"
                ? nested
                : current;
      const draw = {
        ...id,
        png: mutation === "different-draw-path" ? stale : png,
      };
      if (mutation !== "missing-draw" && mutation !== "late-draw")
        script.append("draw", {
          ...draw,
          frame:
            mutation === "different-frame"
              ? 30
              : mutation === "missing-frame"
                ? undefined
                : draw.frame,
          stream_id:
            mutation === "wrong-draw-stream" ? "different-stream" : "stream",
        });
      if (mutation === "duplicate-draw") script.append("draw", draw);
      if (mutation !== "missing-submitted")
        script.append("ack_sent", {
          ...id,
          frame:
            mutation === "submitted-frame"
              ? id.frame + 15
              : mutation === "missing-submitted-frame"
                ? undefined
                : id.frame,
          stage: "submitted",
        });
      script.append("ready", { ...id, png });
      if (mutation === "late-draw") script.append("draw", draw);
      await writeFile(
        journalFile,
        `${script.rows.map((r) => JSON.stringify(r)).join("\n")}\n`,
      );
      const journal = new FileJournal(directory);
      const now = performance.now.bind(performance);
      try {
        const afterHello = mutation === "stale-ready-after-hello";
        const afterMove = mutation === "stale-ready-after-move";
        const licensed = mutation === "absolute" || mutation === "relative";
        // These need gestures before their deadline expires, which a slow
        // picture read must not prevent; the others need none.
        const gestures = licensed || afterHello || afterMove;
        if (!gestures) {
          // The first read of the journal and of the picture take no time: they
          // must not use up the deadline before the picture is judged. The clock
          // runs on after each, however the driver waits.
          let last = now();
          let excluded = 0;
          performance.now = () => {
            last = now() - excluded;
            return last;
          };
          const read = journal.read.bind(journal);
          journal.read = () => {
            journal.read = read;
            const rows = read();
            excluded = now() - last;
            return rows;
          };
          const picture = journal.picture.bind(journal);
          journal.picture = async (...args) => {
            journal.picture = picture;
            const result = await picture(...args);
            excluded = now() - last;
            return result;
          };
        }
        const result = await recordDrive(
          journal,
          { plan: "clicks", transitionMs: gestures ? 2_000 : 200 },
          {
            sent(payload) {
              if (
                (afterHello && payloadKind(payload) === "hello") ||
                (afterMove && payloadKind(payload) === "move")
              ) {
                const row = script.append("ready", { ...id, png: stale });
                appendFileSync(journalFile, `${JSON.stringify(row)}\n`);
              }
            },
          },
        );
        // A ready that its acceptance or ACK row does not back is never
        // current, so the driver waits without judging or opening a track.
        if (
          mutation === "accepted-frame" ||
          mutation === "missing-submitted" ||
          mutation === "submitted-frame" ||
          mutation === "missing-submitted-frame"
        ) {
          console.log(
            `${label}: ${result.payloads.map(payloadKind).join(",") || "zero payloads"}; ${result.records.map((r) => r.event).join(",")}; ${result.records.at(-1)?.reason}`,
          );
          assert.deepEqual(result.payloads, [], label);
          assert.equal(result.opened, 0, label);
          assert.deepEqual(
            result.records.map((r) => r.event),
            ["inconclusive"],
            label,
          );
          assert.equal(
            result.records.at(-1)?.reason,
            "transition deadline",
            label,
          );
          console.log(`pass ${label}`);
          return;
        }
        const considered = required(
          result.records.filter((r) => r.event === "consider").at(-1),
        );
        console.log(
          `${label}: ${result.payloads.map(payloadKind).join(",") || "zero payloads"}; ${considered.verdict} ${considered.reason ?? ""}; ${result.records.at(-1)?.reason}`,
        );
        assert.deepEqual(
          result.payloads.map(payloadKind),
          licensed
            ? ["hello", "move", "down", "up"]
            : afterHello
              ? ["hello"]
              : afterMove
                ? ["hello", "move"]
                : [],
          label,
        );
        assert.equal(
          result.opened,
          licensed || afterHello || afterMove ? 1 : 0,
          label,
        );
        assert.equal(
          considered.verdict,
          licensed ? "pass" : mutation === "wrong-world" ? "fail" : "unknown",
          label,
        );
        if (!licensed && mutation !== "wrong-world")
          assert.equal(considered.reason, "unreadable PNG", label);
        assert.equal(
          result.records.at(-1)?.reason,
          "transition deadline",
          label,
        );
        console.log(`pass ${label}`);
      } finally {
        performance.now = now;
        journal.close();
      }
    });
  }
}

// A journal line is in the file before it is whole. These drive the real reader
// with a file that ends inside a line.
async function cutJournalCases(pictures: Pictures) {
  const picture = await pictures.image(expectedWorld(0));
  type Edit = {
    append(text: string): void;
    // Appends from a timer, as another program would while the driver waits.
    later(text: string, after?: () => void): void;
    line(event: string): string;
  };
  async function cut(
    name: string,
    options: Partial<DriverOptions>,
    sent: (kind: string, edit: Edit) => void,
    check: (result: Awaited<ReturnType<typeof recordDrive>>) => void,
  ) {
    const label = `cut journal: ${name}`;
    if (!selected(label)) return;
    await focusedCheck(label, async () => {
      const folder = await mkdtemp(join(pictures.directory, "cut-journal-"));
      const file = join(folder, "observations.jsonl");
      await copyFile(picture, join(folder, "draw-1-1.png"));
      const script = new ScriptJournal(pictures, [picture]);
      const id = { seq: 1, frame: 1 };
      script.append("accepted", id);
      script.append("draw", { ...id, png: "draw-1-1.png" });
      script.append("ack_sent", { ...id, stage: "submitted" });
      script.append("ready", { ...id, png: "draw-1-1.png" });
      await writeFile(
        file,
        script.rows.map((r) => `${JSON.stringify(r)}\n`).join(""),
      );
      const journal = new FileJournal(folder);
      let timer: NodeJS.Timeout | undefined;
      const append = (text: string) => appendFileSync(file, text);
      try {
        check(
          await recordDrive(
            journal,
            { plan: "clicks", transitionMs: 2_000, ...options },
            {
              sent: (payload) =>
                sent(payloadKind(payload), {
                  append,
                  later: (text, after) => {
                    timer = setTimeout(() => {
                      after?.();
                      append(text);
                    }, 50);
                  },
                  line: (event) =>
                    `${JSON.stringify(script.append(event, { ...id, reason: event }))}\n`,
                }),
            },
          ),
        );
      } finally {
        clearTimeout(timer);
        journal.close();
        await rm(folder, { recursive: true });
      }
      console.log(`pass ${label}`);
    });
  }

  // The writer ends here: nothing completes the line.
  await cut(
    "a revocation cut short licenses no press",
    {},
    (kind, edit) => {
      if (kind === "move") edit.append(edit.line("invalidated").slice(0, -20));
    },
    ({ result, payloads, records }) => {
      assert.deepEqual(payloads.map(payloadKind), ["hello", "move"]);
      assert.equal(result, "inconclusive");
      assert.equal(records.at(-1)?.reason, "transition deadline");
      // The cut line does not tell yet that the picture is gone.
      assert(!records.some((r) => r.event === "skipped"));
    },
  );
  let completed = false;
  await cut(
    "a line completed later only delays the press",
    { transitionMs: HANG_MS },
    (kind, edit) => {
      if (kind === "move") {
        const row = edit.line("draw_done");
        edit.append(row.slice(0, -20));
        edit.later(row.slice(-20), () => {
          completed = true;
        });
      }
      if (kind === "down") {
        assert(completed, "pressed before the line ended");
        edit.append(edit.line("disconnect"));
      }
    },
    ({ result, payloads, records }) => {
      assert.deepEqual(payloads.map(payloadKind), ["hello", "move", "down"]);
      assert.equal(result, "stopped");
      // The pressed picture was never skipped.
      assert(!records.some((r) => r.event === "skipped"));
    },
  );
  await cut(
    "a held press is released",
    { transitionMs: HANG_MS },
    (kind, edit) => {
      if (kind === "down") {
        const row = edit.line("disconnect");
        edit.append(row.slice(0, -20));
        edit.later(row.slice(-20));
      }
    },
    ({ result, payloads, records }) => {
      assert.deepEqual(payloads.map(payloadKind), [
        "hello",
        "move",
        "down",
        "up",
      ]);
      assert.equal(result, "stopped");
      assert(!records.some((r) => r.event === "superseded"));
    },
  );
}

async function driverCases(pictures: Pictures, timeoutMs: number) {
  const paths: string[] = [];
  for (let step = 0; step <= 3; step++)
    paths.push(await pictures.image(expectedWorld(step)));
  const script = () => new ScriptJournal(pictures, paths);
  const options: DriverOptions = { plan: "clicks", transitionMs: HANG_MS };
  let cases = 0;
  const pass = (label: string) => {
    cases++;
    console.log(`pass driver ${label}`);
  };
  for (const [label, replacement, expected] of [
    ["replacement by the same state licenses the press anew", 0, true],
    ["replacement by another state never licenses the press", 1, false],
    ["terminal invalidation before press", undefined, false],
  ] as const) {
    const journal = script();
    journal.publish(0);
    const result = await recordDrive(
      journal,
      // Only a replacement ends at its deadline, after a move that a slow
      // picture read must not prevent.
      {
        ...options,
        transitionMs: replacement === undefined ? HANG_MS : 2_000,
      },
      {
        sent(payload) {
          if (payloadKind(payload) !== "move") return;
          if (replacement === undefined)
            journal.append("invalidated", { reason: "draw-failure" });
          else journal.publish(replacement);
        },
      },
    );
    assert.equal(
      result.result,
      replacement === undefined ? "stopped" : "inconclusive",
    );
    assert.equal(
      result.records.at(-1)?.reason,
      replacement === undefined ? "draw-failure" : "transition deadline",
    );
    assert.deepEqual(
      result.payloads.map(payloadKind),
      expected ? ["hello", "move", "down", "up"] : ["hello", "move"],
    );
    const send = (kind: string) =>
      result.records.find((r) => r.event === "send" && r.kind === kind);
    if (expected)
      assert(
        required(send("down")?.ready).seq > required(send("move")?.ready).seq,
      );
    pass(label);
  }
  {
    const journal = script();
    journal.publish(0);
    // After the hello, the wait for a ready picture reads twice and the send
    // of the move reads once more. The picture is replaced at that third read.
    let reads: number | undefined;
    const read = journal.read.bind(journal);
    journal.read = () => {
      if (reads !== undefined && ++reads === 3) journal.publish(0);
      return read();
    };
    const result = await recordDrive(
      journal,
      // It ends at its deadline, after gestures that a slow picture read must
      // not prevent.
      { ...options, transitionMs: 2_000 },
      {
        sent(payload) {
          if (payloadKind(payload) === "hello") reads = 0;
        },
      },
    );
    const move = result.records.find((r) => r.kind === "move");
    assert.equal(move?.ready?.seq, 2, "move named a replaced picture");
    assert(!result.records.some((r) => r.event === "skipped"));
    pass("replacement as the move is sent holds the move for the new picture");
  }
  for (const fault of [
    { event: "submit_unresolved" },
    { event: "invalidated", reason: "submit-send" },
    { event: "invalidated", reason: "draw-failure" },
    { event: "invalidated", reason: "malformed-world" },
    { event: "invalidated", reason: "disconnect" },
    { event: "error" },
    { event: "disconnect" },
    { event: "end_read" },
  ]) {
    const journal = script();
    journal.publish(0);
    const result = await recordDrive(journal, options, {
      sent(payload) {
        if (payloadKind(payload) === "down") {
          journal.append(fault.event, { reason: fault.reason });
          // Even a later ready record cannot erase a terminal fault.
          journal.publish(1);
        }
      },
    });
    assert.equal(result.result, "stopped");
    assert.deepEqual(result.payloads.map(payloadKind), [
      "hello",
      "move",
      "down",
    ]);
    assert.equal(result.records.at(-2)?.event, "unresolved");
    assert.equal(result.records.at(-1)?.reason, fault.reason ?? fault.event);
    pass(
      `zero payloads after ${fault.event}${fault.reason ? ` (${fault.reason})` : ""}`,
    );
  }
  {
    const journal = script();
    journal.publish(0);
    let alive = true;
    const result = await recordDrive(
      journal,
      { ...options, transitionMs: HANG_MS },
      {
        alive: () => alive,
        sent(payload) {
          if (payloadKind(payload) === "move") alive = false;
        },
      },
    );
    assert.equal(result.result, "inconclusive");
    assert.equal(result.records.at(-1)?.reason, "input track closed");
    assert.deepEqual(result.payloads.map(payloadKind), ["hello", "move"]);
    pass("zero payloads after the input track closes");
  }
  {
    const journal = script();
    journal.publish(0);
    journal.pending.push(
      () => journal.publish(0),
      () => {
        journal.append("invalidated", { reason: "disconnect" });
        journal.publish(0);
      },
    );
    const result = await recordDrive(journal, { ...options, firstSeq: 3 });
    assert.equal(result.result, "stopped");
    assert.equal(result.records.at(-1)?.reason, "disconnect");
    assert.equal(result.opened, 0);
    assert.deepEqual(result.payloads, []);
    pass("late-ack first-seq gate with later ready after terminal fault");
  }
  {
    const journal = script();
    journal.publish(0);
    const began = performance.now();
    const result = await recordDrive(journal, {
      ...options,
      firstSeq: 2,
      transitionMs: timeoutMs,
    });
    // 30 s: the driver ends at this deadline, not at its own of 60 s.
    assert(performance.now() - began < 30_000, "the deadline was ignored");
    assert.equal(result.result, "inconclusive");
    assert.equal(result.opened, 0);
    assert.deepEqual(result.payloads, []);
    assert.equal(result.records.at(-1)?.reason, "transition deadline");
    pass("short transition timeout before first-seq");
  }
  // The driver reads performance.now, so these two cases move that clock.
  const now = performance.now.bind(performance);
  let skew = 0;
  try {
    {
      // The leg has five minutes, however long one transition may take. The
      // clock stands between the steps: only they count, not what the run takes.
      const start = now();
      performance.now = () => start + skew;
      const journal = script();
      // The clock stands, so a wait would never end. A right driver needs none.
      journal.changed = async () => assert.fail("the driver waited");
      journal.publish(0);
      const result = await recordDrive(
        journal,
        { ...options, transitionMs: 3_600_000 },
        {
          sent(payload) {
            const kind = payloadKind(payload);
            if (kind === "hello") skew = 299_000;
            if (kind === "move") skew = 301_000;
            // Ends a run that outlived its limit, which would otherwise wait.
            if (kind === "down") journal.append("disconnect");
          },
        },
      );
      assert.deepEqual(result.payloads.map(payloadKind), ["hello", "move"]);
      assert.equal(result.result, "inconclusive");
      assert.equal(result.records.at(-1)?.reason, "transition deadline");
      pass("leg limit of five minutes");
    }
    {
      // Three gestures of 40 s each pass the 60 s limit only if each
      // transition starts it again.
      skew = 0;
      performance.now = () => now() + skew;
      const journal = script();
      journal.publish(0);
      let gestures = 0;
      const result = await recordDrive(
        journal,
        { plan: "clicks" },
        {
          sent(payload) {
            if (payloadKind(payload) !== "up") return;
            skew += 40_000;
            const step = ++gestures;
            journal.publish(step);
            journal.pending.push(() => {
              for (let i = 0; i < 10; i++) journal.publish(step);
            });
          },
        },
      );
      assert.equal(result.records.at(-1)?.reason, undefined);
      assert.equal(result.result, "complete");
      assert.equal(gestures, 3);
      pass("transition limit starts again at each transition");
    }
  } finally {
    performance.now = now;
  }
  {
    const journal = script();
    journal.publish(1); // A ready picture of the wrong world cannot open the track.
    journal.pending.push(() => journal.publish(0));
    const result = await recordDrive(journal, options, {
      opened() {
        assert.equal(journal.rows.at(-1)?.seq, 2);
      },
      sent(payload) {
        if (payloadKind(payload) === "hello") journal.append("disconnect");
      },
    });
    assert.equal(result.result, "stopped");
    assert.equal(result.records.at(-1)?.reason, "disconnect");
    assert.deepEqual(result.payloads.map(payloadKind), ["hello"]);
    assert.deepEqual(
      result.records
        .filter((r) => r.event === "consider")
        .map((r) => r.verdict),
      ["fail", "pass"],
    );
    pass("wrong picture cannot license an input track");
  }
  {
    const journal = script();
    journal.publish(0);
    const result = await recordDrive(journal, options, {
      opening() {
        journal.append("invalidated", { reason: "disconnect" });
      },
    });
    assert.equal(result.opened, 0, "track said hello after a terminal fault");
    assert.deepEqual(result.payloads, []);
    assert.equal(result.result, "stopped");
    assert.equal(result.records.at(-1)?.reason, "disconnect");
    pass("terminal fault while the track opens stops before its hello");
  }
  for (const pause of [false, true]) {
    const journal = script();
    journal.publish(0);
    const result = await recordDrive(
      journal,
      // It ends at its deadline, after gestures that a slow picture read must
      // not prevent.
      {
        ...options,
        transitionMs: 2_000,
        pauseAfter: pause ? 1 : undefined,
      },
      {
        sent(payload) {
          if (payloadKind(payload) !== "up") return;
          journal.pending.push(
            () => journal.publish(1),
            () => {
              // The incomplete closure barrier must never license another move.
              for (let i = 0; i < (pause ? 10 : 9); i++) journal.publish(1);
            },
          );
        },
      },
    );
    assert.equal(result.result, "inconclusive");
    assert.equal(result.records.at(-1)?.reason, "transition deadline");
    assert.deepEqual(result.payloads.map(payloadKind), [
      "hello",
      "move",
      "down",
      "up",
    ]);
    assert.equal(
      result.records.some((r) => r.event === "paused"),
      pause,
    );
    pass(
      pause
        ? "pause timeout without resume"
        : "closure timeout after nine further pictures",
    );
  }
  for (const sabotage of [undefined, "center-stuck"] as const) {
    const journal = script();
    journal.publish(0);
    journal.pending.push(() => journal.publish(0));
    let gestures = 0;
    let paused = false;
    let resumed = false;
    let barrier = false;
    const result = await recordDrive(
      journal,
      { ...options, firstSeq: 2, pauseAfter: 1, sabotage },
      {
        opened() {
          assert.equal(journal.rows.at(-1)?.seq, 2);
        },
        sent(payload) {
          const kind = payloadKind(payload);
          if (kind === "move" || kind === "down") {
            assert(
              barrier || gestures === 0,
              "gesture before ten further ready pictures",
            );
            assert(gestures !== 1 || resumed, "gesture during pause");
          }
          if (!sabotage && kind === "down" && gestures === 0)
            journal.publish(0);
          if (kind === "up") {
            gestures++;
            barrier = false;
            const step = gestures;
            journal.pending.push(
              () => journal.publish(step - 1),
              () => journal.publish(step),
              () => {
                for (let i = 0; i < 9; i++) journal.publish(step);
              },
              () => {
                assert(!paused || step > 1);
                barrier = true;
                journal.publish(step);
              },
            );
          }
        },
        emitted(row) {
          if (row.event === "paused") {
            assert(barrier, "paused before ten further ready pictures");
            paused = true;
            const pausedSeq = required(row.ready?.seq);
            journal.pending.push(
              () => {
                assert.equal(gestures, 1);
                journal.publish(1);
              },
              () => {
                assert.equal(gestures, 1);
                journal.resume = true;
                journal.publish(1);
              },
              () => {
                assert(resumed);
                assert.equal(gestures, 1);
                journal.publish(1);
              },
            );
            assert.equal(journal.rows.at(-1)?.seq, pausedSeq);
          } else if (row.event === "resumed") {
            assert(paused && journal.resume);
            resumed = true;
          }
        },
      },
    );
    assert.equal(result.result, "complete");
    assert.equal(gestures, 3);
    assert(paused && resumed && barrier);
    assert.equal(
      result.records.filter((r) => r.event === "superseded").length,
      sabotage ? 0 : 1,
    );
    assert.deepEqual(result.payloads.map(payloadKind), [
      "hello",
      "move",
      "down",
      "up",
      "move",
      "down",
      "up",
      "move",
      "down",
      "up",
      "bye",
    ]);
    const resume = required(result.records.find((r) => r.event === "resumed"));
    const nextMove = required(
      result.records.find(
        (r) => r.kind === "move" && r.ordinal > resume.ordinal,
      ),
    );
    const postResumeReady = required(
      journal.rows.find(
        (r) => r.event === "ready" && r.seq === nextMove.ready?.seq,
      ),
    );
    assert((postResumeReady.end_offset ?? 0) > (resume.journal_offset ?? 0));
    for (const [index, payload] of result.payloads
      .filter((p) => p.type === "events")
      .entries()) {
      const event = required(payload.events?.[0]);
      assert.deepEqual(
        event.position,
        sabotage ? [320, 180] : CLICK_POINTS[Math.floor(index / 3)],
      );
      assert.equal(event.button_mask, payloadKind(payload) === "down" ? 1 : 0);
    }
    pass(
      sabotage
        ? "center-stuck payloads, pause/resume and closure barriers"
        : "first-seq, pause/resume and closure barriers",
    );
  }
  {
    const journal = script();
    journal.publish(0);
    journal.pending.push(() =>
      journal.append("invalidated", { reason: "end" }),
    );
    const result = await recordDrive(journal, { ...options, plan: "no-send" });
    assert.equal(result.opened, 0);
    assert.deepEqual(result.payloads, []);
    assert(
      result.records.some(
        (r) => r.event === "consider" && r.verdict === "pass",
      ),
    );
    assert(result.records.some((r) => r.event === "complete"));
    pass("no-send first picture and end");
  }
  for (const plan of ["observe", "no-send"] as const) {
    const journal = script();
    journal.publish(0);
    journal.resume = true;
    const result = await recordDrive(journal, { ...options, plan });
    assert.equal(result.opened, 0);
    assert.deepEqual(result.payloads, []);
    assert.equal(
      result.records.filter((r) => r.event === "complete").length,
      1,
    );
    pass(`${plan} ends on the runner's signal without input`);
  }
  console.log(`${cases} driver gate cases passed`);
}

type Suite = {
  error: Error | null;
  stopped: boolean;
  seconds: string;
  stdout: string;
  stderr: string;
};

/**
 * One Python self-test suite. At its limit it is told to stop: it names what ran, ends its processes
 * and exits. With `from`, the limit counts from the output that holds it.
 */
function runSuite(
  command: string,
  script: string,
  folder: string,
  cases: string[],
  limit = SUITE_MS,
  from?: string,
) {
  return new Promise<Suite>((resolve) => {
    const began = performance.now();
    let stopped = false;
    let timer: NodeJS.Timeout;
    const stop = () => {
      stopped = true;
      child.kill("SIGTERM");
      // A suite that does not exit, or a process that still holds its output.
      timer = setTimeout(() => {
        child.kill("SIGKILL");
        child.stdout?.destroy();
        child.stderr?.destroy();
      }, HANG_MS);
    };
    const child = execFile(
      command,
      ["-B", join(import.meta.dirname, "lib", script), folder, ...cases],
      { encoding: "utf8" },
      (error, stdout, stderr) => {
        clearTimeout(timer);
        const seconds = ((performance.now() - began) / 1000).toFixed(1);
        const last = [...stdout.matchAll(/case (.+) started$/gm)].at(-1)?.[1];
        const running = /^stopped while running: (.+)$/m.exec(stdout)?.[1];
        resolve({
          error: stopped
            ? new Error(
                `suite ${script} ${cases.join(" ")} was stopped after ${seconds} s; last case started: ${last ?? "none"}; running then: ${running ?? "not reported"}`,
                { cause: error },
              )
            : error,
          stopped,
          seconds,
          stdout,
          stderr,
        });
      },
    );
    timer = setTimeout(stop, from === undefined ? limit : SUITE_MS);
    if (from === undefined) return;
    let seen = "";
    const arm = (chunk: string) => {
      seen += chunk;
      if (!seen.includes(from)) return;
      child.stdout?.off("data", arm);
      clearTimeout(timer);
      timer = setTimeout(stop, limit);
    };
    child.stdout?.on("data", arm);
  });
}

/** The control of a stopped suite: a case that never ends is named and leaves no process. */
async function stoppedSuiteCase(directory: string) {
  const result = await runSuite(
    "/usr/bin/python3",
    "rigid3d-process-selftest.py",
    await mkdtemp(join(directory, "hang-")),
    ["hang"],
    2_000,
    "hang processes ",
  );
  assert(result.stopped, `the hung case ended by itself: ${result.stderr}`);
  const left = /^hang processes (\d+) (\d+)$/m.exec(result.stdout);
  assert(left, "the hung case started no processes");
  for (const pid of left.slice(1))
    assert.throws(
      () => process.kill(Number(pid), 0),
      { code: "ESRCH" },
      `process ${pid} of the stopped suite is left`,
    );
  assert.match(
    result.error?.message ?? "",
    /stopped after [\d.]+ s; last case started: never-ends; running then: never-ends$/,
  );
  console.log(`pass a stopped suite: ${result.error?.message}`);
}

/** A child of this self-test, so that a focused run never starts another. */
async function unknownFocusCase() {
  const name = "no-such-case";
  await assert.rejects(
    promisify(execFile)(
      process.execPath,
      [...process.execArgv, import.meta.filename, name],
      { encoding: "utf8", timeout: 300_000 },
    ),
    (error: { code?: number; stderr?: string }) =>
      error.code === 1 &&
      error.stderr?.includes(`no case matches focus ${name}`) === true,
  );
  console.log("pass an unknown focus name ends nonzero");
}

// No Godot is needed. Keep the synthetic PNGs only for this run.
const scratch = join(import.meta.dirname, "../../.local");
await mkdir(scratch, { recursive: true });
const directory = await mkdtemp(join(scratch, "rigid3d-selftest-"));
try {
  const pictures = await run(directory);
  await staleReadyCases(pictures, 100);
  await terminalSubmitCases(pictures);
  await fileJournalCases(pictures);
  await journalReaderCases(pictures);
  await cutJournalCases(pictures);
  if (selected("stopped suite")) await stoppedSuiteCase(directory);
  if (focus && !matched) throw new Error(`no case matches focus ${focus}`);
  if (focusedFailures.length)
    throw new Error(
      `${focusedFailures.length} controls failed: ${focusedFailures.join("; ")}`,
    );
  if (!focus) {
    await unknownFocusCase();
    await driverCases(pictures, 100);
    const suites = [
      { command: "python3", script: "rigid3d-relay-selftest.py", cases: [] },
      ...[
        [
          "wait",
          "deadline",
          "interrupt",
          "retry",
          "start",
          "real",
          "staged",
          "repeated",
          "camera",
        ],
        ["signals"],
        ["hangup"],
        ["identity"],
        ["sweep"],
        ["leftover"],
        ["commands"],
        ["active"],
        ["windows"],
        ["held", "lost"],
        ["cleanup"],
      ].map((cases) => ({
        // Use the same Linux process APIs as the fixture runner.
        command: "/usr/bin/python3",
        script: "rigid3d-process-selftest.py",
        cases,
      })),
    ];
    const directories = await Promise.all(
      suites.map((_, index) => mkdtemp(join(directory, `python-${index}-`))),
    );
    const results: Suite[] = [];
    // A few at a time: a suite's time limit is for its own work, not for waiting
    // on a processor that all the others hold.
    let next = 0;
    const worker = async () => {
      while (next < suites.length) {
        const index = next++;
        const { command, script, cases } = suites[index];
        const suite = await runSuite(
          command,
          script,
          directories[index],
          cases,
        );
        console.log(
          `suite ${script} ${cases.join(" ")}: ${suite.error ? "failed" : "passed"} in ${suite.seconds} s`,
        );
        results[index] = suite;
      }
    };
    await Promise.all(Array.from({ length: 4 }, worker));
    for (const { stdout, stderr } of results) {
      process.stdout.write(stdout);
      process.stderr.write(stderr);
    }
    const stopped = results.filter((result) => result.stopped);
    if (stopped.length)
      throw new Error(
        stopped.map((result) => result.error?.message).join("\n"),
      );
    const failed = results.find((result) => result.error);
    if (failed) throw failed.error;
    // A group that no suite names, or that did not reach its end, must not pass.
    const { stdout: groups } = await promisify(execFile)(
      "/usr/bin/python3",
      [
        "-B",
        join(import.meta.dirname, "lib/rigid3d-process-selftest.py"),
        "--groups",
      ],
      { encoding: "utf8" },
    );
    assert.deepEqual(
      results
        .flatMap(({ stdout }) => [...stdout.matchAll(/^group (\S+) ended$/gm)])
        .map(([, name]) => name)
        .sort(),
      groups.trim().split("\n").sort(),
      "the groups that ended are not all groups of the process self-test",
    );
  }
} finally {
  try {
    await rm(directory, { recursive: true, force: true });
  } catch (error) {
    // A suite that was cut off can still write here. Its own error comes first.
    console.error(`cannot remove ${directory}: ${error}`);
    process.exitCode = 1;
  }
}
