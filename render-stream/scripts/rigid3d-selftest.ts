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
  CLICK_POINTS,
  checkLeg,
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
      pose: this.leg === "pose" ? this.pose : [0, 0, 0, 0, 0, 0],
      options: {
        prelude: PRELUDE.has(this.leg),
        local_input: this.leg === "local-reference",
      },
      supports_parameters_only: true,
      capture_sample: !off,
      capture_selected: !off,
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
    this.obs("accepted", picture);
    for (const stage of ["received", "applied"] as const) {
      this.obs("ack_sent", { ...picture, stage });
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
    if (mode === "accepted") return this.obs("draw_paused", picture);
    const png = await this.pictures.image({
      camera: sample.camera,
      front: sample.front ?? null,
      rear: sample.rear,
      hud: sample.hud,
    });
    const draw = this.obs("draw", { ...picture, png });
    if (mode === "draw") return draw;
    this.obs("ack_sent", { ...picture, stage: "submitted" });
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
  private considerCurrent(step = this.step): void {
    const ready = required(this.current);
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
    if (ready && kind !== "up")
      this.driverEvent("consider", {
        ready: this.ref(ready),
        step: this.step,
        png_sha256: this.pictures.hash(ready.png!),
        verdict: "pass",
      });
    this.driverEvent("send", {
      kind,
      seq,
      epoch,
      position,
      step:
        kind === "hello"
          ? undefined
          : kind === "up"
            ? this.step - 1
            : this.step,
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
    const ready = this.current;
    assert(ready);
    const point: [number, number] = [...CLICK_POINTS[step]];
    if (this.leg === "center-stuck" && step === 2) point[0] = 320;
    if (this.leg !== "local-reference" && this.inputSeq < 0) {
      this.record("track_opened", { source: 1 });
      this.considerCurrent();
      this.track("hello");
    }
    if (this.leg !== "local-reference") this.track("move", point, ready);
    this.record("ingress", { kind: "move", position: point });
    if (this.leg !== "local-reference") this.track("down", point, ready);
    this.record("ingress", {
      kind: "down",
      button: 1,
      pressed: true,
      position: point,
    });
    this.record("pick", {
      recipient: step === 1 ? "rear" : "front",
      button: 1,
      pressed: true,
      position: point,
      transition: this.version + 1,
    });
    await this.stateChange(step + 1, "pick");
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
    this.considerCurrent(1);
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
      if (
        step === 0 &&
        (this.leg === "invalid-camera" || this.leg === "invalid-geometry")
      )
        await this.invalidRegistration();
    }
    if (this.leg !== "local-reference") {
      const ready = required(this.current);
      this.driverEvent("consider", {
        ready: this.ref(ready),
        step: 3,
        png_sha256: this.pictures.hash(required(ready.png)),
        verdict: "pass",
      });
      this.track("bye");
    }
    this.driverEvent("complete", {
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
        code: 1000,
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
      this.obs("submit_waiting", {
        ...pending,
        event: "submit_waiting",
        ordinal: this.rows.length + 1,
        observer_us: ++this.now,
        end_offset: undefined,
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
      const poll = () =>
        this.obs("submit_race_poll", {
          ...pending,
          event: "submit_race_poll",
          ordinal: this.rows.length + 1,
          observer_us: ++this.now,
          end_offset: undefined,
          open: this.leg === "late-ack-end",
          packets: this.leg === "late-ack-end" ? 1 : 0,
          buffered_before: 104,
          buffered_after: 0,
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
          ? { stage: "submitted" as const }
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
      failed_seq: this.seq,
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
      if (cut < 0) break;
      start = end + 1;
    }
    return rows.map((row, i) => ({ ...row, ordinal: i + 1 }));
  }
  transcript(): Transcript {
    for (const connection of this.live) {
      let close = connection.records.find((row) => row.event === "close");
      if (!close) {
        close = {
          event: "close",
          frame: required(connection.records.at(-1)).frame,
          t_us: ++this.now,
          code: 1000,
          closed_by: "receiver",
          reason:
            this.leg === "late-ack-close"
              ? ""
              : this.leg === "late-ack-end"
                ? "end seen"
                : "peer closed",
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
    ["2.2 pixels missing", topAt(357.8), without("rear"), "unknown", openRear],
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
    assert.equal(
      result.verdict,
      "pass",
      `${leg} baseline: ${JSON.stringify(result.checks.filter((c) => c.verdict !== "pass"))}`,
    );
    console.log(`pass baseline ${leg} (${result.checks.length} checks)`);
  }
  let controls = 0;
  async function control(
    label: string,
    leg: Leg,
    name: string,
    change: (t: Transcript) => void | Promise<void>,
    verdict: Verdict,
    reason: RegExp,
  ): Promise<void> {
    if (!selected(label)) return;
    const transcript = copy(required(baseline.get(leg)));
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
        report.verdict === "pass",
        verdict === "pass",
        `${label}: ${JSON.stringify(report)}`,
      );
      assert.match(required(checked).reason, reason, label);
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
  function unacceptedSend(t: Transcript, connectionIndex: number) {
    const records = t.live[connectionIndex].records;
    const stream = required(records.find((r) => r.event === "open")?.stream_id);
    const prior = required(
      t.host
        .filter((r) => r.event === "selected" && r.stream_id === stream)
        .at(-1),
    );
    const seq = required(prior.seq) + 1;
    const selection = { ...prior, seq };
    t.host.splice(t.host.indexOf(prior) + 1, 0, selection);
    t.host.forEach((r, i) => {
      r.ordinal = i + 1;
    });
    const index = records.findIndex(
      (r) => r.event === "end" || r.event === "close",
    );
    const last = required(records[index - 1]);
    const send = {
      frame: last.frame,
      t_us: (last.t_us + records[index].t_us) / 2,
      sent: {
        seq,
        encoding: "patch",
        bytes: 100,
        sample_frame: prior.frame,
        delivery_frame: last.frame,
      },
    };
    records.splice(index, 0, send);
    return { selection, send, records };
  }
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
          unselectedSend(t).sample_frame = required(
            t.host
              .filter(
                (r) => r.event === "sample" && r.ordinal < registered.ordinal,
              )
              .at(-1),
          ).frame;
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
    "live",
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
    ["ingress", { event: "ingress", kind: "move", position: [320, 180] }],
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
    (t) => {
      considered(t).verdict = "fail";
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
  function skippedReady(t: Transcript, reason = "replacement before send") {
    const first = required(t.driver.find((r) => r.event === "consider"));
    const note: DriverRecord = {
      event: "skipped",
      ordinal: 0,
      ready: { ...required(first.ready) },
      step: first.step,
      reason,
    };
    const next = required(t.driver[t.driver.indexOf(first) + 1]);
    insertDriverBefore(t, next, note);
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
          // A foreign run is already rejected when prefix() cannot find its journal.
          if (field === "run" && value !== undefined) continue;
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
            /driver.*release|driver.*ready/,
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
        const before = t.driver.indexOf(hello(t));
        t.driver = t.driver.filter(
          (r, i) => i >= before || r.event !== "consider",
        );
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
    ] as const)
      await control(
        `sweep-driver-consider: ${leg} unused ${field} ${wrong}`,
        leg,
        "no-input-after-fault",
        (t) => {
          Object.assign(unusedConsider(t), { [field]: wrong });
        },
        verdict,
        /driver.*consider/,
      );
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
            /driver.*consider/,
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
    "sweep-geometry-pair: complete legacy archive without any geometry",
    "live",
    "world-binding",
    (t) => {
      for (const row of t.host) {
        delete row.front_mesh;
        delete row.rear_mesh;
      }
    },
    "pass",
    /accepted worlds match/,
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
          { frame, t_us: 2, state: "await-hello" },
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
          else close.code = 1006;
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
    "item-5: live submitted seq 3 without draw or ready",
    "live",
    "sample-join",
    (t) => {
      t.receiver = t.receiver.filter(
        (r) =>
          !(
            r.generation === 1 &&
            r.seq === 3 &&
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
            (r) => r.stage === "submitted" && r.side === "received",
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
          required(t.relay?.find((r) => r.stage === "submitted")).opcode =
            opcode;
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
  for (const [label, change, verdict, reason] of [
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
    unexpectedCredit,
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
      await assert.rejects(
        readLeg(moved, "pose"),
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
        await assert.rejects(
          readLeg(moved, "pose"),
          /invalid PNG name .*; expected draw-1-1\.png/,
        );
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
        rows.push({ event: "send", kind: "down", ordinal: final.ordinal });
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
      t.driver.push({ event: "complete", ordinal: 1, count: 0 });
    },
    "fail",
    /unarmed peer must have no driver records/,
  );
  await control(
    "item-9-extra: unarmed peer with second observer journal",
    "unarmed-peer",
    "completion",
    (t) => {
      t.driver2 = [{ event: "complete", ordinal: 1, count: 0 }];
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
        if (variant === "wrong step") considered.step = 2;
        if (variant === "after bye") {
          considered.ordinal = bye.ordinal + 1;
          t.driver.splice(t.driver.indexOf(considered), 1);
          t.driver.splice(t.driver.indexOf(bye) + 1, 0, considered);
        }
      },
      variant === "missing hash" || variant === "wrong step"
        ? "unknown"
        : "fail",
      /step 3 (consideration|picture|PNG)/,
    );
  }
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
      /step 3 (consideration|picture|PNG)/,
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
    const record: DriverRecord = { event: "complete", ordinal: 1, count: 0 };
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
        t.relay?.find((r) => r.side === "forwarded" && r.stage === "submitted"),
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
    "late ACK without unresolved",
    "late-ack-close",
    "late-ack",
    (t) => {
      t.receiver = t.receiver.filter((r) => r.event !== "submit_unresolved");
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
    "late ACK decided only by closed_by",
    "late-ack-end",
    "late-ack",
    (t) => {
      t.live[0].records = t.live[0].records.filter((r) => r.event !== "end");
      t.live[0].records.push({
        event: "close",
        frame: 90,
        t_us: 9000,
        closed_by: "host",
      });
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
  const closeAfterRead = (t: Transcript, reason: string) => {
    const unresolved = required(
      t.receiver.find((r) => r.event === "submit_unresolved"),
    );
    beforeRevocation(t, { ...unresolved, event: "end_read" });
    for (const r of t.receiver)
      if (r.event === "invalidated" && r.seq === unresolved.seq)
        r.reason = reason;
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
      closeAfterRead(t, "end");
      delete endRead(t).seq;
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
  await control(
    "CLOSE leg that only shows a drained send",
    "late-ack-close",
    "late-ack",
    (t) => {
      for (const r of t.receiver)
        if (r.event === "submit_unresolved") {
          r.event = "ack_sent";
          r.stage = "submitted";
        }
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
      // drains it.
      const rows = [
        { ...poll, buffered_after: 104, packets: 1 },
        { ...read },
        { ...sent },
        { ...poll, packets: 0 },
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
  return pictures;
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
    opened?: () => void;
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
        alive: () => !closed,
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
    if (replacement) {
      journal.append("invalidated", { reason: "replacement" });
      journal.append("accepted", { seq: 2 });
    } else {
      journal.append("session", { generation: 2, stream_id: "new-stream" });
      journal.append("accepted", {
        generation: 2,
        stream_id: "new-stream",
        seq: 1,
      });
    }
    journal.append("ready", {
      generation: first.generation,
      stream_id: first.stream_id,
      seq: first.seq,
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
          { plan: "clicks", transitionMs: 100 },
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
        const result = await recordDrive(journal, { plan, transitionMs: 100 });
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
      try {
        const afterHello = mutation === "stale-ready-after-hello";
        const afterMove = mutation === "stale-ready-after-move";
        const result = await recordDrive(
          journal,
          { plan: "clicks", transitionMs: 200 },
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
        const licensed = mutation === "absolute" || mutation === "relative";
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
        journal.close();
      }
    });
  }
}

async function driverCases(pictures: Pictures, timeoutMs: number) {
  const paths: string[] = [];
  for (let step = 0; step <= 3; step++)
    paths.push(await pictures.image(expectedWorld(step)));
  const script = () => new ScriptJournal(pictures, paths);
  const options: DriverOptions = { plan: "clicks", transitionMs: 5_000 };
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
      { ...options, transitionMs: 200 },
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
    const result = await recordDrive(journal, {
      ...options,
      firstSeq: 2,
      transitionMs: timeoutMs,
    });
    assert.equal(result.result, "inconclusive");
    assert.equal(result.opened, 0);
    assert.deepEqual(result.payloads, []);
    assert.equal(result.records.at(-1)?.reason, "transition deadline");
    pass("short transition timeout before first-seq");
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
  for (const pause of [false, true]) {
    const journal = script();
    journal.publish(0);
    const result = await recordDrive(
      journal,
      {
        ...options,
        transitionMs: timeoutMs,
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
        ],
        ["signals"],
        ["commands", "active", "windows"],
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
    const results = await Promise.all(
      suites.map(
        ({ command, script, cases }, index) =>
          new Promise<{ error: Error | null; stdout: string; stderr: string }>(
            (resolve) => {
              execFile(
                command,
                [
                  "-B",
                  join(import.meta.dirname, "lib", script),
                  directories[index],
                  ...cases,
                ],
                { encoding: "utf8", timeout: 60_000 },
                (error, stdout, stderr) => resolve({ error, stdout, stderr }),
              );
            },
          ),
      ),
    );
    for (const { stdout, stderr } of results) {
      process.stdout.write(stdout);
      process.stderr.write(stderr);
    }
    const failed = results.find((result) => result.error);
    if (failed) throw failed.error;
  }
} finally {
  await rm(directory, { recursive: true, force: true });
}
