// @vitest-environment node
import { afterEach, describe, expect, it, vi } from "vitest";
import { openAudioTrack as openPublicTrack } from "../src/audio";
import { AudioClockEstimator, RenderAheadMonitor } from "../src/audio/clock";
import {
  type AudioContextLike,
  type AudioStage,
  MainAudioEngine,
} from "../src/audio/mainEngine";
import {
  type OpenAudioTrackOptions,
  openAudioTrack,
} from "../src/audio/session";
import { TakeStore } from "../src/audio/takeStore";
import * as unlock from "../src/audio/unlock";
import {
  type BlockHeader,
  decodeAudioText,
  encodeAudioText,
  encodeBlock,
  keyId,
} from "../src/audio/wire";
import type {
  RenderStreamTransportEvents,
  RenderStreamTransportFactory,
} from "../src/transport";
import * as transportModule from "../src/transport";

class Clock {
  t = 0;
  id = 0;
  timers = new Map<number, { at: number; cb: () => void }>();
  now = () => this.t;
  random = () => 0.5;
  setTimeout = (cb: () => void, ms: number) => {
    const id = ++this.id;
    this.timers.set(id, { at: this.t + ms, cb });
    return id;
  };
  clearTimeout = (id: unknown) => {
    this.timers.delete(id as number);
  };
  advance(ms: number): void {
    const end = this.t + ms;
    for (;;) {
      const next = [...this.timers]
        .filter(([, t]) => t.at <= end)
        .sort((a, b) => a[1].at - b[1].at)[0];
      if (!next) break;
      this.t = next[1].at;
      this.timers.delete(next[0]);
      next[1].cb();
    }
    this.t = end;
  }
}
class Node {
  connections: Node[] = [];
  activeConnections = new Set<Node>();
  calls: (readonly ["connect", Node, ...number[]] | readonly ["disconnect"])[] =
    [];
  disconnected = false;
  numberOfInputs = 1;
  constructor(
    readonly context: Context,
    readonly kind: string,
  ) {
    context.nodes.push(this);
  }
  gain = {
    value: 1,
    setTargetAtTime: (value: number) => {
      this.gain.value = value;
    },
    setValueAtTime: (value: number) => {
      this.gain.value = value;
    },
    linearRampToValueAtTime: (value: number) => {
      this.gain.value = value;
    },
  };
  connect(node: Node, ...indices: number[]) {
    this.connections.push(node);
    this.activeConnections.add(node);
    this.calls.push(["connect", node, ...indices]);
    return node;
  }
  disconnect() {
    this.disconnected = true;
    this.activeConnections.clear();
    this.calls.push(["disconnect"]);
  }
}
class Source extends Node {
  buffer: { planes: Float32Array[]; length: number } | null = null;
  playbackRate = {
    value: 1,
    setValueAtTime: (value: number) => {
      this.playbackRate.value = value;
    },
  };
  offset = { value: 0 };
  starts: number[] = [];
  stops: number[] = [];
  onended: (() => void) | null = null;
  start(at = 0) {
    this.starts.push(at);
  }
  stop(at = 0) {
    this.stops.push(at);
  }
  end() {
    this.onended?.();
  }
}
class Context {
  currentTime = 0;
  sampleRate = 48000;
  state = "running";
  nodes: Node[] = [];
  destination = new Node(this, "destination");
  sources: Source[] = [];
  constants: Source[] = [];
  gains: Node[] = [];
  createChannelSplitter = () => new Node(this, "splitter");
  createChannelMerger = () => new Node(this, "merger");
  decodeAudioData = vi.fn(
    async (_bytes: ArrayBuffer) =>
      this.createBuffer(2, 4800, 48000) as unknown as AudioBuffer,
  );
  createGain = () => {
    const n = new Node(this, "gain");
    this.gains.push(n);
    return n;
  };
  createBufferSource = () => {
    const s = new Source(this, "source");
    s.numberOfInputs = 0;
    this.sources.push(s);
    return s;
  };
  createConstantSource = () => {
    const s = new Source(this, "constant");
    s.numberOfInputs = 0;
    this.constants.push(s);
    return s;
  };
  createBuffer = (channels: number, length: number, sampleRate: number) => {
    const planes = Array.from(
      { length: channels },
      () => new Float32Array(length),
    );
    return {
      planes,
      numberOfChannels: channels,
      duration: length / sampleRate,
      length,
      sampleRate,
      getChannelData: (c: number) => planes[c],
    };
  };
  getOutputTimestamp = () => ({
    contextTime: this.currentTime,
    performanceTime: this.currentTime * 1000,
  });
  resume = vi.fn(async () => {});
  audioWorklet = { addModule: vi.fn(async () => {}) };
  addEventListener = vi.fn();
  removeEventListener = vi.fn();
}
const BANK = "00".repeat(16),
  KEY = keyId("event:/test"),
  HASH = "ab".repeat(32);
const LANE = { id: 1, name: "music", group: "Music" };
const readyMessage = (audio: Record<string, unknown> = {}) => ({
  type: "track-ready",
  protocol: "render-stream-audio/1",
  source: 1,
  kind: "audio",
  format: "gsw-audio/1",
  down_format: null,
  keepalive_ms: 1000,
  max_message_bytes: 4096,
  rate: { messages_per_second: 1000, burst: 2000 },
  audio: {
    clock_us: 0,
    rate: 48000,
    lane_block_frames: 512,
    codec: "pcm16",
    godot: true,
    fmod: true,
    lanes: [LANE],
    ...audio,
  },
});
const cue = (more = {}) => ({
  type: "cue",
  key_id: KEY,
  key: "event:/test",
  kind: "oneshot",
  group: "SFX",
  pitch: 1,
  volume: 1,
  ...more,
});
const header = (more: Partial<BlockHeader> = {}): BlockHeader => ({
  kind: 1,
  flags: 3,
  lane: 0,
  codec: 0,
  channels: 2,
  stream: 1,
  block: 0,
  rate: 48000,
  frames: 2,
  made_us: 0n,
  due_us: 0n,
  sent_us: 0n,
  ...more,
});
function pcm(values: number[]): Uint8Array {
  const b = new Uint8Array(values.length * 2);
  const v = new DataView(b.buffer);
  values.forEach((n, i) => {
    v.setInt16(i * 2, n, true);
  });
  return b;
}
function fakeTransport(carrier: "websocket" | "webtransport" = "websocket") {
  const links: {
    on: RenderStreamTransportEvents;
    sent: string[];
    closes: [number, string][];
    protocol: string;
  }[] = [];
  const transport: RenderStreamTransportFactory = (_ep, protocol, on) => {
    const link = {
      on,
      protocol,
      sent: [] as string[],
      closes: [] as [number, string][],
    };
    links.push(link);
    return {
      carrier,
      send: (t) => link.sent.push(t),
      close: (c, r) => {
        link.closes.push([c, r]);
      },
      fetchResource: async () => {
        throw new Error("unexpected fetch");
      },
    };
  };
  return { links, transport };
}
async function setup(
  extra: Partial<OpenAudioTrackOptions> = {},
  carrier: "websocket" | "webtransport" = "websocket",
) {
  const clock = new Clock(),
    context = new Context();
  const { links, transport } = fakeTransport(carrier);
  const track = openAudioTrack({
    url: "ws://localhost/render-stream",
    credential: "ab".repeat(32),
    context: context as unknown as AudioContextLike,
    transport,
    clock,
    reconnect: false,
    ...extra,
  });
  await Promise.resolve();
  const link = links[0];
  const text = (v: Record<string, unknown>) =>
    link.on.message(
      JSON.stringify({ ...v, t: clock.t * 1000, s: clock.t * 1000 }),
    );
  const ready = (v = readyMessage()) => {
    link.on.open();
    link.on.message(JSON.stringify(v));
  };
  const snapshot = (gains = { SFX: 1, Music: 0.5 }, bankset = BANK) =>
    text({
      type: "audio-state",
      godot: { buses: [], voices: [] },
      fmod: { bankset, groups: gains, lanes: [LANE] },
    });
  const block = (h = header(), bytes = pcm([32767, -32768, 16384, -16384])) =>
    link.on.message(encodeBlock(h, bytes).buffer as ArrayBuffer);
  const messages = () => link.sent.filter(Boolean).map((t) => JSON.parse(t));
  const finish = () => {
    text({ type: "take-ready", key_id: KEY, stream: 1, hash: HASH });
  };
  return {
    track,
    clock,
    context,
    links,
    link,
    text,
    ready,
    snapshot,
    block,
    messages,
    finish,
  };
}

