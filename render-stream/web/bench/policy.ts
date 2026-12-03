/** Query shorthand is only syntax; gsw-rs validates policy fields and owns their defaults. */
export function renderPolicyJson(value: string | null): string | null {
  if (value === null) return null;
  if (value === "live" || value === "pinned")
    return JSON.stringify({ shader_time: value });
  if (/^quantised:\d+$/.test(value)) {
    const hz = Number(value.slice("quantised:".length));
    if (hz <= 65535) return JSON.stringify({ shader_time: { quantised: hz } });
  }
  try {
    const parsed: unknown = JSON.parse(value);
    if (parsed && typeof parsed === "object" && !Array.isArray(parsed))
      return value;
  } catch {}
  throw new Error(`invalid policy: ${value}`);
}

export interface ReplayWindow {
  from: number;
  to: number | null;
}

/** Multi-window bounds must already be sorted; adjacent inclusive windows are valid. */
export function readReplayWindows(
  params: URLSearchParams,
): ReplayWindow[] | null {
  if (!params.has("windows")) return null;
  if (params.has("from") || params.has("to"))
    throw new Error("windows cannot be combined with from/to");
  let previous = 0;
  return (params.get("windows") ?? "").split(",").map((part) => {
    const match = /^(\d+)-(\d+)$/.exec(part);
    const from = Number(match?.[1]);
    const to = Number(match?.[2]);
    if (
      !Number.isSafeInteger(from) ||
      !Number.isSafeInteger(to) ||
      from <= previous ||
      to < from
    )
      throw new Error(
        "windows need sorted disjoint positive integer from-to bounds",
      );
    previous = to;
    return { from, to };
  });
}

export interface ReplayArm {
  name: string;
  /** Normalized policy JSON; null uses the page's policy, or the renderer defaults. */
  policy: string | null;
  /** null inherits the page selector; an empty string explicitly disables it. */
  ablate: string | null;
}

export function readReplayArms(value: string | null): ReplayArm[] | null {
  if (value === null) return null;
  let parsed: unknown;
  try {
    parsed = JSON.parse(value);
  } catch {
    throw new Error("arms need a JSON array");
  }
  if (!Array.isArray(parsed) || parsed.length === 0)
    throw new Error("arms need a nonempty JSON array");
  return parsed.map((entry: unknown) => {
    if (!entry || typeof entry !== "object" || Array.isArray(entry))
      throw new Error("each arm needs an object");
    const row = entry as Record<string, unknown>;
    if (typeof row.name !== "string" || row.name.trim() === "")
      throw new Error("each arm needs a nonempty name");
    if ("ablate" in row && typeof row.ablate !== "string")
      throw new Error("arm ablate needs a selector string");
    if (
      Object.keys(row).some(
        (k) => k !== "name" && k !== "policy" && k !== "ablate",
      )
    )
      throw new Error(
        "unknown arm field (only name, policy and ablate are supported)",
      );
    let policy: string | null = null;
    if ("policy" in row) {
      if (typeof row.policy === "string") policy = renderPolicyJson(row.policy);
      else if (
        row.policy &&
        typeof row.policy === "object" &&
        !Array.isArray(row.policy)
      )
        policy = renderPolicyJson(JSON.stringify(row.policy));
      else throw new Error("arm policy needs an object or shorthand string");
    }
    return {
      name: row.name,
      policy,
      ablate: (row.ablate as string | undefined) ?? null,
    };
  });
}
