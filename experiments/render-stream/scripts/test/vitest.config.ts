import { defineConfig } from "vitest/config";

export default defineConfig({
  test: {
    environment: "node",
    include: [
      "experiments/render-stream/scripts/lib/frame-budget*.test.ts",
      "experiments/render-stream/scripts/lib/scratch-dir.test.ts",
      "experiments/render-stream/scripts/lib/self-test-temp.test.ts",
      "experiments/render-stream/scripts/lib/gate7x-bench.test.ts",
      "experiments/render-stream/web/bench/bench-rs.test.ts",
      "experiments/render-stream/scripts/test/rig-legs-gate7.test.ts",
      "experiments/render-stream/scripts/test/smoke-map.test.ts",
    ],
  },
  resolve: { conditions: ["development"] },
});
