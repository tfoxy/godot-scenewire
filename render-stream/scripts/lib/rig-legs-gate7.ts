import { readFileSync } from "node:fs";
import type { LegArgs } from "./rig-gate7-leg";

export interface Gate7Leg {
  id: string;
  block: string;
  arm: string;
  args: LegArgs;
}

const safeId = /^[A-Za-z0-9][A-Za-z0-9._-]*$/;
function positive(value: number, flag: string) {
  if (!Number.isSafeInteger(value) || value < 1)
    throw new Error(`${flag} must be a positive integer`);
  return value;
}
function object(value: unknown): value is Record<string, unknown> {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}
function validateArgs(args: LegArgs) {
  if (
    typeof args.input !== "string" ||
    !args.input.trim() ||
    typeof args.rs_build !== "string" ||
    !args.rs_build.trim()
  )
    throw new Error("Leg args require input and rs_build");
  positive(args.from, "from");
  positive(args.to, "to");
  if (args.to < args.from) throw new Error("window must have from <= to");
  positive(args.repeats ?? 1, "repeats");
  if (
    args.trace_seconds !== undefined &&
    (!Number.isFinite(args.trace_seconds) || args.trace_seconds < 0)
  )
    throw new Error("trace_seconds must be nonnegative");
  if (
    args.trace_compression !== undefined &&
    args.trace_compression !== "gzip" &&
    args.trace_compression !== "none"
  )
    throw new Error("trace_compression must be gzip or none");
  for (const key of ["arm", "windows", "arms_json"] as const)
    if (
      args[key] !== undefined &&
      (typeof args[key] !== "string" || !args[key].trim())
    )
      throw new Error(`${key} must be a non-empty string`);
  if (args.extra_query !== undefined && typeof args.extra_query !== "string")
    throw new Error("extra_query must be a string");
  if (
    args.gate7_env !== undefined &&
    args.gate7_env !== "desktop" &&
    args.gate7_env !== "device"
  )
    throw new Error("gate7_env must be device or desktop");
  if (args.shot_seqs !== undefined) {
    if (typeof args.shot_seqs !== "string" && !Array.isArray(args.shot_seqs))
      throw new Error("shot_seqs must be a string or number array");
    const seqs = Array.isArray(args.shot_seqs)
      ? args.shot_seqs
      : String(args.shot_seqs).split(",").map(Number);
    if (!seqs.length) throw new Error("shot_seqs must not be empty");
    for (const seq of seqs) positive(seq, "shot_seqs");
  }
  if (
    args.rs_sabotage !== undefined &&
    typeof args.rs_sabotage !== "string" &&
    !(
      Array.isArray(args.rs_sabotage) &&
      args.rs_sabotage.every((s) => typeof s === "string")
    )
  )
    throw new Error("rs_sabotage must be a string or string array");
  if (args.windows !== undefined && !/^\d+-\d+$/.test(args.windows))
    throw new Error("windows must be one ordered integer window");
  if (args.windows !== undefined) {
    const [from, to] = args.windows.split("-").map(Number);
    positive(from, "window from");
    positive(to, "window to");
    if (to < from) throw new Error("window must have from <= to");
  }
}

function withArmCycles(args: LegArgs): LegArgs {
  validateArgs(args);
  if (args.arms_json === undefined) return args;
  let arms: unknown;
  try {
    arms = JSON.parse(readFileSync(args.arms_json, "utf8"));
  } catch (error) {
    throw new Error(
      `arms_json ${args.arms_json} must contain a readable non-empty JSON array: ${error instanceof Error ? error.message : String(error)}`,
    );
  }
  if (!Array.isArray(arms) || arms.length === 0)
    throw new Error(
      `arms_json ${args.arms_json} must contain a non-empty JSON array`,
    );
  return {
    ...args,
    repeats: positive((args.repeats ?? 1) * arms.length, "expanded repeats"),
  };
}

