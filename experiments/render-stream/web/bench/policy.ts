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
