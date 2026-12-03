import { fileURLToPath } from "node:url";
import { defineConfig } from "vite";

export default defineConfig({
  root: fileURLToPath(new URL(".", import.meta.url)),
  resolve: {
    conditions: ["browser", "development"],
  },
  server: {
    fs: {
      allow: [fileURLToPath(new URL("../../../../../", import.meta.url))],
    },
  },
});