/** Produce rig run JSONL rows without starting a lane or reading recordings/builds. */
export function gate7Legs(argv: string[]): Gate7Leg[] {
  let input: string | undefined;
  let rsBuild: string | undefined;
  let window: string | undefined;
  let repeats = 1;
  let legsPerArm = 2;
  let blockSize = 4;
  let prefix = "gate7";
  let ff = false;
  let armsJson: string | undefined;
  let traceSeconds: number | undefined;
  let traceCompression: LegArgs["trace_compression"];
  let shotSeqs: number[] | undefined;
  const loadArms: { name: string; args: Record<string, unknown> }[] = [];
  for (let i = 0; i < argv.length; i++) {
    const flag = argv[i];
    const value = () => {
      const next = argv[++i];
      if (next === undefined || next.startsWith("--"))
        throw new Error(`${flag} needs a value`);
      return next;
    };
    switch (flag) {
      case "--input":
        input = value();
        break;
      case "--rs-build":
        rsBuild = value();
        break;
      case "--window":
        window = value();
        break;
      case "--repeats":
        repeats = positive(Number(value()), flag);
        break;
      case "--legs-per-arm":
        legsPerArm = positive(Number(value()), flag);
        break;
      case "--block-size":
        blockSize = positive(Number(value()), flag);
        break;
      case "--id-prefix":
        prefix = value();
        break;
      case "--ff":
        ff = true;
        break;
      case "--arms-json":
        armsJson = value();
        break;
      case "--trace-compression": {
        const compression = value();
        if (compression !== "gzip" && compression !== "none")
          throw new Error("--trace-compression takes gzip or none");
        traceCompression = compression;
        break;
      }
      case "--trace-seconds":
        traceSeconds = Number(value());
        break;
      case "--shot-seqs":
        shotSeqs = value().split(",").map(Number);
        break;
      case "--load-arm": {
        const spec = value();
        const eq = spec.indexOf("=");
        const name = spec.slice(0, eq);
        if (
          eq < 1 ||
          !name.trim() ||
          name === "base" ||
          loadArms.some((a) => a.name === name)
        )
          throw new Error(
            "--load-arm needs a unique name=<JSON args>; base is reserved",
          );
        const args: unknown = JSON.parse(spec.slice(eq + 1));
        if (!object(args))
          throw new Error("--load-arm args must be a JSON object");
        loadArms.push({ name, args });
        break;
      }
      default:
        throw new Error(`unknown option ${flag}`);
    }
  }
  if (!input || !rsBuild || !window || !/^\d+-\d+$/.test(window))
    throw new Error("--input, --rs-build and --window <from-to> are required");
  if (!safeId.test(prefix)) throw new Error("invalid --id-prefix");
  const [from, to] = window.split("-").map(Number);
  const base: LegArgs = {
    input,
    rs_build: rsBuild,
    from,
    to,
    windows: window,
    repeats,
    ...(ff ? { extra_query: "ff=1" } : {}),
    ...(armsJson === undefined ? {} : { arms_json: armsJson }),
    ...(traceSeconds === undefined ? {} : { trace_seconds: traceSeconds }),
    ...(traceCompression === undefined
      ? {}
      : { trace_compression: traceCompression }),
    ...(shotSeqs === undefined ? {} : { shot_seqs: shotSeqs }),
  };
  const baseArgs = withArmCycles(base);
  const legs: Gate7Leg[] = [];
  const append = (arm: string, args: LegArgs) => {
    const index = legs.length;
    legs.push({
      id: `${prefix}-${index + 1}`,
      block: `${prefix}-block-${Math.floor(index / blockSize) + 1}`,
      arm,
      args: structuredClone(args),
    });
  };
  if (!loadArms.length) {
    for (let i = 0; i < legsPerArm; i++) append("base", baseArgs);
  }
  for (const candidate of loadArms) {
    const args = withArmCycles({ ...base, ...candidate.args } as LegArgs);
    if (base.extra_query && args.extra_query !== undefined) {
      const query = new URLSearchParams(base.extra_query);
      for (const [key, value] of new URLSearchParams(args.extra_query))
        query.set(key, value);
      args.extra_query = query.toString();
    }
    // Each four-leg cycle is B A A B; an odd count ends with one B A pair.
    for (let i = 0; i < legsPerArm * 2; i++) {
      const isBase = i % 4 === 1 || i % 4 === 2;
      append(isBase ? "base" : candidate.name, isBase ? baseArgs : args);
    }
  }
  return legs;
}
