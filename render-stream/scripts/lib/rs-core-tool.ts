import { fileURLToPath } from "node:url";

export const RS_CORE_CHECK = fileURLToPath(
  new URL("../../rs-core/target/release/rs-core-check", import.meta.url),
);
