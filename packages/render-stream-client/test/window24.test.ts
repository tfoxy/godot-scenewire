// @vitest-environment node
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { describe, expect, it } from "vitest";
import {
  decodeRecording,
  resolveRecording,
  validateRecording,
  wireVersionOf,
} from "../../../render-stream/scripts/lib/render-stream-2";
import { clientHello } from "../src/hello";
import { StreamLoop } from "../src/loop";
import { ENDPOINT, FakeClock, FakeCore, FakeTransport } from "./fakes";

const dir = join(process.cwd(), "render-stream/protocol/golden-24");
const bytes = (file: string) => new Uint8Array(readFileSync(join(dir, file)));

describe("render-stream/24 credit range", () => {
  it.each([
    ["window1.rs24", 1],
    ["rate-window2.rs24", 2],
    ["window4.rs24", 4],
    ["window8.rs24", 8],
  ] as const)("accepts %s with credit window %i", (file, window) => {
    const data = bytes(file);
    expect(wireVersionOf(data)).toBe(24);
    expect(validateRecording(data, 24)).toEqual([]);
    expect(decodeRecording(data, 24).records[0].meta).toMatchObject({
      publication: { credit_window: window },
    });
    expect(resolveRecording(data, 24).transactions.length).toBeGreaterThan(0);
  });
  it.each([
    "publication-window0",
    "publication-window9",
    "publication-file-window",
  ])("refuses %s", (name) => {
    expect(validateRecording(bytes(`invalid/${name}.rs24`), 24)[0]).toMatch(
      /^publication-entry:/,
    );
  });
  it("sends a canonical window-8 hello with tweens", () => {
    const golden = JSON.parse(
      readFileSync(join(dir, "control/valid/hello-window8.json"), "utf8"),
    );
    const hello = clientHello({
      protocol: 24,
      creditWindow: 8,
      creditStage: "applied",
      clientTweens: true,
      token: null,
      backing: [640, 480],
      css: [640, 480],
      dprMilli: 1000,
      gpuFormats: "s3tc,bptc,rgtc,etc2,astc",
      textureTranscoderReady: true,
    });
    // The native fixture makes no coding offer. The browser places its offer before the grants.
    const { live_coding, ...withoutCoding } = hello;
    expect(live_coding).toBe("zstd-base,zstd");
    expect(Object.keys(withoutCoding)).toEqual(Object.keys(golden));
    expect(withoutCoding).toEqual({
      ...golden,
      receiver: "gsw-render-stream-client",
      receiver_kind: "gsw-canvas",
      texture_encodings: "block,uastc,decoded",
    });
  });
  it("sends the default window with tweens", () => {
    let transport: FakeTransport | undefined;
    const loop = new StreamLoop({
      core: new FakeCore(),
      clock: new FakeClock(),
      endpoint: { ...ENDPOINT, protocol: 24 },
      clientTweens: true,
      onStatus: () => {},
      canvas: () => ({
        backing: [640, 360],
        css: [640, 360],
        dprMilli: 1000,
        gpuFormats: "none",
      }),
      transport: (_endpoint, sub, on) =>
        (transport = new FakeTransport(sub, on)),
    });
    loop.connect();
    transport!.on.open();
    expect(transport!.sent[0]).toMatchObject({
      protocol: "render-stream/24",
      credit_window: 8,
      client_tweens: true,
    });
    loop.dispose();
  });
});