describe("audio session", () => {
  it("starts the connection deadline after the credential provider resolves", async () => {
    let provide!: (credential: string) => void;
    const session = await setup({
      credential: () =>
        new Promise<string>((resolve) => {
          provide = resolve;
        }),
      connectTimeoutMs: 100,
    });
    session.clock.advance(500);
    expect(session.links).toHaveLength(0);
    expect(session.track.state).toBe("connecting");
    provide("token");
    await Promise.resolve();
    expect(session.links).toHaveLength(1);
    session.clock.advance(99);
    expect(session.track.state).toBe("connecting");
    session.clock.advance(1);
    expect(session.track.state).toBe("closed");
    expect(await session.track.finished).toMatchObject({
      reason: "track-connect-timeout",
      by: "client",
      willReconnect: false,
    });
    expect(session.links[0].closes).toEqual([[1000, "track-connect-timeout"]]);
    expect(session.clock.timers.size).toBe(0);
  });

  it("supports connection limits beyond the maximum browser timer delay", async () => {
    const session = await setup({ connectTimeoutMs: 0x80000000 });
    expect([...session.clock.timers.values()].map((timer) => timer.at)).toEqual(
      [0x7fffffff],
    );
    session.clock.advance(0x7fffffff);
    expect(session.track.state).toBe("connecting");
    expect(session.link.closes).toEqual([]);
    session.clock.advance(1);
    expect(session.track.state).toBe("closed");
    expect(await session.track.finished).toMatchObject({
      reason: "track-connect-timeout",
      willReconnect: false,
    });
  });

  it("forwards additive sample load timing and cold flags to onStage", async () => {
    const stages: AudioStage[] = [];
    const fetchAsset = vi.fn(async () => new ArrayBuffer(44));
    const s = await setup({ fetchAsset, onStage: (row) => stages.push(row) });
    s.ready();
    s.snapshot();
    s.text({
      type: "sample",
      id: 1,
      variants: [{ codec: "wav", hash: HASH, bytes: 44 }],
      channels: 2,
      rate: 48000,
      length_ms: 100,
      loop: { mode: "disabled", begin: 0, end: 0 },
      store: true,
    });
    const start = (voice: number) =>
      s.text({
        type: "start",
        voice,
        sample: 1,
        bus: 0,
        offset_s: 0,
        pitch: 1,
        volumes: [1, 1, 1, 1, 1, 1, 1, 1],
      });
    start(1);
    for (let i = 0; i < 12; i++) await Promise.resolve();
    start(2);
    for (let i = 0; i < 12; i++) await Promise.resolve();
    const loads = stages.filter((row) => row.type === "sample-load");
    expect(loads).toEqual([
      {
        type: "sample-load",
        sample: 1,
        fetch_ms: expect.any(Number),
        decode_ms: expect.any(Number),
        bytes: 44,
        codec: "wav",
        store: true,
        cached: false,
        trigger: "register",
        handledMs: s.clock.t,
      },
    ]);
    expect(stages.filter((row) => row.type === "sample-start")).toEqual(
      [true, false].map((cold, index) => ({
        type: "sample-start",
        voice: index + 1,
        contextTime: 0,
        t: 0,
        handledMs: s.clock.t,
        cold,
      })),
    );
    expect(fetchAsset).toHaveBeenCalledTimes(1);
    expect(s.context.sources.map((source) => source.starts)).toEqual([
      [0],
      [0],
    ]);
    s.track.close();
  });
  it("shares the track handshake while offering only the audio subprotocol", async () => {
    const s = await setup({ client: "test-web", codecs: ["mp3", "wav"] });
    s.ready();
    expect(s.link.protocol).toBe("render-stream-audio.1");
    expect(s.messages()[0]).toMatchObject({
      type: "track-hello",
      protocol: "render-stream-audio/1",
      kind: "audio",
      formats: ["gsw-audio/1"],
      client: "test-web",
      audio: { codecs: ["pcm16"], sample_codecs: ["mp3", "wav"] },
    });
    expect(s.track.state).toBe("open");
    expect(s.track.ready?.lane_block_frames).toBe(512);
    s.track.close();
  });
  it("retains the snapshot and sample registrations independently of the view", async () => {
    const s = await setup();
    s.ready();
    s.snapshot();
    s.text({
      type: "sample",
      id: 1,
      variants: [{ codec: "wav", hash: HASH, bytes: 44 }],
      channels: 2,
      rate: 48000,
      length_ms: 1,
      loop: { mode: "disabled", begin: 0, end: 0 },
      store: true,
    });
    s.text({
      type: "sample-variant",
      id: 1,
      codec: "mp3",
      hash: HASH,
      bytes: 10,
    });
    expect(s.track.snapshot?.fmod?.bankset).toBe(BANK);
    expect(s.track.samples.get(1)).toMatchObject({
      variants: [{ codec: "wav" }, { codec: "mp3" }],
    });
    s.text({ type: "sample-drop", id: 1 });
    expect(s.track.samples.size).toBe(0);
    s.track.close();
  });
  it("advertises stored ids in pages of at most 100 with reset only on the first", async () => {
    const store = new TakeStore();
    for (let i = 0; i < 205; i++)
      store.put({
        bankset: BANK,
        keyId: i.toString(16).padStart(32, "0"),
        hash: HASH,
        pcm: [new Float32Array(1), new Float32Array(1)],
        frames: 1,
      });
    store.put({
      bankset: "ff".repeat(16),
      keyId: HASH.slice(0, 32),
      hash: HASH,
      pcm: [new Float32Array(1), new Float32Array(1)],
      frames: 1,
    });
    const s = await setup({ store });
    s.ready();
    s.snapshot();
    const pages = s.messages().filter((m) => m.type === "have");
    expect(pages.map((p) => p.key_ids.length)).toEqual([100, 100, 5]);
    expect(pages.map((p) => p.reset)).toEqual([true, false, false]);
    expect(pages.every((p) => p.bankset === BANK)).toBe(true);
    s.track.close();
  });
  it("sends an empty initial have reset, then subscribes lanes with positive group gain", async () => {
    const s = await setup();
    s.ready();
    s.snapshot({ SFX: 1, Music: 0 });
    expect(s.messages().filter((m) => m.type === "have")).toEqual([
      { type: "have", bankset: BANK, key_ids: [], reset: true },
    ]);
    s.text({ type: "groups", gains: { Music: 0.3 }, snapshot: false });
    expect(s.messages().filter((m) => m.type === "lanes")).toEqual([
      { type: "lanes", ids: [1] },
    ]);
    s.text({ type: "groups", gains: { Music: 0 }, snapshot: false });
    expect(
      s
        .messages()
        .filter((m) => m.type === "lanes")
        .at(-1).ids,
    ).toEqual([]);
    s.track.close();
  });
  it("caps the initial have union at 4096 without evicting a supplied store", async () => {
    const store = new TakeStore();
    for (let i = 0; i < 4097; i++)
      store.put({
        bankset: BANK,
        keyId: i.toString(16).padStart(32, "0"),
        hash: HASH,
        pcm: [new Float32Array(1), new Float32Array(1)],
        frames: 1,
      });
    const s = await setup({ store });
    s.ready();
    s.snapshot();
    const pages = s.messages().filter((m) => m.type === "have");
    expect(new Set(pages.flatMap((p) => p.key_ids)).size).toBe(4096);
    expect(pages.every((p) => p.key_ids.length <= 100)).toBe(true);
    expect(pages.map((p) => p.reset)).toEqual(pages.map((_, i) => i === 0));
    expect(store.ids(BANK)).toHaveLength(4097);
    s.track.close();
  });
  it("keeps a completed take playable without advertising past the have cap", async () => {
    const store = new TakeStore();
    for (let i = 0; i < 4096; i++)
      store.put({
        bankset: BANK,
        keyId: i.toString(16).padStart(32, "0"),
        hash: HASH,
        pcm: [new Float32Array(1), new Float32Array(1)],
        frames: 1,
      });
    const s = await setup({ store });
    s.ready();
    s.snapshot();
    const before = s.messages().filter((m) => m.type === "have").length;
    s.text(cue());
    s.text({
      type: "take-start",
      key_id: KEY,
      stream: 1,
      frames: 2,
      bankset: BANK,
    });
    s.block();
    s.finish();
    const pages = s.messages().filter((m) => m.type === "have");
    expect(pages).toHaveLength(before);
    expect(new Set(pages.flatMap((p) => p.key_ids)).size).toBe(4096);
    expect(store.ids(BANK)).toHaveLength(4097);
    const count = s.context.sources.length;
    s.text(cue());
    expect(s.context.sources).toHaveLength(count + 1);
    expect(s.context.sources.at(-1)?.buffer?.length).toBe(2);
    expect(s.track.state).toBe("open");
    s.track.close();
  });
  it.each([
    false,
    true,
  ])("aborts unavailable take assembly and drains its voices (ended before abort: %s)", async (endedBefore) => {
    const store = new TakeStore(),
      cached = keyId("event:/cached");
    store.put({
      bankset: BANK,
      keyId: cached,
      hash: HASH,
      frames: 2,
      pcm: [new Float32Array(2), new Float32Array(2)],
    });
    const s = await setup({ store });
    s.ready();
    s.snapshot();
    s.text(cue());
    s.text({
      type: "take-start",
      key_id: KEY,
      stream: 1,
      frames: 4,
      bankset: BANK,
    });
    s.block(header({ flags: 1 }));
    const source = s.context.sources[0];
    const gain = source.connections[0] as Node;
    if (endedBefore) source.end();
    s.text({ type: "take-unavailable", key_id: KEY, reason: "link-down" });
    if (!endedBefore) source.end();
    expect(
      (store as unknown as { streams: Map<number, unknown> }).streams.size,
    ).toBe(0);
    expect(gain.disconnected).toBe(true);
    // Blocks already in flight after link-down must not close the Godot audio track.
    s.block(header({ block: 1, flags: 2 }));
    expect(s.track.state).toBe("open");
    expect(s.context.sources).toHaveLength(1);
    s.text(cue({ key_id: cached, key: "event:/cached" }));
    expect(s.context.sources).toHaveLength(2);
    expect(store.peek(BANK, cached)).toBeDefined();
    expect(store.peek(BANK, KEY)).toBeUndefined();
    s.track.close();
  });
  it("reports render-ahead steps to the owner on all-main without diagnostics", async () => {
    const onRenderAheadStep = vi.fn();
    const s = await setup({ onRenderAheadStep });
    try {
      s.ready();
      s.snapshot();
      s.clock.t = 1000;
      s.context.currentTime = 1.033;
      s.context.getOutputTimestamp = () => ({
        contextTime: 0.997,
        performanceTime: 997,
      });
      const reply = () => s.text({ type: "clock", c: 0, h: 1000000 });
      for (let i = 0; i < 3; i++) reply();
      s.context.currentTime += 0.3333;
      reply();
      expect(onRenderAheadStep).not.toHaveBeenCalled();
      reply();
      expect(onRenderAheadStep).toHaveBeenCalledExactlyOnceWith({
        renderAheadMs: expect.closeTo(366.3, 5),
        baseMs: expect.closeTo(33, 5),
        stepMs: expect.closeTo(333.3, 5),
      });
      reply();
      reply();
      expect(onRenderAheadStep).toHaveBeenCalledTimes(1);
    } finally {
      s.track.close();
      await s.track.finished;
    }
  });
  it("probes eight clocks 50 ms apart and then one every five seconds", async () => {
    const s = await setup();
    s.ready();
    s.snapshot();
    // Incoming keepalives keep this test focused on the media clock, not track-idle.
    for (let i = 0; i < 6; i++) {
      s.clock.advance(1000);
      s.link.on.message("");
    }
    expect(
      s
        .messages()
        .filter((m) => m.type === "clock")
        .map((m) => m.c),
    ).toEqual([0, 50, 100, 150, 200, 250, 300, 350, 5350]);
    s.track.close();
    expect(s.clock.timers.size).toBe(0);
  });
  it("assembles first-sight PCM, advertises only complete takes, and plays a later cue synchronously", async () => {
    const s = await setup();
    s.ready();
    s.snapshot();
    s.text(cue({ pitch: 2, volume: 0.5 }));
    s.text({
      type: "take-start",
      key_id: KEY,
      stream: 1,
      frames: 4,
      bankset: BANK,
    });
    s.block(header({ flags: 1 }));
    s.block(header({ block: 1, flags: 2 }), pcm([0, 8192, -8192, 0]));
    expect(s.context.sources).toHaveLength(2);
    expect(s.track.store.peek(BANK, KEY)).toBeUndefined();
    expect(s.context.sources[0].starts[0]).toBe(0.005);
    expect(s.context.sources[1].starts[0]).toBeCloseTo(0.005 + 2 / 96000);
    expect(s.context.sources[0].playbackRate.value).toBe(2);
    s.finish();
    expect(s.track.store.peek(BANK, KEY)?.pcm[1]).toEqual(
      new Float32Array([-1, -0.5, 0.25, 0]),
    );
    expect(
      s
        .messages()
        .filter((m) => m.type === "have")
        .at(-1),
    ).toMatchObject({ reset: false, key_ids: [KEY] });
    s.context.currentTime = 10;
    const count = s.link.sent.length;
    s.text(cue());
    expect(s.context.sources.at(-1)?.starts).toEqual([10]);
    expect(s.context.sources.at(-1)?.buffer?.length).toBe(4);
    expect(s.link.sent.length).toBe(count);
    const cachedBuffer = s.context.sources.at(-1)?.buffer;
    s.text(cue());
    expect(s.context.sources.at(-1)?.buffer).toBe(cachedBuffer);
    s.track.close();
  });
  it("preserves repeated cold cues before and during take delivery", async () => {
    const s = await setup();
    s.ready();
    s.snapshot();
    s.text(cue());
    s.text(cue());
    s.text({
      type: "take-start",
      key_id: KEY,
      stream: 1,
      frames: 2,
      bankset: BANK,
    });
    s.text(cue());
    s.block();
    s.finish();
    expect(s.context.sources).toHaveLength(3);
    s.track.close();
  });
  it("applies snapshot gains and group updates to active voices", async () => {
    const s = await setup();
    s.ready();
    s.snapshot({ SFX: 0.25, Music: 1 });
    s.text(cue({ volume: 0.5 }));
    s.text({
      type: "take-start",
      key_id: KEY,
      stream: 1,
      frames: 2,
      bankset: BANK,
    });
    s.block();
    s.finish();
    const gain = s.context.sources[0].connections[0] as Node;
    expect(gain.gain.value).toBe(0.125);
    s.text({ type: "groups", gains: { SFX: 0 }, snapshot: false });
    expect(gain.gain.value).toBe(0);
    s.text(cue());
    expect(s.context.sources).toHaveLength(1);
    s.track.close();
  });
  it("drops a lane backlog after a stall and handles gaps and new epochs", async () => {
    const s = await setup();
    s.ready();
    s.snapshot();
    const laneHeader = (more = {}) =>
      header({ kind: 2, lane: 1, frames: 512, flags: 4, ...more });
    s.block(laneHeader(), new Uint8Array());
    expect(s.context.sources[0].starts[0]).toBeCloseTo(0.06);
    s.clock.t = 2000;
    s.context.currentTime = 2;
    s.block(laneHeader({ block: 1, due_us: 10667n }), new Uint8Array());
    expect(s.context.sources).toHaveLength(1);
    s.block(
      laneHeader({ block: 200, due_us: 2000000n, flags: 12 }),
      new Uint8Array(),
    );
    expect(s.context.sources[1].starts[0]).toBeCloseTo(2.06);
    s.block(
      laneHeader({ stream: 2, block: 0, due_us: 2010667n }),
      new Uint8Array(),
    );
    expect(s.context.sources[0].stops).toHaveLength(1);
    expect(s.context.sources[1].stops).toHaveLength(1);
    s.block(
      laneHeader({ stream: 1, block: 201, due_us: 2020000n }),
      new Uint8Array(),
    );
    expect(s.context.sources).toHaveLength(3);
    s.track.close();
  });
  it("gates the tiny keepalive on actual source activity and restores it on end", async () => {
    const s = await setup();
    expect(s.context.constants[0].offset.value).toBe(1e-5);
    s.ready();
    s.snapshot();
    s.text(cue());
    s.text({
      type: "take-start",
      key_id: KEY,
      stream: 1,
      frames: 2,
      bankset: BANK,
    });
    s.block();
    s.finish();
    expect(s.context.constants[0].stops).toHaveLength(1);
    s.context.sources[0].end();
    expect(s.context.constants).toHaveLength(2);
    s.track.close();
    expect(s.context.constants[1].stops).toHaveLength(1);
    expect(s.context.sources[0].stops).toHaveLength(0);
  });
  it("retains decoded takes but clears in-flight state and timers on reconnect", async () => {
    const s = await setup({ reconnect: { initialMs: 250, maxMs: 1000 } });
    s.ready();
    s.snapshot();
    s.text(cue());
    s.text({
      type: "take-start",
      key_id: KEY,
      stream: 1,
      frames: 2,
      bankset: BANK,
    });
    s.block();
    s.finish();
    s.link.on.close(1001, "audio-stalled");
    expect(s.track.state).toBe("reconnecting");
    expect(s.track.snapshot).toBeNull();
    s.clock.advance(250);
    const next = s.links[1];
    next.on.open();
    next.on.message(JSON.stringify(readyMessage()));
    next.on.message(
      JSON.stringify({
        type: "audio-state",
        t: 0,
        s: 0,
        godot: null,
        fmod: { bankset: BANK, groups: { SFX: 1 }, lanes: [LANE] },
      }),
    );
    expect(
      next.sent.map((t) => JSON.parse(t)).find((m) => m.type === "have"),
    ).toMatchObject({ reset: true, key_ids: [KEY] });
    s.track.close();
    expect(s.clock.timers.size).toBe(0);
  });
  it("preserves audio-overflow and its minimum one-second retry delay", async () => {
    const closes: unknown[] = [];
    const s = await setup({
      reconnect: { initialMs: 10, maxMs: 20 },
      onClose: (i) => closes.push(i),
    });
    s.ready();
    s.link.on.close(1013, "audio-overflow");
    expect(closes[0]).toMatchObject({
      reason: "audio-overflow",
      reconnectInMs: 1000,
    });
    s.clock.advance(999);
    expect(s.links).toHaveLength(1);
    s.clock.advance(1);
    expect(s.links).toHaveLength(2);
    s.track.close();
  });
  it("does not relabel ordinary track-rate errors", async () => {
    const s = await setup();
    s.ready();
    s.link.on.close(1008, "track-rate");
    expect(await s.track.finished).toMatchObject({ reason: "track-rate" });
  });
  it.each([
    "protocol",
    "codec",
    "frames",
  ])("rejects invalid ready %s", async (bad) => {
    const s = await setup();
    const m = readyMessage();
    if (bad === "protocol") m.protocol = "render-stream-track/1";
    if (bad === "codec") m.audio.codec = "opus";
    if (bad === "frames") m.audio.lane_block_frames = 256;
    s.ready(m);
    expect(await s.track.finished).toMatchObject({
      code: 1002,
      reason: "audio-protocol",
    });
    expect(s.clock.timers.size).toBe(0);
  });
  it("rejects PCM before a snapshot and invalid PCM after it", async () => {
    const a = await setup();
    a.ready();
    a.block();
    expect(await a.track.finished).toMatchObject({ reason: "audio-protocol" });
    const b = await setup();
    b.ready();
    b.snapshot();
    b.link.on.message(new ArrayBuffer(2));
    expect(await b.track.finished).toMatchObject({ reason: "audio-protocol" });
  });
  it("passes handshake refusals through without playing anything", async () => {
    const s = await setup();
    s.link.on.open();
    s.link.on.message(
      '{"type":"track-error","reason":"track-unauthorized","detail":"wrong"}',
    );
    s.link.on.close(1008, "track-unauthorized");
    expect(await s.track.finished).toMatchObject({
      reason: "track-unauthorized",
      detail: "wrong",
      opened: false,
    });
    expect(s.context.sources).toHaveLength(0);
  });
  it("keeps binary lane traffic alive under the shared inbound watchdog", async () => {
    const s = await setup();
    s.ready();
    s.snapshot();
    for (let i = 0; i < 5; i++) {
      s.clock.advance(900);
      s.context.currentTime = s.clock.t / 1000;
      s.block(
        header({
          kind: 2,
          lane: 1,
          frames: 512,
          flags: 4,
          block: i,
          due_us: BigInt(s.clock.t * 1000),
        }),
        new Uint8Array(),
      );
    }
    expect(s.track.state).toBe("open");
    s.track.close();
  });
});

