import type { BasisTranscoder } from "../../../render-stream/web/basis-transcoder/client";

export interface TextureTranscoderOptions {
  /** URL of basis_transcoder.wasm. Relative URLs resolve from the page. */
  wasmUrl: string;
  /** Module worker URL. Defaults to basis-worker.js beside the wasm. */
  workerUrl?: string;
}

export function textureTranscoderUrls(
  options: TextureTranscoderOptions,
  base: string,
): Required<TextureTranscoderOptions> | undefined {
  try {
    const wasmUrl = new URL(options.wasmUrl, base).href;
    const workerUrl =
      options.workerUrl === undefined
        ? new URL("basis-worker.js", wasmUrl).href
        : new URL(options.workerUrl, base).href;
    return { wasmUrl, workerUrl };
  } catch {
    return undefined;
  }
}

/** An unavailable transcoder leaves the client with its default texture offer. */
export async function startTextureTranscoder(
  options: TextureTranscoderOptions,
  base: string,
  signal: AbortSignal,
  timeoutMs: number,
): Promise<BasisTranscoder | null> {
  const urls = textureTranscoderUrls(options, base);
  if (urls === undefined || signal.aborted) return null;
  const { wasmUrl, workerUrl } = urls;
  return new Promise((resolve) => {
    let transcoder: BasisTranscoder | null = null;
    let pending = true;
    function finish(result: BasisTranscoder | null): void {
      if (!pending) return;
      pending = false;
      clearTimeout(timer);
      signal.removeEventListener("abort", fail);
      if (result === null) transcoder?.terminate();
      resolve(result);
    }
    const fail = () => finish(null);
    const timer = setTimeout(fail, timeoutMs);
    signal.addEventListener("abort", fail, { once: true });

    async function start(): Promise<void> {
      const { BasisTranscoder } = await import(
        "../../../render-stream/web/basis-transcoder/client"
      );
      if (!pending) return;
      transcoder = new BasisTranscoder(workerUrl, wasmUrl);
      await transcoder.ready;
      finish(transcoder);
    }
    void start().catch(fail);
  });
}
