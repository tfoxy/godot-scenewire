import { describe, expect, it } from "vitest";
import { coreStartOptions } from "../src/hello";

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
