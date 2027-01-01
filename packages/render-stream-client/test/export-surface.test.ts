import { describe, expect, expectTypeOf, it } from "vitest";
import { parseBarrelExports } from "../../../scripts/parse-barrel-exports";
import manifest from "../package.json";
import * as extensionsEntry from "../src/extensions-entry";
import extensionsEntrySource from "../src/extensions-entry.ts?raw";
import * as client from "../src/index";
import indexSource from "../src/index.ts?raw";
import trackSource from "../src/track.ts?raw";
import * as tracks from "../src/tracks";
import tracksSource from "../src/tracks.ts?raw";
import * as worker from "../src/worker-client";
import workerSource from "../src/worker-client.ts?raw";
import * as workerEntry from "../src/worker-entry";
import workerEntrySource from "../src/worker-entry.ts?raw";

// Consumers alias this package's source and may mirror these names in ambient declarations, so
// both runtime and erased type exports are pinned.
const VALUE_EXPORTS = `
createRenderStreamClient RenderStreamEndpointError validateEndpoint clientHello CoreLoadError
RECONNECT_BACKOFF_MS RESOURCE_LOG_MAX RS_CLOSE_PRESENTATION RS_CLOSE_PRESENTATION_REASON webSocketTransport
FRAME_CAP_QUIET_MS IDLE_ANIMATION_COLOR_STEP_MAX IDLE_ANIMATION_MAX_PX IDLE_COLOR_STEP_MAX IDLE_MOTION_MAX_PX
webTransportAvailable isAndroidPage invertAffine mulAffine createRecorder
computeSpreadItem containerHAlignFactor createSpreadExtension fieldDx rootSpreadContext spreadDelta
pointerTargetIdentity pointerTargetResolver MovementReceiver ResourceMemory
ITEM_ROW_STRIDE queryEpoch queryItemRows queryVisibleMany
`
  .trim()
  .split(/\s+/);

const TYPE_EXPORTS = `
RenderStreamClient RenderStreamClientOptions RenderStreamBackingInfo RenderStreamCoverStats RenderStreamDamageLimits RenderStreamResidency RenderStreamExtension RenderStreamEndpoint
RenderStreamProtocol ClientHelloFacts CoreBuild RenderStreamCore RenderStreamFailureReason
RenderStreamStats RenderStreamStatus RenderStreamTransport RenderStreamTransportEvents
RenderStreamTransportFactory RenderStreamCarrier ApplyOn CreditStage Affine2D ExtensionFrame ExtensionSession ItemMeta
ItemMetaBatch ItemMetaField ItemMetaGrant ItemQuery OverrideTable OverrideValues Point Rect RGBA
GamePoint LowLatencyContextRequest SpreadBudget SpreadContext SpreadDeps SpreadOptions SpreadOut SpreadShape
Recording RecordKind RecorderOptions RenderStreamRecorder
PointerTargetResolverOptions RenderStreamPointerTarget RenderStreamPointerTargetResolver
ColdPayload ResourceDiagnostic ResourceDiagnostics ResourceUnavailableReason
HintEntry HintLead HintState ResourceHintRecord ResourceHintVariant
RenderStreamFrameCap RenderStreamFrameCapBounds RenderStreamPacing StaticCacheStats TextureTranscoderOptions
InputPresentedCallback RenderStreamTapEcho MovementBounds MovementEvidence MovementHit MovementPicture MovementPose MovementRoot MovementRow
`
  .trim()
  .split(/\s+/);

describe("@scenewire/render-stream-client export surface", () => {
  it("exports exactly the checked-in value and type lists", () => {
    expect(Object.keys(client).sort()).toEqual([...VALUE_EXPORTS].sort());
    const parsed = parseBarrelExports(indexSource);
    expect(parsed.values.sort()).toEqual([...VALUE_EXPORTS].sort());
    expect(parsed.types.sort()).toEqual([...TYPE_EXPORTS].sort());
  });
});

describe("backing scale public types", () => {
  it("types the option and getter while keeping methods optional for test doubles", () => {
    const options: Pick<client.RenderStreamClientOptions, "backingScale"> = {
      backingScale: 0.5,
    };
    const fake: Pick<
      client.RenderStreamClient,
      "setBackingScale" | "getBackingScale"
    > = {};
    const info: client.RenderStreamBackingInfo = {
      scale: 0.5,
      backingWidth: 150,
      backingHeight: 75,
      presentationWidth: 300,
      presentationHeight: 150,
    };
    expect(options.backingScale).toBe(info.scale);
    expect(fake.setBackingScale).toBeUndefined();
    expect(fake.getBackingScale).toBeUndefined();
  });
});

