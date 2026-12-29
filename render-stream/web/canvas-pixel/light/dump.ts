import { writeFileSync } from "node:fs";
import {
  DIFFUSE,
  LIGHT_CASES,
  LIGHT_SIZE,
  lightPixels,
  MAP_SIZE,
  mapPixels,
  NORMAL,
  SPECULAR,
  SPECULAR_COLOR,
} from "./cases";

writeFileSync(
  process.argv[2],
  JSON.stringify({
    cases: LIGHT_CASES,
    diffuse: DIFFUSE,
    normal: NORMAL,
    specular: SPECULAR,
    specularColor: SPECULAR_COLOR,
    mapSize: MAP_SIZE,
    pattern: mapPixels(),
    translucent: mapPixels(true),
    size: LIGHT_SIZE,
    pixels: lightPixels(),
    replacement: lightPixels(true),
    whitePixels: lightPixels(false, true),
  }),
);
