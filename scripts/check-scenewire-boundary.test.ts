// @vitest-environment node
import { execFileSync, spawnSync } from "node:child_process";
import {
  copyFileSync,
  mkdirSync,
  mkdtempSync,
  rmSync,
  symlinkSync,
  writeFileSync,
} from "node:fs";
import { dirname, join, resolve } from "node:path";
import { pathToFileURL } from "node:url";
import { afterAll, describe, expect, it } from "vitest";
import { checkBoundary, checkReferences } from "./check-scenewire-boundary";

const root = process.cwd();
mkdirSync(join(root, ".local"), { recursive: true });
const scratch = mkdtempSync(join(root, ".local/boundary-self-test-"));
afterAll(() => rmSync(scratch, { recursive: true, force: true }));
const clientFile = "packages/render-stream-client/src/probe.ts";

function check(source: string, file = clientFile) {
  return checkReferences(file, source, root);
}

function put(repo: string, file: string, source: string) {
  const path = join(repo, file);
  mkdirSync(dirname(path), { recursive: true });
  writeFileSync(path, source);
}

describe("Scenewire dependency boundary", () => {
  it.each([
    "tscn-parser",
    "scene-graph",
    "core",
    "layout",
    "html",
    "vue",
    "canvas",
    "canvas-effects",
    "hb-gpu",
    "effects",
    "project",
    "perf-harness",
    "test-harness",
  ])("rejects the scene-web package %s and its subpaths", (name) => {
    expect(
      check(`import value from "@godot-scene-web/${name}/private";`),
    ).toHaveLength(1);
  });

  it.each([
    'import value from "../../effects/src/easing/numeric";',
    'import "/packages/html/src/index.ts";',
    'export { value } from "../../html/src/index";',
    'const value = require("../../test-harness/src/image-diff");',
    'const value = await import("../../perf-harness/src/device");',
    'type Value = import("../../core/src/index").Value;',
    'const url = new URL("../../canvas/src/index.ts", import.meta.url);',
    'const path = "packages/layout/src/index.ts";',
    // biome-ignore lint/suspicious/noTemplateCurlyInString: input for the static scanner
    "const path = `${ROOT}/packages/effects/src/index.ts`;",
    'cp "$REPO_ROOT/packages/html/vendor/font.woff2" "$OUT"',
    'cp $REPO_ROOT/packages/html/vendor/font.woff2 "$OUT"',
    'cp ../../apps/playground/pads.html "$OUT"',
    'cp ../../godot/project/scripts/inspect_scene.gd "$OUT"',
    'cp ../../fixtures/control.tscn "$OUT"',
  ])("rejects static dependency reference: %s", (source) => {
    const violations = check(
      source,
      source.startsWith("cp ") ? "render-stream/scripts/probe.sh" : clientFile,
    );
    expect(violations).toHaveLength(1);
  });

  it("checks static file URLs and leaves computed entry-point URLs unevaluated", () => {
    const url = pathToFileURL(
      resolve(root, "packages/effects/src/index.ts"),
    ).href;
    expect(check(`const module = "${url}";`)).toHaveLength(1);
    // biome-ignore lint/suspicious/noTemplateCurlyInString: computed scanner input
    expect(check("const entry = `file://${process.argv[1]}`;")).toEqual([]);
  });

  it("rejects Cargo inline and table path dependencies", () => {
    expect(
      check(
        '[dependencies]\nscene = { path = "../../layout" }',
        "packages/canvas-rs/rust-prototype/Cargo.toml",
      ),
    ).toHaveLength(1);
    expect(
      check(
        '[dependencies.scene]\npath = "../../core"',
        "packages/canvas-rs/rust-draw-list/Cargo.toml",
      ),
    ).toHaveLength(1);
  });

  it("reports the source file, line and original reference", () => {
    expect(
      check(
        '// provenance\nconst value = require("@godot-scene-web/effects");',
      ),
    ).toEqual([
      { file: clientFile, line: 2, reference: "@godot-scene-web/effects" },
    ]);
  });

  it("ignores comments and diagnostic prose while checking paths after comments", () => {
    expect(
      check(`// copied from packages/effects/src/index.ts
/* require("@godot-scene-web/effects") */
console.log("This diagnostic mentions packages/html/src/index.ts");
const url = "http://example.test";
// trailing comment
import "@godot-scene-web/core";`),
    ).toHaveLength(1);
    expect(
      check(
        '# cp "$ROOT/packages/html/file"\ntrue',
        "render-stream/scripts/probe.sh",
      ),
    ).toEqual([]);
    expect(
      check(
        "; packages/html/file\n[application]",
        "render-stream/fixtures/probe/project.godot",
      ),
    ).toEqual([]);
  });

  it("resolves script-directory variables from the referencing file", () => {
    const script = "render-stream/web/client-tweens/run.sh";
    expect(
      check('cp "$HERE/../../../packages/html/vendor/x.woff2" .', script),
    ).toHaveLength(1);
    expect(
      // biome-ignore lint/suspicious/noTemplateCurlyInString: input for the static scanner
      check('cp "${SCRIPT_DIR}/../../../godot/project/scripts/a.gd" .', script),
    ).toHaveLength(1);
    expect(check('cp "$HERE/../../fixtures/gate4-text/x" .', script)).toEqual(
      [],
    );
  });

  it("checks path-shaped words inside longer strings and segment-wise joins", () => {
    expect(
      check('execSync("node ../../../packages/html/scripts/x.mjs --flag");'),
    ).toHaveLength(1);
    expect(
      check(
        // biome-ignore lint/suspicious/noTemplateCurlyInString: input for the static scanner
        "const cmd = `bash ${here}/../../test-harness/run.sh now`;",
        "packages/browser-harness/src/x.ts",
      ),
    ).toHaveLength(1);
    expect(check('join(root, "packages", "html", "src");')).toHaveLength(1);
    expect(
      check('join(root, "packages", "canvas-rs", "rust-prototype");'),
    ).toEqual([]);
    expect(check('throw new Error("see the input docs for details");')).toEqual(
      [],
    );
  });

  it("resolves CARGO_MANIFEST_DIR-relative Rust literals from the crate root", () => {
    const rs = "packages/canvas-rs/rust-prototype/src/lib.rs";
    expect(
      check(
        'concat!(env!("CARGO_MANIFEST_DIR"), "/../../canvas/src/executor-webgl.ts")',
        rs,
      ),
    ).toHaveLength(1);
    expect(
      check(
        'concat!(env!("CARGO_MANIFEST_DIR"), "/../rust-draw-list/Cargo.toml")',
        rs,
      ),
    ).toEqual([]);
  });

  it("allows Scenewire modules, both whole Rust crates and local fixture keys", () => {
    expect(
      check(`import "@scenewire/input/gamepad";
import "../../direct-peer/src/index";
const wasm = "../../canvas-rs/rust-prototype/src/lib.rs";`),
    ).toEqual([]);
    expect(
      check(
        'draw = { path = "../rust-draw-list" }',
        "packages/canvas-rs/rust-prototype/Cargo.toml",
      ),
    ).toEqual([]);
    expect(
      check(
        'cp "$EXPERIMENT_DIR/fixtures/gate4" "$OUT"',
        "render-stream/scripts/probe.sh",
      ),
    ).toEqual([]);
    expect(
      check(
        'const key = "fixtures/gate4/expected.json";',
        "render-stream/scripts/probe.ts",
      ),
    ).toEqual([]);
  });

  it("scans untracked source and rejects files in deleted directories", () => {
    const repo = join(scratch, "scan");
    mkdirSync(repo);
    execFileSync("git", ["init", "--quiet", repo]);
    put(repo, ".gitignore", "**/generated/\n");
    put(repo, clientFile, 'import "@godot-scene-web/effects";');
    put(
      repo,
      "packages/render-stream-client/generated/output.ts",
      'import "@godot-scene-web/html";',
    );
    put(repo, "render-stream/README.md", 'import "@godot-scene-web/html";');
    put(repo, "packages/html/src/index.ts", 'import "@scenewire/input";');
    const result = checkBoundary(repo);
    expect(result.files).toBe(1);
    expect(result.violations.map(({ file }) => file)).toEqual([
      "packages/html/src/index.ts",
      clientFile,
    ]);
  });

  it("allows ignored scene-stack leftovers but rejects a force-added leftover", () => {
    const repo = join(scratch, "leftovers");
    mkdirSync(repo);
    execFileSync("git", ["init", "--quiet", repo]);
    copyFileSync(join(root, ".gitignore"), join(repo, ".gitignore"));
    for (const font of [
      "roboto/Roboto-bench.ttf",
      "roboto/Roboto[wdth,wght].ttf",
      "roboto/Roboto-Italic[wdth,wght].ttf",
      "noto-sans-sc/NotoSansSC-bench.ttf",
      "noto-sans-sc/NotoSansSC[wght].ttf",
      "roboto-msdf/Roboto-bench-msdf.ttf",
    ]) {
      put(repo, `fixtures/assets/fonts/${font}`, "");
    }
    const link = join(repo, "apps/playground/public/recovered");
    mkdirSync(dirname(link), { recursive: true });
    symlinkSync("../../../fixtures", link);
    expect(checkBoundary(repo).violations).toEqual([]);

    const font = "fixtures/assets/fonts/roboto/x.ttf";
    put(repo, font, "");
    execFileSync("git", ["-C", repo, "add", "-f", font]);
    expect(checkBoundary(repo).violations).toEqual([
      { file: font, line: 1, reference: font },
    ]);
  });

  it("checks tracked root tooling for all scene-web imports and deleted paths", () => {
    const repo = join(scratch, "tooling");
    mkdirSync(repo);
    execFileSync("git", ["init", "--quiet", repo]);
    put(repo, "tooling.json", '{"run":"pnpm vitest run packages/html/test"}');
    put(repo, "scripts/probe.ts", 'import "@godot-scene-web/new-package";');
    put(repo, "scripts/probe.sh", "cp fixtures/control.tscn /tmp/out");
    execFileSync("git", ["-C", repo, "add", "."]);
    expect(checkBoundary(repo).violations).toEqual([
      {
        file: "scripts/probe.sh",
        line: 1,
        reference: "fixtures/control.tscn",
      },
      {
        file: "scripts/probe.ts",
        line: 1,
        reference: "@godot-scene-web/new-package",
      },
      {
        file: "tooling.json",
        line: 1,
        reference: "packages/html/test",
      },
    ]);
  });

  it("rejects symlinks to the scene-web side", () => {
    const repo = join(scratch, "symlink");
    mkdirSync(repo);
    execFileSync("git", ["init", "--quiet", repo]);
    put(repo, "packages/effects/src/index.ts", "export const value = 1;");
    put(repo, clientFile, 'import "./alias";');
    symlinkSync(
      "../../effects/src/index.ts",
      join(repo, "packages/render-stream-client/src/alias.ts"),
    );
    expect(checkBoundary(repo).violations).toHaveLength(3);
  });

  it("rejects a tracked symlink to a deleted target", () => {
    const repo = join(scratch, "dangling-symlink");
    mkdirSync(repo);
    execFileSync("git", ["init", "--quiet", repo]);
    const link = "packages/input/scene-layout.ts";
    put(repo, "packages/input/a.ts", 'import "./scene-layout";');
    symlinkSync("../layout/src/index.ts", join(repo, link));
    execFileSync("git", ["-C", repo, "add", "."]);
    expect(checkBoundary(repo).violations).toEqual([
      { file: link, line: 1, reference: "packages/layout/src/index.ts" },
    ]);
  });

  it("exits nonzero on a deliberate violation and succeeds after it is removed", () => {
    const repo = join(scratch, "cli");
    mkdirSync(repo);
    execFileSync("git", ["init", "--quiet", repo]);
    put(repo, clientFile, 'import "@godot-scene-web/layout";');
    const run = () =>
      spawnSync(
        process.execPath,
        [
          "--conditions=development",
          "--import",
          "tsx",
          resolve(root, "scripts/check-scenewire-boundary.ts"),
          "--root",
          repo,
        ],
        { cwd: root, encoding: "utf8" },
      );
    const failed = run();
    expect(failed.status).toBe(1);
    expect(failed.stderr).toContain(
      `${clientFile}:1: forbidden scene-web dependency @godot-scene-web/layout`,
    );
    put(repo, clientFile, 'import "@scenewire/input";');
    const passed = run();
    expect(passed.status).toBe(0);
    expect(passed.stdout).toContain("1 files checked, 0 violations");
  });
});
