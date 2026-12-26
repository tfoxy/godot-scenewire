import { defineConfig } from "vitest/config";

export default defineConfig({
  test: {
    environment: "node",
    include: [
      "render-stream/scripts/lib/frame-budget*.test.ts",
      "render-stream/scripts/lib/scratch-dir.test.ts",
      "render-stream/scripts/lib/self-test-temp.test.ts",
      "render-stream/scripts/lib/gate7x-bench.test.ts",
      "render-stream/web/bench/bench-rs.test.ts",
      "render-stream/scripts/test/rig-legs-gate7.test.ts",
      "render-stream/scripts/test/smoke-map.test.ts",
      "render-stream/scripts/test/canvas-mips-checks.test.ts",
      "render-stream/scripts/test/early-globals.test.ts",
    ],
  },
  resolve: { conditions: ["development"] },
});