describe("audio track output", () => {
  const paths = [
    "main",
    "worker",
    "worklet",
    "worker-fallback",
    "worklet-fallback",
  ] as const;
  // Recorded with the original destination routing, including close and fallback cleanup.
  const defaultCallCounts = {
    main: { nodes: 41, connects: 51, disconnects: 46 },
    worker: { nodes: 32, connects: 42, disconnects: 37 },
    worklet: { nodes: 25, connects: 35, disconnects: 28 },
    "worker-fallback": { nodes: 49, connects: 59, disconnects: 54 },
    "worklet-fallback": { nodes: 48, connects: 58, disconnects: 53 },
  };
  const tracks: ReturnType<typeof openPublicTrack>[] = [];

  class FakeWorker {
    static instances: FakeWorker[] = [];
    onerror: (() => void) | null = null;
    onmessage: ((event: { data: unknown }) => void) | null = null;
    postMessage = vi.fn();
    terminate = vi.fn();
    constructor() {
      FakeWorker.instances.push(this);
    }
    receive(data: unknown) {
      this.onmessage?.({ data });
    }
  }
  class FakeWorklet extends Node {
    port = {
      onmessage: null as ((event: { data: unknown }) => void) | null,
      close: vi.fn(),
      postMessage: vi.fn((message: { kind: string }) => {
        if (message.kind === "port")
          queueMicrotask(() =>
            this.port.onmessage?.({ data: { kind: "ready" } }),
          );
      }),
    };
    constructor(context: Context) {
      super(context, "worklet");
    }
  }
  function environment() {
    FakeWorker.instances = [];
    vi.spyOn(performance, "now").mockReturnValue(0);
    vi.stubGlobal("isSecureContext", true);
    vi.stubGlobal("Worker", FakeWorker);
    vi.stubGlobal("AudioWorkletNode", FakeWorklet);
    const prelude = vi.spyOn(unlock, "playAudioPrelude");
    const { links, transport } = fakeTransport();
    const factory = vi
      .spyOn(transportModule, "carrierTransport")
      .mockReturnValue(transport);
    return { links, factory, prelude };
  }
  afterEach(async () => {
    for (const track of tracks.splice(0)) {
      track.close();
      await track.finished;
    }
    await settle();
    vi.restoreAllMocks();
    vi.unstubAllGlobals();
    vi.useRealTimers();
  });
  const settle = async () => {
    for (let i = 0; i < 12; i++) await Promise.resolve();
  };
  const asContext = (context: Context) =>
    context as unknown as AudioContextLike;
  const asOutput = (node: Node) => node as unknown as AudioNode;

  // Connect the page's Worker stub to the actual worker entry, keeping the
  // carrier and timers under test control for both worker sink modes.
  let workerMessage: ((event: MessageEvent) => void) | undefined;
  async function connectWorker(worker: FakeWorker) {
    vi.stubGlobal("onmessage", null);
    let terminated = false;
    vi.stubGlobal("postMessage", (data: unknown) => {
      queueMicrotask(() => {
        if (!terminated) worker.receive(data);
      });
    });
    if (!workerMessage) {
      await import("../src/audio/transport.worker");
      workerMessage = globalThis.onmessage!;
    }
    const receive = (data: unknown) =>
      workerMessage!(new MessageEvent("message", { data }));
    worker.postMessage.mockImplementation(receive);
    worker.terminate.mockImplementation(() => {
      terminated = true;
      receive({ kind: "close" });
    });
    receive(worker.postMessage.mock.calls[0][0]);
    await settle();
  }

  async function connectingTrack(
    path: (typeof paths)[number],
    connectTimeoutMs?: number,
  ) {
    vi.useFakeTimers();
    vi.spyOn(Math, "random").mockReturnValue(0.5);
    const env = environment();
    const onClose = vi.fn();
    const options = {
      url: "ws://localhost/render-stream",
      credential: "token",
      context: asContext(new Context()),
      path: path.startsWith("worker")
        ? ("worker" as const)
        : path === "main"
          ? ("main" as const)
          : ("worklet" as const),
      reconnect: { initialMs: 10, maxMs: 20 },
      readyTimeoutMs: 40,
      connectTimeoutMs,
      onClose,
    };
    const track = openPublicTrack(options);
    tracks.push(track);
    // Asynchronous worklet setup and fallback must use the original value.
    options.connectTimeoutMs = 1;
    await settle();
    if (path !== "main") {
      const worker = FakeWorker.instances.at(-1)!;
      if (path.endsWith("fallback")) worker.onerror!();
      else await connectWorker(worker);
    }
    await settle();
    expect(env.links).toHaveLength(1);
    return { track, links: env.links, onClose };
  }

  it.each(
    paths,
  )("bounds each connection attempt on the %s path", async (path) => {
    const { track, links, onClose } = await connectingTrack(path, 100);
    await vi.advanceTimersByTimeAsync(99);
    expect(track.state).toBe("connecting");
    expect(onClose).not.toHaveBeenCalled();
    await vi.advanceTimersByTimeAsync(1);
    expect(track.state).toBe("reconnecting");
    expect(links[0].closes).toEqual([[1000, "track-connect-timeout"]]);
    expect(onClose).toHaveBeenLastCalledWith(
      expect.objectContaining({
        reason: "track-connect-timeout",
        opened: false,
        willReconnect: true,
        reconnectInMs: 10,
      }),
    );
    await vi.advanceTimersByTimeAsync(10);
    expect(links).toHaveLength(2);
    links[0].on.open();
    expect(links[0].sent).toEqual([]);
    await vi.advanceTimersByTimeAsync(99);
    expect(track.state).toBe("connecting");
    await vi.advanceTimersByTimeAsync(1);
    expect(track.state).toBe("reconnecting");
    expect(links[1].closes).toEqual([[1000, "track-connect-timeout"]]);
    expect(onClose).toHaveBeenLastCalledWith(
      expect.objectContaining({ reconnectInMs: 20 }),
    );
    await vi.advanceTimersByTimeAsync(20);
    expect(links).toHaveLength(3);
    await vi.advanceTimersByTimeAsync(99);
    links[2].on.open();
    expect(links[2].sent).toHaveLength(1);
    await vi.advanceTimersByTimeAsync(39);
    expect(track.state).toBe("connecting");
    await vi.advanceTimersByTimeAsync(1);
    expect(onClose).toHaveBeenLastCalledWith(
      expect.objectContaining({ reason: "track-ready-timeout" }),
    );
    await vi.advanceTimersByTimeAsync(20);
    expect(links).toHaveLength(4);
    links[3].on.open();
    links[3].on.message(JSON.stringify(readyMessage()));
    await settle();
    expect(track.state).toBe("open");
    links[3].on.close(1006, "");
    await settle();
    await vi.advanceTimersByTimeAsync(10);
    expect(links).toHaveLength(5);
    await vi.advanceTimersByTimeAsync(100);
    expect(links[4].closes).toEqual([[1000, "track-connect-timeout"]]);
  });

  it.each(
    paths,
  )("clears the connection timer on close on the %s path", async (path) => {
    const { track, links, onClose } = await connectingTrack(path, 100);
    await vi.advanceTimersByTimeAsync(99);
    track.close();
    await track.finished;
    links[0].on.open();
    await vi.advanceTimersByTimeAsync(500);
    expect(track.state).toBe("closed");
    expect(links[0].closes).toEqual([[1000, "client-close"]]);
    expect(links[0].sent).toEqual([]);
    expect(links).toHaveLength(1);
    expect(onClose).toHaveBeenCalledTimes(1);
    expect(vi.getTimerCount()).toBe(0);
  });

  it.each(
    paths,
  )("waits indefinitely without a connection timeout on the %s path", async (path) => {
    const { track, links, onClose } = await connectingTrack(path);
    await vi.advanceTimersByTimeAsync(60_000);
    expect(track.state).toBe("connecting");
    expect(links).toHaveLength(1);
    expect(links[0].closes).toEqual([]);
    expect(onClose).not.toHaveBeenCalled();
    links[0].on.open();
    await vi.advanceTimersByTimeAsync(40);
    expect(onClose).toHaveBeenLastCalledWith(
      expect.objectContaining({ reason: "track-ready-timeout" }),
    );
  });

  it.each([
    0,
    -1,
    Infinity,
    NaN,
    null,
    "100",
  ])("refuses invalid connectTimeoutMs %s at the call", (value) => {
    const env = environment();
    for (const path of ["main", "worker", "worklet"] as const) {
      const context = new Context();
      expect(() =>
        tracks.push(
          openPublicTrack({
            url: "ws://localhost/render-stream",
            credential: "token",
            context: asContext(context),
            path,
            connectTimeoutMs: value as number,
          }),
        ),
      ).toThrow("connectTimeoutMs");
      expect(context.resume).not.toHaveBeenCalled();
    }
    expect(env.factory).not.toHaveBeenCalled();
    expect(FakeWorker.instances).toHaveLength(0);
  });

  const sample = {
    type: "sample",
    id: 1,
    variants: [{ codec: "wav", hash: HASH, bytes: 44 }],
    channels: 2,
    rate: 48000,
    length_ms: 100,
    loop: { mode: "disabled", begin: 0, end: 0 },
    store: true,
    t: 0,
    s: 0,
  };
  const start = {
    type: "start",
    voice: 1,
    sample: 1,
    bus: 1,
    offset_s: 0,
    pitch: 1,
    volumes: Array(8).fill(1),
    t: 0,
    s: 0,
  };
  const master = {
    name: "Master",
    send: -1,
    volume_db: 0,
    mute: false,
    solo: false,
  };
  const snapshot = {
    type: "audio-state",
    t: 0,
    s: 0,
    godot: { buses: [master, { ...master, name: "SFX", send: 0 }], voices: [] },
    fmod: { bankset: BANK, groups: { SFX: 1, Music: 1 }, lanes: [LANE] },
  };
  const reroute = { type: "bus", bus: 1, op: "send", value: -1, t: 0, s: 0 };
  const laneHeader = header({ kind: 2, lane: 1, frames: 512, flags: 4 });

  async function playTrack(
    env: ReturnType<typeof environment>,
    context: Context,
    path: (typeof paths)[number],
    output?: Node,
    open = openPublicTrack,
  ) {
    const from = context.nodes.length;
    const track = open({
      url: "ws://localhost/render-stream",
      credential: "token",
      context: asContext(context),
      path: path.startsWith("worker")
        ? "worker"
        : path === "main"
          ? "main"
          : "worklet",
      reconnect: false,
      fetchAsset: async () => new ArrayBuffer(44),
      ...(output ? { output: asOutput(output) } : {}),
    });
    tracks.push(track);
    await settle();
    if (path.endsWith("fallback")) {
      const worker = FakeWorker.instances.at(-1)!;
      worker.onerror!();
      await settle();
      expect(worker.terminate).toHaveBeenCalledTimes(1);
      expect(
        context.nodes
          .slice(from)
          .every(
            (node) =>
              node.kind !== "worklet" || node.activeConnections.size === 0,
          ),
      ).toBe(true);
    }
    if (path === "main" || path.endsWith("fallback")) {
      const link = env.links.at(-1)!;
      const send = (event: object) =>
        link.on.message(JSON.stringify({ t: 0, s: 0, ...event }));
      link.on.open();
      link.on.message(JSON.stringify(readyMessage()));
      send(snapshot);
      send(cue());
      send({
        type: "take-start",
        key_id: KEY,
        stream: 1,
        frames: 2,
        bankset: BANK,
      });
      link.on.message(
        encodeBlock(header(), pcm([1, 2, 3, 4])).buffer as ArrayBuffer,
      );
      send({ type: "take-ready", key_id: KEY, stream: 1, hash: HASH });
      link.on.message(
        encodeBlock(laneHeader, new Uint8Array()).buffer as ArrayBuffer,
      );
      send(sample);
      send(start);
      await settle();
      send(reroute);
    } else {
      const worker = FakeWorker.instances.at(-1)!;
      const send = (...items: unknown[]) => {
        if (path === "worker")
          worker.receive({ kind: "batch", postedMs: 0, items });
        else for (const item of items) worker.receive(item);
      };
      send(
        { kind: "state", data: "open" },
        { kind: "open", data: readyMessage().audio },
        { kind: "sample-snapshot", data: { mapped: 0, snapshot } },
      );
      if (path === "worker") {
        send(
          {
            kind: "take",
            data: {
              bankset: BANK,
              keyId: KEY,
              hash: HASH,
              frames: 2,
              pcm: [new Float32Array(2), new Float32Array(2)],
            },
          },
          {
            epoch: 0,
            command: {
              kind: "play",
              key: `${BANK}/${KEY}`,
              cue: cue({ t: 0, s: 0 }),
              handledMs: 0,
            },
          },
          {
            epoch: 0,
            command: {
              kind: "lane-block",
              block: { header: laneHeader },
              lane: LANE,
              due: 0,
            },
          },
        );
      } else {
        expect(worker.postMessage).toHaveBeenCalledWith(
          expect.objectContaining({
            kind: "init",
            port: expect.any(MessagePort),
          }),
          [expect.any(MessagePort)],
        );
      }
      send(
        { kind: "sample", data: { mapped: 0, event: sample } },
        { kind: "sample", data: { mapped: 0, event: start } },
      );
      await settle();
      send({ kind: "sample", data: { mapped: 0, event: reroute } });
    }
    expect(track.state).toBe("open");
    return { track, nodes: context.nodes.slice(from) };
  }

  function assertRouting(
    nodes: Node[],
    output: Node,
    context: Context,
    path: (typeof paths)[number],
  ) {
    const keepAliveGains = new Set(
      context.constants.flatMap((source) => source.connections),
    );
    const audible = nodes.filter(
      (node) =>
        node.kind === "source" ||
        (node.kind === "worklet" && node.activeConnections.size),
    );
    expect(audible).toHaveLength(path === "worklet" ? 2 : 3);
    for (const node of nodes) {
      for (const target of node.connections) {
        if (keepAliveGains.has(node)) expect(target).toBe(context.destination);
        else expect(target === output || nodes.includes(target)).toBe(true);
      }
    }
    const terminals = (node: Node): Node[] => {
      if (node === output || node === context.destination) return [node];
      return [...node.activeConnections].flatMap(terminals);
    };
    for (const node of audible) {
      expect(new Set(terminals(node))).toEqual(new Set([output]));
    }
    if (path === "worklet") {
      const mixer = audible.find((node) => node.kind === "worklet")!;
      expect([...mixer.activeConnections]).toEqual([output]);
      expect(
        nodes.filter((node) => node.activeConnections.has(output)),
      ).toEqual([mixer]);
      expect((mixer as FakeWorklet).port.postMessage).toHaveBeenCalledWith({
        kind: "sample-active",
        count: 1,
      });
    }
  }
  function trace(nodes: Node[], output: Node, context: Context) {
    const keepAliveGains = new Set(
      context.constants.flatMap((source) => source.connections),
    );
    return nodes.map((node) => ({
      kind: node.kind,
      calls: node.calls.map((call) =>
        call[0] === "disconnect"
          ? call
          : [
              "connect",
              keepAliveGains.has(node) && call[1] === context.destination
                ? "keepalive"
                : call[1] === output
                  ? "output"
                  : nodes.indexOf(call[1]),
              ...call.slice(2),
            ],
      ),
      ...(node instanceof Source
        ? { starts: [...node.starts], stops: [...node.stops] }
        : {}),
    }));
  }

  it.each(paths)("uses the destination by default on %s", async (path) => {
    const env = environment(),
      context = new Context();
    const playing = await playTrack(env, context, path);
    assertRouting(playing.nodes, context.destination, context, path);
    expect(env.prelude).toHaveBeenCalledTimes(1);
    playing.track.close();
    await playing.track.finished;
    const nodes = context.nodes.slice(1);
    const calls = nodes.flatMap((node) => node.calls);
    expect({
      nodes: nodes.length,
      connects: calls.filter(([kind]) => kind === "connect").length,
      disconnects: calls.filter(([kind]) => kind === "disconnect").length,
    }).toEqual(defaultCallCounts[path]);
    expect(
      context.nodes.slice(1).every((node) => node.activeConnections.size === 0),
    ).toBe(true);
  });
  it.each(
    paths,
  )("isolates two caller outputs and preserves the graph on %s", async (path) => {
    const env = environment(),
      baseline = new Context();
    const defaultTrack = await playTrack(env, baseline, path);
    defaultTrack.track.close();
    await defaultTrack.track.finished;
    const defaultTrace = trace(
      baseline.nodes.slice(1),
      baseline.destination,
      baseline,
    );

    const context = new Context();
    const first = context.createGain(),
      second = context.createGain();
    const downstream = context.createGain();
    first.gain.value = 0.3;
    second.gain.value = 0.7;
    first.connect(downstream);
    second.connect(downstream);
    downstream.connect(context.destination);
    const before = context.nodes.length;
    const a = await playTrack(env, context, path, first);
    const b = await playTrack(env, context, path, second);
    assertRouting(a.nodes, first, context, path);
    assertRouting(b.nodes, second, context, path);
    expect(first.gain.value).toBe(0.3);
    expect(second.gain.value).toBe(0.7);
    first.gain.value = 0.1;
    second.gain.value = 0.9;
    const secondTrace = trace(b.nodes, second, context);
    const closingAt = context.nodes.length;
    a.track.close();
    await a.track.finished;
    const aNodes = [...a.nodes, ...context.nodes.slice(closingAt)];
    expect(aNodes.every((node) => node.activeConnections.size === 0)).toBe(
      true,
    );
    expect(trace(aNodes, first, context)).toEqual(defaultTrace);
    expect(b.track.state).toBe("open");
    expect(trace(b.nodes, second, context)).toEqual(secondTrace);
    assertRouting(b.nodes, second, context, path);
    b.track.close();
    await b.track.finished;
    expect(
      context.nodes
        .slice(before)
        .every((node) => node.activeConnections.size === 0),
    ).toBe(true);
    expect(first.calls).toEqual([["connect", downstream]]);
    expect(second.calls).toEqual([["connect", downstream]]);
    expect(downstream.calls).toEqual([["connect", context.destination]]);
    expect(first.gain.value).toBe(0.1);
    expect(second.gain.value).toBe(0.9);
  });

  it("keeps separate worklet outputs when reusing an options object", async () => {
    environment();
    const context = new Context();
    const first = context.createGain(),
      second = context.createGain();
    const options: OpenAudioTrackOptions = {
      url: "ws://localhost/render-stream",
      credential: "token",
      context: asContext(context),
      path: "worklet",
      reconnect: false,
      output: asOutput(first),
    };
    tracks.push(openPublicTrack(options));
    options.output = asOutput(second);
    tracks.push(openPublicTrack(options));
    await settle();
    const mixers = context.nodes.filter((node) => node.kind === "worklet");
    expect(mixers).toHaveLength(2);
    expect([...mixers[0].activeConnections]).toHaveLength(1);
    expect(mixers[0].activeConnections.has(first)).toBe(true);
    expect([...mixers[1].activeConnections]).toHaveLength(1);
    expect(mixers[1].activeConnections.has(second)).toBe(true);
  });

  it.each([
    "worker-fallback",
    "worklet-fallback",
  ] as const)("retains the original output after options reassignment on %s", async (path) => {
    const env = environment(),
      context = new Context();
    const first = context.createGain(),
      second = context.createGain();
    const playing = await playTrack(env, context, path, first, (options) => {
      const track = openPublicTrack(options);
      options.output = asOutput(second);
      return track;
    });
    assertRouting(playing.nodes, first, context, path);
  });

  it("preserves an inherited output getter across worker fallback", async () => {
    const env = environment(),
      context = new Context();
    const output = context.createGain();
    class OptionsWithOutput {
      get output() {
        return asOutput(output);
      }
    }
    const playing = await playTrack(
      env,
      context,
      "worker-fallback",
      undefined,
      (options) =>
        openPublicTrack(Object.assign(new OptionsWithOutput(), options)),
    );
    assertRouting(playing.nodes, output, context, "worker-fallback");
  });

  it.each([
    "main",
    "worker",
    "worklet",
  ] as const)("rejects invalid outputs before opening the %s path", (path) => {
    const env = environment(),
      context = new Context();
    const foreign = new Context().createGain(),
      noInput = context.createConstantSource();
    const initialNodes = context.nodes.length;
    for (const output of [foreign, noInput]) {
      expect(() => {
        tracks.push(
          openPublicTrack({
            url: "ws://localhost/render-stream",
            credential: "token",
            context: asContext(context),
            path,
            output: asOutput(output),
          }),
        );
      }).toThrow(TypeError);
    }
    expect(env.prelude).not.toHaveBeenCalled();
    expect(context.resume).not.toHaveBeenCalled();
    expect(context.audioWorklet.addModule).not.toHaveBeenCalled();
    expect(env.factory).not.toHaveBeenCalled();
    expect(env.links).toHaveLength(0);
    expect(FakeWorker.instances).toHaveLength(0);
    expect(context.nodes).toHaveLength(initialNodes);
  });
});

