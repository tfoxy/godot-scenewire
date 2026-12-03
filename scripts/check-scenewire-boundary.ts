import { execFileSync } from "node:child_process";
import {
  existsSync,
  lstatSync,
  readFileSync,
  readlinkSync,
  realpathSync,
} from "node:fs";
import { dirname, extname, relative, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const deletedDirectories = [
  "apps/playground",
  "fixtures",
  "godot/project",
  ...[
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
  ].map((pkg) => `packages/${pkg}`),
];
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

function deletedPath(path: string): boolean {
  return deletedDirectories.some((directory) => within(path, directory));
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

// Shell commands in configuration files also use bare repository paths.
const innerPaths =
  /(?:\$\{[\w.]+\}\/|\$\w+\/|(?:\.\.?\/)+)[^\s"'\x60<>;|(){}[\],]+/g;
const commandPaths =
  /(?<![\w./-])(?:@godot-scene-web\/|(?:packages|apps|godot|fixtures)\/)[^\s"'\x60<>;|(){}[\],]+/g;

export interface Violation {
  file: string;
  line: number;
  reference: string;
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
    const explicitRoot = /^\/(?:packages|apps|godot|fixtures)(?:\/|$)/.test(
      spec,
    );
    // A slash-delimited fixture component is also used to classify arbitrary paths.
    if (spec === "/fixtures/") return;
    if (explicitRoot) spec = spec.slice(1);
    let forbidden = spec.startsWith("@godot-scene-web/");
    if (!forbidden) {
      const fixtureKey = /^fixtures(?:\/|$)/.test(spec);
      const fromRoot =
        rooted || explicitRoot || /^(?:packages|apps|godot)\//.test(spec);
      const fromFile = dirname(resolve(root, file));
      let base = fromRoot ? root : fromFile;
      const name = rooted ? (variable[1] ?? variable[2]) : "";
      if (/^(?:EXPERIMENT_DIR|experimentDir)$/.test(name))
        base = resolve(root, "render-stream");
      // Script-directory variables ($HERE, $SCRIPT_DIR, ${DIR}, ...) resolve from the
      // referencing file, as `HERE="$(cd "$(dirname "$0")" && pwd)"` does at run time.
      else if (scriptDirVariable.test(name)) base = fromFile;
      // A Rust literal appended to env!("CARGO_MANIFEST_DIR") starts with "/..".
      if (!rooted && file.endsWith(".rs") && spec.startsWith("/.."))
        base = crateRoot(resolve(root, file), root);
      if (!rooted && file.endsWith(".rs") && spec.startsWith("/.."))
        spec = spec.slice(1);
      // Bare render-stream fixture keys are relative to that subtree.
      if (!fromRoot && fixtureKey)
        base = within(file, "render-stream")
          ? resolve(root, "render-stream")
          : existsSync(resolve(fromFile, "fixtures"))
            ? fromFile
            : root;
      if (
        !fromRoot &&
        !fixtureKey &&
        !spec.startsWith(".") &&
        !spec.startsWith("/")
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
        deletedPath(relative(root, target).replaceAll("\\", "/")) ||
        deletedPath(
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
  const hashComments =
    file.endsWith("ignore") || /\.(?:sh|py|toml|gd|godot|yml|yaml)$/.test(file);
  const tokens = new RegExp(
    String.raw`"(?:\\[\s\S]|[^"\\])*"|'(?:\\.|[^'\\\n])*'|\x60(?:\\[\s\S]|[^\x60\\])*\x60|<!--[^]*?-->|/\*[^]*?\*/|//[^\n]*` +
      (hashComments ? String.raw`|\#[^\n]*` : "") +
      (file.endsWith(".godot") ? String.raw`|;[^\n]*` : "") +
      String.raw`|(?<![\w./-])(?:\$\{[\w.]+\}/|\$\w+/|(?:\.\.?/)+|@godot-scene-web/|(?:packages|apps|godot|fixtures)/)[^\s"'\x60<>;|(){}\[\],]+`,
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
    for (const inner of reference.matchAll(innerPaths))
      check(inner[0], token.index + 1 + (inner.index ?? 0));
    if (/\.(?:json|sh|yml|yaml)$/.test(file)) {
      for (const inner of reference.matchAll(commandPaths))
        check(inner[0], token.index + 1 + (inner.index ?? 0));
    }
  }
  // Segment-wise joins: join(root, "packages", "html", ...).
  for (const joined of source.matchAll(
    /["'\x60](packages|apps|godot)["'\x60]\s*,\s*["'\x60]([\w-]+)["'\x60]/g,
  )) {
    const reference = `${joined[1]}/${joined[2]}`;
    if (!deletedPath(reference)) continue;
    const line = source.slice(0, joined.index).split("\n").length;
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
    ],
    { encoding: "utf8", maxBuffer: 16 * 1024 * 1024 },
  ).split("\0");
  const violations: Violation[] = [];
  const rootPath = canonical(root);
  let files = 0;
  for (const file of new Set(paths)) {
    if (!file) continue;
    const path = resolve(root, file);
    let isLink: boolean;
    try {
      isLink = lstatSync(path).isSymbolicLink();
    } catch (error) {
      const code = (error as NodeJS.ErrnoException).code;
      if (code === "ENOENT" || code === "ENOTDIR") continue;
      throw error;
    }
    const linkTarget = isLink
      ? resolve(canonical(dirname(path)), readlinkSync(path))
      : resolve(rootPath, file);
    const reference = [
      file,
      relative(rootPath, linkTarget).replaceAll("\\", "/"),
      relative(rootPath, canonical(linkTarget)).replaceAll("\\", "/"),
    ].find(deletedPath);
    if (reference) {
      violations.push({ file, line: 1, reference });
      continue;
    }
    if (isLink && !existsSync(path)) continue;
    if (
      file === "scripts/check-scenewire-boundary.ts" ||
      file === "scripts/check-scenewire-boundary.test.ts"
    )
      continue;
    if (
      !sourceExtensions.has(extname(file)) &&
      !file.endsWith("CMakeLists.txt") &&
      !file.endsWith("Dockerfile") &&
      file !== ".prettierignore"
    )
      continue;
    files++;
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
