import type { Transcoded } from "./client";

export type KtxStage =
  | { kind: "staged"; texture: Transcoded }
  | { kind: "invalid" | "failed"; error: string }
  | { kind: "discarded" };

/** Verify the KTX2 before sending it to the worker. A verification refusal is a payload error.
 * A worker or output error allows the caller to refuse the variant and select a replacement. */
export async function stageKtx(
  verify: () => string | null,
  transcode: () => Promise<Transcoded>,
  stage: (texture: Transcoded) => string | null,
  current: () => boolean = () => true,
): Promise<KtxStage> {
  const invalid = verify();
  if (invalid !== null) return { kind: "invalid", error: invalid };
  let texture: Transcoded;
  try {
    texture = await transcode();
  } catch (error) {
    return current()
      ? {
          kind: "failed",
          error: error instanceof Error ? error.message : String(error),
        }
      : { kind: "discarded" };
  }
  if (!current()) return { kind: "discarded" };
  const error = stage(texture);
  return error === null
    ? { kind: "staged", texture }
    : { kind: "failed", error };
}