describe("audio media clock", () => {
  it("confirms a render-ahead step using fresh output stamps", () => {
    const monitor = new RenderAheadMonitor();
    let now = 1000;
    const sample = (renderAheadMs: number, ageMs = 3) => {
      now += 5000;
      const performanceTime = now - ageMs;
      return monitor.sample(now / 1000 + renderAheadMs / 1000, now, {
        contextTime: performanceTime / 1000,
        performanceTime,
      });
    };
    for (let i = 0; i < 6; i++) expect(sample(32.5)).toBeNull();
    expect(sample(54.6)).toBeNull();
    expect(sample(102.9, 211)).toBeNull();
    expect(sample(365.8)).toBeNull();
    const step = sample(366.4);
    expect(step?.renderAheadMs).toBeCloseTo(366.4, 5);
    expect(step?.baseMs).toBeCloseTo(32.5, 5);
    expect(Math.abs((step?.stepMs ?? 0) - 333.9)).toBeLessThanOrEqual(0.5);
    expect(sample(364)).toBeNull();
    monitor.reset();
    expect(sample(33)).toBeNull();
  });
  it("uses the minimum RTT midpoint and getOutputTimestamp to map capture time", () => {
    const c = new AudioClockEstimator();
    c.reset(5000000, 1000);
    c.request(1000);
    expect(c.reply(1000, 5010000, 1020)).toBe(true);
    c.request(1100);
    c.reply(1100, 5115000, 1130);
    expect(c.snapshot()).toEqual({ offsetMs: 4000, rttMs: 20 });
    const context = new Context();
    context.getOutputTimestamp = () => ({
      contextTime: 10,
      performanceTime: 2000,
    });
    expect(
      c.contextTime(6000000, context as unknown as AudioContext, 2000),
    ).toBe(10);
    expect(c.reply(777, 9000000, 800)).toBe(false);
    c.request(1200);
    c.reply(1200, 5210000, 1210);
    expect(c.snapshot()).toEqual({ offsetMs: 4005, rttMs: 10 });
  });
  it("falls back while output timestamps are unavailable or not initialized", () => {
    const c = new AudioClockEstimator();
    c.reset(5000000, 1000);
    const context = new Context();
    context.currentTime = 2;
    context.getOutputTimestamp = () => ({ contextTime: 0, performanceTime: 0 });
    expect(
      c.contextTime(6000000, context as unknown as AudioContext, 2000),
    ).toBe(2);
  });
});

