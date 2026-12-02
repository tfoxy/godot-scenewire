import { describe, expect, it } from "vitest";
import { coreStartOptions, loadingPreviewRequest } from "../src/hello";

describe("loading placeholder core options", () => {
  it("preserves default bytes with explicit white and configures none locally", () => {
    const defaults = coreStartOptions(13);
    const white = coreStartOptions(
      13,
      true,
      false,
      false,
      false,
      true,
      1,
      "white",
    );
    const none = coreStartOptions(
      13,
      true,
      false,
      false,
      false,
      true,
      1,
      "none",
    );
    expect(white).toBe(defaults);
    expect(defaults).toBe(
      '{"digest":"none","sabotage":[],"format":"rgb10a2","texture_encodings":"block,decoded","live_protocol":13,"log":"summary"}',
    );
    expect(JSON.parse(none)).toEqual({
      ...JSON.parse(defaults),
      loading_placeholder: "none",
    });
  });
});

describe("loading previews", () => {
  it("normalizes partial sizes and requires protocol 21", () => {
    expect(loadingPreviewRequest(21, "preview")).toEqual({
      page: 64,
      region: 32,
    });
    expect(loadingPreviewRequest(21, "preview", { region: 0 })).toEqual({
      page: 64,
      region: 0,
    });
    expect(loadingPreviewRequest(21, "preview", { page: 16 })).toEqual({
      page: 16,
      region: 32,
    });
    expect(loadingPreviewRequest(13, "none")).toBeUndefined();
    expect(() => loadingPreviewRequest(20, "preview")).toThrow(/protocol 21/);
    const opts = JSON.parse(
      coreStartOptions(21, true, false, false, false, true, 1, "preview"),
    );
    expect(opts.loading_placeholder).toBe("preview");
    expect(opts.loading_previews).toEqual({ page: 64, region: 32 });
  });
  it("rejects invalid sizes", () => {
    for (const invalid of [
      null,
      [],
      true,
      1,
      { page: 0 },
      { page: null },
      { page: 128 },
      { region: 64 },
      { region: null },
      { page: 16, extra: true },
    ]) {
      expect(() =>
        loadingPreviewRequest(21, "preview", invalid as never),
      ).toThrow(/loadingPreview/);
    }
    for (const page of [16, 32, 64] as const)
      for (const region of [0, 16, 32] as const) {
        expect(loadingPreviewRequest(21, "preview", { page, region })).toEqual({
          page,
          region,
        });
      }
  });
});
