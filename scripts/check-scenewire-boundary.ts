import { execFileSync } from "node:child_process";
import { existsSync, readFileSync, realpathSync } from "node:fs";
import { dirname, extname, relative, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const scenewire = [
  "experiments/render-stream",
  "packages/render-stream-client",
  "packages/input",
  "packages/direct-peer",
  "packages/browser-harness",
  "packages/canvas/rust-draw-list",
  "packages/canvas/rust-prototype",
];
const scenePackages = new Set([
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
]);
const sourceExtensions = new Set([
  ".ts",
  ".tsx",
  ".js",
  ".jsx",
  ".mjs",
  ".cjs",
  ".json",
  ".toml",
  ".rs",
  ".gd",
  ".godot",
  ".tscn",
  ".tres",
  ".sh",
  ".py",
  ".html",
  ".css",
  ".cpp",
  ".cc",
  ".c",
  ".h",
  ".hpp",
  ".cmake",
  ".yml",
  ".yaml",
  ".gdshader",
  ".gdshaderinc",
  ".wgsl",
  ".glsl",
  ".inc",
  ".in",
  ".cfg",
  ".gdextension",
  ".ps1",
  ".bat",
  ".cmd",
]);

function within(path: string, directory: string): boolean {
  return path === directory || path.startsWith(`${directory}/`);
}

function sceneWeb(path: string): boolean {
  if (
    ["apps/playground", "fixtures", "godot/project"].some((p) =>
      within(path, p),
    )
  )
    return true;
  const [, pkg] = /^packages\/([^/]+)/.exec(path) ?? [];
  return (
    scenePackages.has(pkg) &&
    !(
      pkg === "canvas" &&
      ["rust-draw-list", "rust-prototype"].some((crate) =>
        within(path, `packages/canvas/${crate}`),
      )
    )
  );
}

// Resolve existing ancestors too: a symlink must not hide a dependency, even if its
// final file does not exist yet. No target needs to be built for this check.
function canonical(path: string): string {
  if (existsSync(path)) return realpathSync(path);
  const parent = dirname(path);
  return parent === path
    ? path
    : resolve(canonical(parent), relative(parent, path));
}

const scriptDirVariable =
  /^(?:HERE|here|DIR|dir|SCRIPT_DIR|script_dir|SCRIPTDIR|scriptDir|SCRIPT_PATH|SELF_DIR|self_dir|THIS_DIR|this_dir|BASEDIR|basedir)$/;

function crateRoot(path: string, root: string): string {
  let directory = dirname(path);
  while (directory.startsWith(root)) {
    if (existsSync(resolve(directory, "Cargo.toml"))) return directory;
    const parent = dirname(directory);
    if (parent === directory) break;
    directory = parent;
  }
  return dirname(path);
}

// Relative or variable-rooted path words inside a longer string (a shell command line,
// a template). Bare repository paths there are prose ("see packages/html/...").
const innerPaths =
  /(?:\$\{[\w.]+\}\/|\$\w+\/|(?:\.\.?\/)+)[^\s"'\x60<>;|(){}[\],]+/g;

export interface Violation {
  file: string;
  line: number;
  reference: string;
}

// These literals describe changed paths or expected command arguments; none loads
// the referenced code. Keep dependency imports checked even in these tooling files.
function metadata(file: string, reference: string): boolean {
  if (reference.startsWith(".") || reference.startsWith("@")) return false;
  return (
    file === "experiments/render-stream/scripts/smoke-map.json" ||
    (file === "experiments/render-stream/scripts/lib/smoke-plan.py" &&
      new Set([
        "packages/html/src/index.ts",
        "packages/canvas/src/executor-webgl.ts",
        "packages/canvas/msdf-generator/src/index.ts",
        "packages/test-harness/src/canvas-pixel/canvas-items-entry.ts",
        "packages/test-harness/src/image-diff.ts",
        "packages/test-harness/src/image-diff-types.ts",
        "packages/test-harness/package.json",
        "packages/test-harness/test/canvasItemsRustPixel.test.ts",
        "packages/effects/src/index.ts",
        "packages/hb-gpu/src/index.ts",
      ]).has(reference)) ||
    (file ===
      "experiments/render-stream/scripts/test/self-test-validate-tier.sh" &&
      reference === "packages/test-harness/test/canvasItemsRustPixel.test.ts")
  );
}

export function checkReferences(
  file: string,
  source: string,
  root: string,
): Violation[] {
  const violations: Violation[] = [];
  const seen = new Set<string>();
  const check = (reference: string, offset: number) => {
    // Literal and interpolated repository roots are common in shell/JS runners.
    const variable = /^(?:\$\{([\w.]+)\}|\$(\w+))\//.exec(reference);
    const rooted = variable !== null;
    let spec = reference.replace(/\\\//g, "/").replace(/\\\\/g, "/");
    if (rooted) spec = spec.replace(/^(?:\$\{[\w.]+\}|\$\w+)\//, "");
    spec = spec.replace(/[?#].*$/, "");
    if (spec.startsWith("file://")) {
      if (spec.includes("${")) return; // computed URL, not a static target
      try {
        spec = fileURLToPath(spec);
      } catch {
        return;
      }
    }
    if (/^\/(?:packages|apps|godot|fixtures)\//.test(spec))
      spec = spec.slice(1);
    if (metadata(file, spec)) return;
    const scoped = /^@godot-scene-web\/([^/]+)/.exec(spec);
    let forbidden = scoped !== null && scenePackages.has(scoped[1]);
    if (!scoped) {
      const fromRoot = rooted || /^(?:packages|apps|godot)\//.test(spec);
      const fromFile = dirname(resolve(root, file));
      let base = fromRoot ? root : fromFile;
      const name = rooted ? (variable[1] ?? variable[2]) : "";
      if (/^(?:EXPERIMENT_DIR|experimentDir)$/.test(name))
        base = resolve(root, "experiments/render-stream");
      // Script-directory variables ($HERE, $SCRIPT_DIR, ${DIR}, ...) resolve from the
      // referencing file, as `HERE="$(cd "$(dirname "$0")" && pwd)"` does at run time.
      else if (scriptDirVariable.test(name)) base = fromFile;
      // A Rust literal appended to env!("CARGO_MANIFEST_DIR") starts with "/..".
      if (!rooted && file.endsWith(".rs") && spec.startsWith("/.."))
        base = crateRoot(resolve(root, file), root);
      if (!rooted && file.endsWith(".rs") && spec.startsWith("/.."))
        spec = spec.slice(1);
      // Bare fixture keys are relative to the experiment (or the Rust module),
      // whereas repository fixtures resolve from a literal repository root.
      if (
        !rooted &&
        spec.startsWith("fixtures/") &&
        !existsSync(resolve(fromFile, spec))
      )
        base =
          spec !== "fixtures/" && existsSync(resolve(root, spec))
            ? root
            : resolve(root, "experiments/render-stream");
      if (
        !fromRoot &&
        !(rooted && scriptDirVariable.test(name)) &&
        !spec.startsWith(".") &&
        !spec.startsWith("/") &&
        !spec.startsWith("fixtures/")
      )
        return;
      let target = resolve(base, spec);
      if (!existsSync(target)) {
        const module = [".ts", ".tsx", ".js", ".mjs", ".cjs", ".json"]
          .map((extension) => target + extension)
          .find((candidate) => existsSync(candidate));
        if (module) target = module;
      }
      forbidden =
        sceneWeb(relative(root, target).replaceAll("\\", "/")) ||
        sceneWeb(
          relative(canonical(root), canonical(target)).replaceAll("\\", "/"),
        );
    }
    if (!forbidden) return;
    const line = source.slice(0, offset).split("\n").length;
    const key = `${line}:${reference}`;
    if (!seen.has(key)) violations.push({ file, line, reference });
    seen.add(key);
  };

  // Tokenize strings before comments so URLs and comment markers inside paths
  // survive. Scan unquoted shell paths too. Prose, licenses and Markdown are not
  // dependency inputs. This is a static check, not an evaluator of computed code.
  const hashComments = /\.(?:sh|py|toml|gd|godot|yml|yaml)$/.test(file);
  const tokens = new RegExp(
    String.raw`"(?:\\[\s\S]|[^"\\])*"|'(?:\\.|[^'\\\n])*'|\x60(?:\\[\s\S]|[^\x60\\])*\x60|<!--[^]*?-->|/\*[^]*?\*/|//[^\n]*` +
      (hashComments ? String.raw`|\#[^\n]*` : "") +
      (file.endsWith(".godot") ? String.raw`|;[^\n]*` : "") +
      String.raw`|(?:\$\{[\w.]+\}/|\$\w+/|(?:\.\.?/)+|@godot-scene-web/|(?:packages|apps|godot|fixtures)/)[^\s"'\x60<>;|(){}\[\],]+`,
    "g",
  );
  for (const token of source.matchAll(tokens)) {
    const value = token[0];
    if (
      value.startsWith("//") ||
      value.startsWith("/*") ||
      value.startsWith("<!--") ||
      (hashComments && value.startsWith("#")) ||
      (file.endsWith(".godot") && value.startsWith(";"))
    )
      continue;
    const quoted = /^["'`]/.test(value);
    const reference = quoted ? value.slice(1, -1) : value;
    if (!/\s/.test(reference)) {
      check(reference, token.index);
      continue;
    }
    // A longer string can still load code: a shell command line in a JS string or a
    // template. Check its relative path words; prose rarely holds those.
    for (const inner of reference.matchAll(innerPaths))
      check(inner[0], token.index + 1 + (inner.index ?? 0));
  }
  // Segment-wise joins: join(root, "packages", "html", ...).
  for (const joined of source.matchAll(
    /["'\x60]packages["'\x60]\s*,\s*["'\x60]([\w-]+)["'\x60](?:\s*,\s*["'\x60]([\w-]+)["'\x60])?/g,
  )) {
    if (!scenePackages.has(joined[1])) continue;
    if (
      joined[1] === "canvas" &&
      /^rust-(?:draw-list|prototype)$/.test(joined[2] ?? "")
    )
      continue;
    const line = source.slice(0, joined.index).split("\n").length;
    const reference = `packages/${joined[1]}`;
    const key = `${line}:${reference}`;
    if (!seen.has(key)) violations.push({ file, line, reference });
    seen.add(key);
  }
  return violations;
}

export function checkBoundary(root: string): {
  files: number;
  violations: Violation[];
} {
  const paths = execFileSync(
    "git",
    [
      "-C",
      root,
      "ls-files",
      "-z",
      "--cached",
      "--others",
      "--exclude-standard",
      "--",
      ...scenewire,
    ],
    { encoding: "utf8", maxBuffer: 16 * 1024 * 1024 },
  ).split("\0");
  const violations: Violation[] = [];
  let files = 0;
  for (const file of new Set(paths)) {
    if (
      !file ||
      (!sourceExtensions.has(extname(file)) && !file.endsWith("CMakeLists.txt"))
    )
      continue;
    const path = resolve(root, file);
    if (!existsSync(path)) continue; // staged deletions
    files++;
    const target = relative(canonical(root), canonical(path)).replaceAll(
      "\\",
      "/",
    );
    if (sceneWeb(target)) violations.push({ file, line: 1, reference: target });
    violations.push(...checkReferences(file, readFileSync(path, "utf8"), root));
  }
  return { files, violations };
}

function main(): void {
  const args = process.argv.slice(2);
  if (args.length && (args[0] !== "--root" || args.length !== 2))
    throw new Error("Usage: check-scenewire-boundary.ts [--root DIRECTORY]");
  const root = resolve(
    args[1] ?? fileURLToPath(new URL("..", import.meta.url)),
  );
  const result = checkBoundary(root);
  for (const violation of result.violations)
    console.error(
      `${violation.file}:${violation.line}: forbidden scene-web dependency ${violation.reference}`,
    );
  console.log(
    `Scenewire boundary: ${result.files} files checked, ${result.violations.length} violations`,
  );
  if (result.violations.length) process.exitCode = 1;
}

if (
  process.argv[1] &&
  realpathSync(process.argv[1]) === fileURLToPath(import.meta.url)
)
  main();