describe("take assembly and text validation", () => {
  it("assembles silent blocks as zeros and refuses missing, repeated or premature final blocks", () => {
    const s = new TakeStore();
    s.begin(1, KEY, 2, BANK);
    expect(() =>
      s.append({ header: header({ block: 1 }), payload: pcm([0, 0, 0, 0]) }),
    ).toThrow("audio-protocol");
    expect(() => s.finish(1, KEY, HASH)).toThrow("audio-protocol");
    s.append({ header: header({ flags: 7 }), payload: new Uint8Array() });
    expect(() =>
      s.append({ header: header(), payload: pcm([0, 0, 0, 0]) }),
    ).toThrow("audio-protocol");
    expect(s.finish(1, KEY, HASH).pcm[0]).toEqual(new Float32Array(2));
    s.begin(2, KEY, 4, BANK);
    expect(() =>
      s.append({ header: header({ stream: 2 }), payload: pcm([0, 0, 0, 0]) }),
    ).toThrow("audio-protocol");
  });
  it("refuses invalid JSON, oversized have, mismatched keys and unknown event types", () => {
    expect(() => decodeAudioText("{")).toThrow("audio-protocol");
    expect(() =>
      decodeAudioText(JSON.stringify({ ...cue(), key_id: BANK, t: 0, s: 0 })),
    ).toThrow("audio-protocol");
    expect(() => decodeAudioText('{"type":"unknown","t":0,"s":0}')).toThrow(
      "audio-protocol",
    );
    expect(() =>
      encodeAudioText({
        type: "have",
        bankset: BANK,
        key_ids: Array(101).fill(KEY),
        reset: false,
      }),
    ).toThrow("audio-protocol");
  });
});