describe("cover tiles public types", () => {
  it("keeps the setter optional for existing consumers", () => {
    const options: Pick<client.RenderStreamClientOptions, "coverTiles"> = {
      coverTiles: false,
    };
    const fake: Pick<client.RenderStreamClient, "setCoverTiles"> = {};
    expect(options.coverTiles).toBe(false);
    expect(fake.setCoverTiles).toBeUndefined();
  });
});

describe("RenderStreamStats", () => {
  it("exposes the canvas request and actual context setting", () => {
    expectTypeOf<
      client.RenderStreamClientOptions["lowLatencyCanvas"]
    >().toEqualTypeOf<boolean | undefined>();
    expectTypeOf<client.RenderStreamStats["lowLatencyCanvas"]>().toEqualTypeOf<
      boolean | undefined
    >();
    expectTypeOf<
      client.RenderStreamStats["lowLatencyGateSkips"]
    >().toEqualTypeOf<number | undefined>();
  });

  it("exposes optional damage reason counts and per-frame damage samples", () => {
    expectTypeOf<
      client.RenderStreamStats["damageReasonCounts"]
    >().toEqualTypeOf<Readonly<Record<number, number>> | undefined>();
    type Frame = NonNullable<client.RenderStreamStats["damageFrames"]>[number];
    expectTypeOf<Frame>().toEqualTypeOf<{
      t: number;
      mode: number;
      reason: number;
      permille: number;
      regions: number;
      drawCalls: number;
      screenCopies: number;
      surfacePasses: number;
      trigger: readonly [kind: number, id: number, detail: number];
    }>();
  });

  it("exposes the optional low-latency gate setting and setter", () => {
    expectTypeOf<
      client.RenderStreamClientOptions["lowLatencyGate"]
    >().toEqualTypeOf<boolean | undefined>();
    expectTypeOf<
      client.RenderStreamClient["setLowLatencyGate"]
    >().toEqualTypeOf<((on: boolean) => void) | undefined>();
  });

  it("exposes the optional damage limits override and setter", () => {
    expectTypeOf<
      client.RenderStreamClientOptions["damageLimits"]
    >().toEqualTypeOf<client.RenderStreamDamageLimits | null | undefined>();
    expectTypeOf<client.RenderStreamDamageLimits>().toEqualTypeOf<{
      regionsMax?: number;
      areaMax?: number;
      callsMax?: number | null;
    }>();
    expectTypeOf<client.RenderStreamClient["setDamageLimits"]>().toEqualTypeOf<
      ((limits: client.RenderStreamDamageLimits | null) => void) | undefined
    >();
  });

  it("exposes optional local input notification and gate bypass stats", () => {
    expectTypeOf<client.RenderStreamClient["noteLocalInput"]>().toEqualTypeOf<
      (() => void) | undefined
    >();
    expectTypeOf<
      client.RenderStreamStats["lowLatencyGateInputBypasses"]
    >().toEqualTypeOf<number | undefined>();
  });

  it("pins saver pacing and its optional stats on the existing public types", () => {
    const pacing: client.RenderStreamPacing = "saver";
    const stats: Pick<
      client.RenderStreamStats,
      | "saverDivisor"
      | "saverDisplayHz"
      | "saverMissedSlotShare"
      | "saverStaleSlotShare"
      | "saverCapacityHz"
    > = {
      saverDivisor: 2,
      saverDisplayHz: 60,
      saverMissedSlotShare: 0,
      saverStaleSlotShare: 0.1,
      saverCapacityHz: 40,
    };
    expect(pacing).toBe("saver");
    expect(stats.saverDivisor).toBe(2);
  });
  it("exposes optional hint prefetch options and counters on the existing public types", () => {
    const options: Pick<
      client.RenderStreamClientOptions,
      "prefetchMaxInFlight" | "prefetchBudgetBytes"
    > = {
      prefetchMaxInFlight: 2,
      prefetchBudgetBytes: 64 << 20,
    };
    const counters: Pick<
      client.RenderStreamStats,
      | "hintsPrefetched"
      | "hintPrefetchBytes"
      | "hintPrefetchFailed"
      | "getRetries"
    > = {
      hintsPrefetched: 1,
      hintPrefetchBytes: 4,
      hintPrefetchFailed: 0,
      getRetries: 0,
    };
    expect(options.prefetchMaxInFlight).toBe(2);
    expect(counters.hintsPrefetched).toBe(1);
  });

  it("names the connection's carrier (CAR8)", () => {
    const carrier: client.RenderStreamStats["carrier"] = null;
    const named: client.RenderStreamStats["carrier"][] = [
      "websocket",
      "webtransport",
      carrier,
    ];
    expect(named).toHaveLength(3);
  });

  it("lets a consumer build a stats literal without carrier (CAR10: the field is optional)", () => {
    const literal: client.RenderStreamStats = {
      applied: 0,
      appliesPerSec: 0,
      creditRttMsP50: null,
      heapBytes: 0,
    };
    expect(literal.carrier).toBeUndefined();
  });
});

