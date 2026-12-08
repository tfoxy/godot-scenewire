import { defineConfig } from "tsdown";

export default defineConfig({
  entry: [
    "src/index.ts",
    "src/tracks.ts",
    "src/webtransport.ts",
    "src/worker-client.ts",
    "src/worker-entry.ts",
    "src/extensions-entry.ts",
  ],
  format: ["esm"],
  dts: true,
  sourcemap: true,
  clean: true,
  fixedExtension: false,
  outDir: "dist",
});