it("queues have pages through the advertised token bucket without losing ids", async () => {
  const store = new TakeStore();
  for (let i = 0; i < 205; i++)
    store.put({
      bankset: BANK,
      keyId: i.toString(16).padStart(32, "0"),
      hash: HASH,
      pcm: [new Float32Array(1), new Float32Array(1)],
      frames: 1,
    });
  const s = await setup({ store });
  const m = readyMessage();
  m.rate = { messages_per_second: 10, burst: 1 };
  s.ready(m);
  s.snapshot();
  expect(s.messages().filter((m) => m.type === "have")).toHaveLength(0);
  s.clock.advance(1000);
  s.link.on.message("");
  expect(
    s
      .messages()
      .filter((m) => m.type === "have")
      .map((m) => m.key_ids.length),
  ).toEqual([100, 100, 5]);
  const clocks = s
    .messages()
    .filter((m) => m.type === "clock")
    .map((m) => m.c);
  expect(clocks[1]).toBeGreaterThan(50);
  s.track.close();
  expect(s.clock.timers.size).toBe(0);
});

it("can be closed repeatedly without leaking output", async () => {
  const s = await setup();
  s.track.close();
  s.track.close();
  expect(s.context.constants[0].stops).toHaveLength(1);
  expect(s.clock.timers.size).toBe(0);
});