// The `./tracks` subpath. Names are pinned like the main entry's, and
// the two entries stay apart: the pure client's source graph never reaches the track client, and
// the track client reaches nothing but the endpoint validator and the transport seam.
const TRACKS_VALUE_EXPORTS = `
openTrack RenderStreamTrackError TRACK_PROTOCOL TRACK_SUBPROTOCOL trackDisposition
`
  .trim()
  .split(/\s+/);

describe("@scenewire/render-stream-client worker export surfaces", () => {
  it("publishes the opt-in facade and worker entry as separate subpaths", () => {
    expect(Object.keys(worker)).toEqual(["createRenderStreamWorkerClient"]);
    expect(Object.keys(workerEntry)).toEqual(["startRenderStreamWorker"]);
    expect(parseBarrelExports(workerSource).types.sort()).toEqual([
      "PublishFrame",
      "RenderStreamFallbackReason",
      "RenderStreamWorkerSetup",
      "SplitExtension",
    ]);
    expect(parseBarrelExports(workerEntrySource).types.sort()).toEqual([
      "PublishFrame",
      "RenderStreamWorkerSetup",
      "SplitExtension",
    ]);
    expectTypeOf<worker.WorkerRenderStreamClient>().toExtend<client.RenderStreamClient>();
    expectTypeOf<
      worker.RenderStreamWorkerClientOptions<null>["init"]
    >().toEqualTypeOf<null>();
    expect(manifest.exports["./worker"]).toEqual({
      development: "./src/worker-client.ts",
      types: "./dist/worker-client.d.ts",
      import: "./dist/worker-client.js",
    });
    expect(manifest.exports["./worker-entry"]).toEqual({
      development: "./src/worker-entry.ts",
      types: "./dist/worker-entry.d.ts",
      import: "./dist/worker-entry.js",
    });
  });
});

const TRACKS_TYPE_EXPORTS = `
OpenTrackOptions TrackClock TrackCloseInfo TrackCredentialContext TrackCredentialProvider TrackDisposition
TrackEndpoint TrackErrorCode TrackReady TrackSink TrackState TrackStats
`
  .trim()
  .split(/\s+/);

describe("@scenewire/render-stream-client/tracks export surface", () => {
  it("exports exactly the checked-in value and type lists", () => {
    expect(Object.keys(tracks).sort()).toEqual(
      [...TRACKS_VALUE_EXPORTS].sort(),
    );
    const parsed = parseBarrelExports(tracksSource);
    expect(parsed.values.sort()).toEqual([...TRACKS_VALUE_EXPORTS].sort());
    expect(parsed.types.sort()).toEqual([...TRACKS_TYPE_EXPORTS].sort());
  });

  it("is a subpath the main entry does not import, and imports no view code", () => {
    expect(indexSource).not.toMatch(/from\s+"\.\/tracks?"/);
    const imports = [...trackSource.matchAll(/from\s+"(\.[^"]+)"/g)].map(
      (m) => m[1],
    );
    expect(imports.sort()).toEqual(["./endpoint", "./transport"]);
  });
});

describe("@scenewire/render-stream-client/extensions export surface", () => {
  it("re-exports the main entry's extension helpers and nothing that reaches the client", () => {
    const values = parseBarrelExports(extensionsEntrySource).values.sort();
    expect(Object.keys(extensionsEntry).sort()).toEqual(values);
    expect(values).toEqual([
      "ITEM_ROW_STRIDE",
      "invertAffine",
      "mulAffine",
      "queryEpoch",
      "queryItemRows",
      "queryVisibleMany",
    ]);
    for (const name of values) expect(VALUE_EXPORTS).toContain(name);
    for (const name of parseBarrelExports(extensionsEntrySource).types)
      expect(TYPE_EXPORTS).toContain(name);
    // Worker bundles take this subpath to stay free of DOM and client code.
    const specifiers = [
      ...extensionsEntrySource.matchAll(/from\s+"([^"]+)"/g),
    ].map((m) => m[1]);
    expect(specifiers).toEqual(["./extensions"]);
    expect(manifest.exports["./extensions"]).toEqual({
      development: "./src/extensions-entry.ts",
      types: "./dist/extensions-entry.d.ts",
      import: "./dist/extensions-entry.js",
    });
  });
});
