// @vitest-environment node

import { existsSync } from "node:fs";
import { basename, dirname, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import {
  isExportDeclaration,
  isImportDeclaration,
  isStringLiteral,
} from "typescript/ast";
import { API } from "typescript/sync";
import { expect, it } from "vitest";

it("keeps the default client entry's static import graph clear of receiver worker modules", () => {
  const api = new API();
  const paths = [fileURLToPath(new URL("../src/index.ts", import.meta.url))];
  const visited = new Set<string>();
  try {
    for (const path of paths) {
      if (visited.has(path)) continue;
      expect(basename(path)).not.toMatch(
        /^(worker-|receiver-worker\.|offscreen-client\.|world3d\.)/,
      );
      visited.add(path);
      const lease = api.createSourceFileFromFile(path);
      try {
        for (const statement of lease.sourceFile.statements) {
          if (
            !isImportDeclaration(statement) &&
            !isExportDeclaration(statement)
          )
            continue;
          const module = statement.moduleSpecifier;
          if (!module || !isStringLiteral(module)) continue;
          expect(module.text).not.toMatch(
            /^@scenewire\/render-stream-client\/worker/,
          );
          if (!module.text.startsWith(".")) continue;
          const target = resolve(dirname(path), module.text);
          const typescript = target.endsWith(".js")
            ? target.replace(/\.js$/, ".ts")
            : `${target}.ts`;
          const local = [typescript, resolve(target, "index.ts"), target].find(
            (candidate) => candidate.endsWith(".ts") && existsSync(candidate),
          );
          expect(local, `${path} imports ${module.text}`).toBeDefined();
          if (local) paths.push(local);
        }
      } finally {
        lease.dispose();
      }
    }
  } finally {
    api.close();
  }
  expect(visited.size).toBeGreaterThan(1);
});