it("gates loop lanes by cue identity and accepts a keyless loop-stop-all", async () => {
  const s = await setup();
  s.ready();
  s.snapshot();
  s.block(
    header({ kind: 2, lane: 1, frames: 512, flags: 4 }),
    new Uint8Array(),
  );
  const blockGain = s.context.sources[0].connections[0] as Node;
  const laneGain = blockGain.connections[0] as Node;
  s.text(cue({ kind: "loop-start", group: "Music" }));
  expect(laneGain.gain.value).toBe(0.5);
  s.text(cue({ kind: "loop-stop", group: "Music" }));
  expect(laneGain.gain.value).toBe(0);
  s.text(cue({ kind: "loop-start", group: "Music" }));
  expect(laneGain.gain.value).toBe(0.5);
  s.text(cue({ kind: "loop-stop-all", group: "Music", key: "", key_id: BANK }));
  expect(laneGain.gain.value).toBe(0);
  expect(s.track.state).toBe("open");
  s.track.close();
});

it("keeps callback failures out of protocol validation", async () => {
  const s = await setup({
    onEvent: () => {
      throw new Error("consumer callback");
    },
    onStage: () => {
      throw new Error("consumer diagnostic");
    },
  });
  s.ready();
  const pending: VoidFunction[] = [];
  const spy = vi
    .spyOn(globalThis, "queueMicrotask")
    .mockImplementation((cb) => {
      pending.push(cb);
    });
  try {
    s.snapshot();
    expect(s.track.state).toBe("open");
    expect(pending).toHaveLength(2);
  } finally {
    spy.mockRestore();
    s.track.close();
  }
});

it("treats group names as data rather than inherited object properties", async () => {
  const s = await setup();
  s.ready();
  s.snapshot();
  s.text(cue({ group: "constructor" }));
  s.text({
    type: "take-start",
    key_id: KEY,
    stream: 1,
    frames: 2,
    bankset: BANK,
  });
  s.block();
  s.finish();
  const blockGain = s.context.sources[0].connections[0] as Node;
  expect((blockGain.connections[0] as Node).gain.value).toBe(1);
  s.track.close();
});

it("plays a Godot sample through the audio session and shares its keepalive gate", async () => {
  const fetchAsset = vi.fn(async () => new ArrayBuffer(64));
  const s = await setup({ fetchAsset });
  s.ready();
  s.snapshot();
  s.text({
    type: "sample",
    id: 1,
    variants: [{ codec: "wav", hash: HASH, bytes: 64 }],
    channels: 2,
    rate: 48000,
    length_ms: 100,
    loop: { mode: "disabled", begin: 0, end: 0 },
    store: false,
  });
  s.text({
    type: "start",
    voice: 1,
    sample: 1,
    bus: -1,
    offset_s: 0,
    pitch: 1,
    volumes: [1, 1, 1, 1, 1, 1, 1, 1],
  });
  for (let i = 0; i < 12; i++) await Promise.resolve();
  expect(s.context.sources).toHaveLength(1);
  expect(s.context.sources[0].starts).toEqual([0]);
  expect(fetchAsset).toHaveBeenCalledExactlyOnceWith(HASH, {
    store: false,
    cache: "no-store",
  });
  expect(s.context.constants[0].stops).toHaveLength(1);
  s.context.sources[0].end();
  expect(s.context.constants).toHaveLength(2);
  s.text({ type: "stop", voice: 1, reason: "end" });
  expect(s.context.sources[0].stops).toHaveLength(0);
  expect(s.messages().some((m) => m.type === "stop")).toBe(false);
  s.track.close();
});
it("closes audio-protocol on an out-of-range Godot bus index", async () => {
  const s = await setup();
  s.ready();
  s.snapshot();
  s.text({ type: "bus", op: "volume_db", bus: 9, value: 0 });
  expect(s.track.state).toBe("closed");
  expect(s.link.closes).toContainEqual([1000, "audio-protocol"]);
  s.track.close();
});
it("closes on an asset rejection and cancels late fetches when the track closes", async () => {
  for (const rejecting of [true, false]) {
    let resolve!: (bytes: ArrayBuffer) => void;
    const s = await setup({
      fetchAsset: () =>
        rejecting
          ? Promise.reject(new Error("asset failed"))
          : new Promise((r) => {
              resolve = r;
            }),
    });
    s.ready();
    s.snapshot();
    s.text({
      type: "sample",
      id: 1,
      variants: [{ codec: "wav", hash: HASH, bytes: 64 }],
      channels: 2,
      rate: 48000,
      length_ms: 100,
      loop: { mode: "disabled", begin: 0, end: 0 },
      store: false,
    });
    s.text({
      type: "start",
      voice: 1,
      sample: 1,
      bus: 0,
      offset_s: 0,
      pitch: 1,
      volumes: [1, 1, 1, 1, 1, 1, 1, 1],
    });
    for (let i = 0; i < 12; i++) await Promise.resolve();
    if (rejecting) expect(s.track.state).toBe("closed");
    else {
      s.track.close();
      resolve(new ArrayBuffer(64));
      for (let i = 0; i < 12; i++) await Promise.resolve();
    }
    expect(s.context.sources).toHaveLength(0);
    s.track.close();
  }
});

