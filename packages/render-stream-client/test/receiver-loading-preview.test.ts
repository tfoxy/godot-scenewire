import { describe, expect, it } from "vitest";
import { readConfig } from "../../../experiments/render-stream/web/gsw-receiver/config";

function config(extra: Record<string, string> = {}) {
  const env = {
    RS_RECEIVER_OUT: "/out/applied.json",
    RS_RECEIVER_RECORDING: "/preview.grs",
    RS_RECEIVER_EVIDENCE_URL: "/evidence",
    ...extra,
  };
  return readConfig(`?env=${btoa(JSON.stringify({ env }))}`);
}

describe("receiver preview replay options", () => {
  it("keeps default options absent and accepts preview sizes", () => {
    expect(config()).not.toHaveProperty("loadingPlaceholder");
    expect(config()).not.toHaveProperty("loadingPreview");
    expect(
      config({ RS_RECEIVER_LOADING_PLACEHOLDER: "none" }).loadingPlaceholder,
    ).toBe("none");
    expect(
      config({ RS_RECEIVER_LOADING_PLACEHOLDER: "preview" }).loadingPreview,
    ).toEqual({ page: 64, region: 32 });
    expect(
      config({
        RS_RECEIVER_LOADING_PLACEHOLDER: "preview",
        RS_RECEIVER_LOADING_PREVIEW_PAGE: "16",
        RS_RECEIVER_LOADING_PREVIEW_REGION: "0",
      }).loadingPreview,
    ).toEqual({ page: 16, region: 0 });
  });
  it("rejects invalid modes and sizes", () => {
    expect(() =>
      config({ RS_RECEIVER_LOADING_PLACEHOLDER: "invalid" }),
    ).toThrow(/LOADING_PLACEHOLDER/);
    expect(() =>
      config({
        RS_RECEIVER_LOADING_PLACEHOLDER: "preview",
        RS_RECEIVER_LOADING_PREVIEW_PAGE: "128",
      }),
    ).toThrow(/loadingPreview/);
  });
});
