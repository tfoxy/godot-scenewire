import { isAbsolute, relative, resolve, sep } from "node:path";
import { fileURLToPath } from "node:url";

const clientSource = fileURLToPath(
  new URL("../../../packages/render-stream-client/src/", import.meta.url),
);
const basisSupport = fileURLToPath(
  new URL("../../web/basis-transcoder/", import.meta.url),
);

// esbuild reports inputs relative to its working directory. Each check owns its own page directory.
export function unexpectedClientPageInputs(
  inputs: string[],
  pageDir: string,
): string[] {
  const allowedDirs = [pageDir, clientSource, basisSupport];
  return inputs.filter((input) => {
    const absoluteInput = resolve(input);
    return !allowedDirs.some((dir) => {
      const path = relative(dir, absoluteInput);
      return path !== ".." && !path.startsWith(`..${sep}`) && !isAbsolute(path);
    });
  });
}
