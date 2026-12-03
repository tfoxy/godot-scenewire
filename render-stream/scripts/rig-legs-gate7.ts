#!/usr/bin/env -S node --conditions=development --import tsx
import { gate7Legs } from "./lib/rig-legs-gate7";

try {
  const legs = gate7Legs(process.argv.slice(2));
  process.stdout.write(
    `${legs.map((leg) => JSON.stringify(leg)).join("\n")}\n`,
  );
} catch (error) {
  console.error(
    `rig-legs-gate7: ${error instanceof Error ? error.message : String(error)}`,
  );
  process.exitCode = 1;
}