describe("audio take byte credit", () => {
  const payload = new Uint8Array(8192);
  function begin(s: Awaited<ReturnType<typeof setup>>, blocks: number) {
    s.text({
      type: "take-start",
      key_id: KEY,
      stream: 1,
      frames: blocks * 2048,
      bankset: BANK,
    });
  }
  function take(
    s: Awaited<ReturnType<typeof setup>>,
    block: number,
    last = false,
  ) {
    s.block(
      header({
        frames: 2048,
        block,
        flags: (block === 0 ? 1 : 0) | (last ? 2 : 0),
      }),
      payload,
    );
  }
  const acks = (s: Awaited<ReturnType<typeof setup>>) =>
    s.messages().filter((m) => m.type === "ack");

  it.each([
    "websocket",
    "webtransport",
  ] as const)("arms credit and acknowledges over 1 MB of takes only on WebSocket (%s)", async (carrier) => {
    const s = await setup({ credit: true }, carrier);
    s.ready();
    s.snapshot();
    begin(s, 128);
    for (let block = 0; block < 128; block++) take(s, block, block === 127);
    expect(s.messages()[0].audio).toEqual({
      codecs: ["pcm16"],
      sample_codecs: ["wav"],
      ...(carrier === "websocket" ? { credit_bytes: 65536 } : {}),
    });
    expect(acks(s)).toEqual(
      carrier === "websocket"
        ? Array.from({ length: 64 }, (_, i) => ({
            type: "ack",
            bytes: (i + 1) * 16480,
          }))
        : [],
    );
    expect(s.track.state).toBe("open");
    s.track.close();
  });

  it("opts in at hello and acknowledges two 8240 B takes only after takeBlock returns", async () => {
    const s = await setup({ credit: true });
    s.ready();
    s.snapshot();
    expect(s.messages()[0].audio.credit_bytes).toBe(65536);
    begin(s, 4);
    const handled = vi.spyOn(MainAudioEngine.prototype, "takeBlock");
    const sent = vi.spyOn(s.link.sent, "push");
    try {
      take(s, 0);
      expect(acks(s)).toEqual([]);
      take(s, 1);
      expect(acks(s)).toEqual([{ type: "ack", bytes: 16480 }]);
      expect(handled).toHaveBeenCalledTimes(2);
      expect(sent).toHaveBeenCalledExactlyOnceWith(
        '{"type":"ack","bytes":16480}',
      );
      expect(sent.mock.invocationCallOrder[0]).toBeGreaterThan(
        handled.mock.invocationCallOrder[1],
      );
      take(s, 2);
      take(s, 3, true);
      expect(acks(s)).toEqual([
        { type: "ack", bytes: 16480 },
        { type: "ack", bytes: 32960 },
      ]);
    } finally {
      handled.mockRestore();
      sent.mockRestore();
      s.track.close();
    }
  });
  it("never acknowledges lane blocks", async () => {
    const s = await setup({ credit: true });
    s.ready();
    s.snapshot();
    for (let block = 0; block < 16; block++)
      s.block(
        header({
          kind: 2,
          lane: 1,
          frames: 512,
          block,
          flags: block === 0 ? 1 : 0,
        }),
        new Uint8Array(2048),
      );
    expect(acks(s)).toEqual([]);
    expect(s.track.state).toBe("open");
    s.track.close();
  });
  it.each([
    undefined,
    false,
  ])("keeps unarmed hello and more than 1 MB of takes free of acks (credit: %s)", async (credit) => {
    const s = await setup({ credit });
    s.ready();
    s.snapshot();
    expect(s.messages()[0].audio).not.toHaveProperty("credit_bytes");
    begin(s, 128);
    for (let block = 0; block < 128; block++) take(s, block, block === 127);
    expect(acks(s)).toEqual([]);
    expect(s.track.state).toBe("open");
    s.track.close();
  });
  it("resets handled and acknowledged bytes on reconnect, ignoring the old generation", async () => {
    const s = await setup({
      credit: true,
      reconnect: { initialMs: 250, maxMs: 1000 },
    });
    s.ready();
    s.snapshot();
    begin(s, 4);
    take(s, 0);
    take(s, 1);
    take(s, 2);
    expect(acks(s)).toEqual([{ type: "ack", bytes: 16480 }]);
    s.link.on.close(1001, "audio-stalled");
    s.clock.advance(250);
    const next = s.links[1];
    next.on.open();
    next.on.message(JSON.stringify(readyMessage()));
    next.on.message(
      JSON.stringify({
        type: "audio-state",
        t: 0,
        s: 0,
        godot: null,
        fmod: { bankset: BANK, groups: {}, lanes: [LANE] },
      }),
    );
    next.on.message(
      JSON.stringify({
        type: "take-start",
        t: 0,
        s: 1,
        key_id: KEY,
        stream: 1,
        frames: 4096,
        bankset: BANK,
      }),
    );
    const nextAcks = () =>
      next.sent
        .filter(Boolean)
        .map((t) => JSON.parse(t))
        .filter((m) => m.type === "ack");
    s.link.on.message(
      encodeBlock(header({ frames: 2048, block: 3, flags: 2 }), payload)
        .buffer as ArrayBuffer,
    );
    next.on.message(
      encodeBlock(header({ frames: 2048, flags: 1 }), payload)
        .buffer as ArrayBuffer,
    );
    expect(nextAcks()).toEqual([]);
    next.on.message(
      encodeBlock(header({ frames: 2048, block: 1, flags: 2 }), payload)
        .buffer as ArrayBuffer,
    );
    expect(nextAcks()).toEqual([{ type: "ack", bytes: 16480 }]);
    expect(s.track.state).toBe("open");
    s.track.close();
    expect(s.clock.timers.size).toBe(0);
  });
  it("does not carry an ack into a new connection when handling closes the old one", async () => {
    const s = await setup({
      credit: true,
      reconnect: { initialMs: 250, maxMs: 1000 },
    });
    s.ready();
    s.snapshot();
    begin(s, 4);
    take(s, 0);
    const original = MainAudioEngine.prototype.takeBlock;
    const handled = vi
      .spyOn(MainAudioEngine.prototype, "takeBlock")
      .mockImplementationOnce(function (this: MainAudioEngine, block, pcm) {
        original.call(this, block, pcm);
        s.link.on.close(1001, "audio-stalled");
      });
    try {
      take(s, 1);
      s.clock.advance(250);
      const next = s.links[1];
      next.on.open();
      next.on.message(JSON.stringify(readyMessage()));
      expect(next.sent.filter((text) => text.includes('"type":"ack"'))).toEqual(
        [],
      );
      expect(s.track.state).toBe("open");
    } finally {
      handled.mockRestore();
      s.track.close();
    }
  });
  it("queues acks through the existing rate bucket and drops queued acks on reconnect", async () => {
    const s = await setup({
      credit: true,
      reconnect: { initialMs: 250, maxMs: 1000 },
    });
    const ready = readyMessage();
    ready.rate = { messages_per_second: 10, burst: 1 };
    s.ready(ready);
    s.snapshot();
    begin(s, 4);
    for (let block = 0; block < 4; block++) take(s, block, block === 3);
    expect(acks(s)).toEqual([]);
    s.clock.advance(300);
    expect(acks(s)).toEqual([{ type: "ack", bytes: 16480 }]);
    s.link.on.close(1001, "audio-stalled");
    s.clock.advance(250);
    const next = s.links[1];
    next.on.open();
    next.on.message(JSON.stringify(readyMessage()));
    s.clock.advance(1000);
    expect(next.sent.filter((t) => t.includes('"type":"ack"'))).toEqual([]);
    s.track.close();
    expect(s.clock.timers.size).toBe(0);
  });
});
