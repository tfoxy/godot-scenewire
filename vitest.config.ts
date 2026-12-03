import { defineConfig } from "vitest/config";

export default defineConfig({
  test: {
    environment: "jsdom",
    include: [
      "packages/**/test/**/*.test.ts",
      "scripts/check-scenewire-boundary.test.ts",
      "render-stream/web/canvas-pixel/test/**/*.test.ts",
    ],
  },
  resolve: {
    conditions: ["development"],
    alias: {
      "@scenewire/direct-peer": new URL(
        "./packages/direct-peer/src/index.ts",
        import.meta.url,
      ).pathname,
      // Subpaths (`/keyboard`, `/gamepad`, `/pointer`) go ABOVE this entry when they land: prefix match.
      "@scenewire/input/gamepad": new URL(
        "./packages/input/src/gamepad.ts",
        import.meta.url,
      ).pathname,
      "@scenewire/input/keyboard": new URL(
        "./packages/input/src/keyboard.ts",
        import.meta.url,
      ).pathname,
      "@scenewire/input/pointer": new URL(
        "./packages/input/src/pointer.ts",
        import.meta.url,
      ).pathname,
      "@scenewire/input": new URL(
        "./packages/input/src/index.ts",
        import.meta.url,
      ).pathname,
    },
  },
});
