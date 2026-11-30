// @vitest-environment node
import { afterEach, expect, it, vi } from "vitest";
import {
  type AudioSessionRuntime,
  type AudioTrack,
  type OpenAudioTrackOptions,
  openAudioTrack,
} from "../src/audio/session";
import type { SinkBatch, SinkPost } from "../src/audio/sinkBatch";
import type { SinkEnvelope } from "../src/audio/sinkProtocol";
import type { Block } from "../src/audio/wire";
import type { RenderStreamTransportEvents } from "../src/transport";

vi.mock("../src/audio/session", () => ({ openAudioTrack: vi.fn() }));

afterEach(() => {
  vi.unstubAllGlobals();
  vi.resetAllMocks();
});

async function fixture(diag: boolean) {
  vi.resetModules();
  const page: (SinkPost | SinkBatch)[] = [],
    sink: SinkEnvelope[] = [];
  let options!: OpenAudioTrackOptions, runtime!: AudioSessionRuntime;
  vi.mocked(openAudioTrack).mockImplementationOnce((o, r) => {
    options = o;
    runtime = r!;
    return { finished: new Promise(() => {}) } as AudioTrack;
  });
  vi.stubGlobal("onmessage", null);
  vi.stubGlobal("postMessage", (message: SinkPost | SinkBatch) => {
    page.push(structuredClone(message));
  });
  await import("../src/audio/transport.worker");
  const receive = (data: unknown) =>
    globalThis.onmessage!(new MessageEvent("message", { data }));
  receive({
    kind: "init",
    options: { url: "ws://localhost/audio", credential: "token" },
    port: {
      postMessage: (message: SinkEnvelope) =>
        sink.push(structuredClone(message)),
    },
    anchor: { currentTime: 0, now: 0, running: false, stamp: {} },
    takes: [],
    diag,
  });
  return { page, sink, options, runtime, receive };
}

const block: Block = {
  header: {
    kind: 2,
    flags: 4,
    lane: 9,
    stream: 5,
    block: 0,
    frames: 480,
    made_us: 0n,
    due_us: 0n,
    sent_us: 0n,
  },
  payload: new Uint8Array(),
};
const lane = { id: 9, group: "music", state: "on" } as const;

it("batches worklet lane-block diagnostic rows under ordinary credits", async () => {
  const f = await fixture(true);
  const row = (block: number) => ({ type: "lane-block", block, handledMs: 0 });
  for (let block = 0; block < 3; block++) {
    f.options.onStage!(row(block));
    await Promise.resolve();
  }
  expect(f.page).toHaveLength(2);
  expect(f.page[0]).toMatchObject({
    kind: "batch",
    items: [{ kind: "stage", data: row(0) }],
  });
  f.receive({ kind: "batch-ack" });
  await Promise.resolve();
  expect(f.page).toHaveLength(3);
  expect(f.page[2]).toMatchObject({
    kind: "batch",
    items: [{ kind: "stage", data: row(2) }],
  });
});

it("batches worklet-path page rows with credits and urgent ordering while keeping its sink port", async () => {
  const f = await fixture(true);
  f.runtime.engine.laneBlock(block, lane, 0);
  expect(f.sink).toEqual([
    { epoch: 0, command: { kind: "lane-block", block, lane, due: 0 } },
  ]);
  expect(f.page).toEqual([]);
  const row = (index: number) => ({
    type: "lane-drop",
    block: index,
    handledMs: index,
  });
  f.options.onStage!(row(0));
  f.options.onStage!(row(1));
  expect(f.page).toEqual([]);
  await Promise.resolve();
  expect(f.page).toMatchObject([
    {
      kind: "batch",
      items: [
        { kind: "stage", data: row(0) },
        { kind: "stage", data: row(1) },
      ],
    },
  ]);
  f.options.onStage!(row(2));
  await Promise.resolve();
  expect(f.page).toHaveLength(2);
  f.options.onStage!(row(3));
  await Promise.resolve();
  expect(f.page).toHaveLength(2);
  f.receive({ kind: "batch-ack" });
  await Promise.resolve();
  expect(f.page).toHaveLength(3);
  expect(f.page[2]).toMatchObject({
    kind: "batch",
    items: [{ kind: "stage", data: row(3) }],
  });
  f.options.onStage!(row(4));
  f.options.onState!("open");
  await Promise.resolve();
  expect(f.page).toHaveLength(4);
  expect(f.page[3]).toMatchObject({
    kind: "batch",
    items: [
      { kind: "stage", data: row(4) },
      { kind: "state", data: "open" },
    ],
  });
});

it("keeps diag-off page posts byte-identical and worklet commands on the original port", async () => {
  const f = await fixture(false);
  expect(f.options.onStage).toBeUndefined();
  f.options.onState!("connecting");
  f.options.onState!("open");
  f.runtime.engine.setGroups({ music: 0.5 }, true);
  f.runtime.engine.setSampleActive(1);
  expect(JSON.stringify(f.page)).toBe(
    '[{"kind":"state","data":"connecting"},{"kind":"state","data":"open"}]',
  );
  expect(JSON.stringify(f.sink)).toBe(
    '[{"epoch":0,"command":{"kind":"groups","gains":{"music":0.5},"snapshot":true}},{"epoch":0,"command":{"kind":"sample-active","count":1}}]',
  );
  await Promise.resolve();
  expect(f.page).toHaveLength(2);
  expect(f.sink).toHaveLength(2);
});

it.each([
  undefined,
  false,
  true,
])("negotiates byte credit in the Worker hello only when enabled (%s)", async (credit) => {
  vi.resetModules();
  const actual = await vi.importActual<typeof import("../src/audio/session")>(
    "../src/audio/session",
  );
  let session!: AudioTrack;
  let events!: RenderStreamTransportEvents;
  const sent: string[] = [];
  vi.mocked(openAudioTrack).mockImplementationOnce((options, runtime) => {
    session = actual.openAudioTrack(
      {
        ...options,
        reconnect: false,
        transport: (_endpoint, _protocol, on) => {
          events = on;
          return {
            carrier: "websocket",
            send: (text) => {
              sent.push(text);
            },
            close: () => {},
            fetchResource: async () => new ArrayBuffer(0),
          };
        },
      },
      runtime,
    );
    return session;
  });
  vi.stubGlobal("onmessage", null);
  vi.stubGlobal("postMessage", () => {});
  await import("../src/audio/transport.worker");
  globalThis.onmessage!(
    new MessageEvent("message", {
      data: {
        kind: "init",
        options: { url: "ws://localhost/audio", credential: "token", credit },
        port: { postMessage: () => {} },
        anchor: { currentTime: 0, now: 0, running: false, stamp: {} },
        takes: [],
        diag: false,
      },
    }),
  );
  try {
    await Promise.resolve();
    events.open();
    const hello = JSON.parse(sent[0]);
    expect(hello.protocol).toBe("render-stream-audio/1");
    expect(hello.audio).toEqual({
      codecs: ["pcm16"],
      sample_codecs: ["wav"],
      ...(credit ? { credit_bytes: 65536 } : {}),
    });
  } finally {
    session.close();
    await session.finished;
  }
});
