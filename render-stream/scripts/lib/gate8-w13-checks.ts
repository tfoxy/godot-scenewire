// Gate 8 checks recovery after the host sends stale prediction data.

import { join } from "node:path";
import { check, type G8aCheck, skipped } from "./gate8-adopt-checks";
import { viewersOf } from "./gate8-w11t-checks";
import { wireVersionOf } from "./render-stream-2";

function notRun(id: string, criterion: string, why: string): G8aCheck {
  return {
    id,
    criterion,
    passed: true,
    status: "not-run",
    detail: why,
    gating: false,
  };
}

export async function runG8w13(g: string): Promise<G8aCheck[]> {
  const checks: G8aCheck[] = [];
  const coding = join(g, "coding");
  // w13-predict-stale-caught
  {
    const id = "w13-predict-stale-caught";
    const criterion =
      "W13b: host predict-stale: the /24 viewer fails predict-check at the stale seq, resyncs (reason coding), the host logs it, a full follows and the stream reaches its end";
    const dir = join(coding, "sabotage-predict-stale");
    if (skipped(dir) || skipped(join(dir, "host")))
      checks.push(
        notRun(id, criterion, "skipped-by-tier: coding/sabotage-predict-stale"),
      );
    else {
      const problems: string[] = [];
      let detail = "";
      const viewers = await viewersOf(dir);
      const v = viewers?.[0];
      if (viewers?.length !== 1 || !v?.report || !v.decoded || !v.tap)
        problems.push(
          "expected one viewer with a report, decoded stream and tap",
        );
      else if (v.report.version !== 24 || wireVersionOf(v.decoded) !== 24)
        problems.push("expected a render-stream/24 report and stream");
      else {
        const e = v.report.errors[0];
        if (!e?.detail.startsWith("predict-check"))
          problems.push(
            `expected a predict-check error, got ${JSON.stringify(e ?? null)}`,
          );
        else {
          detail = `seq ${e.seq}: ${e.detail.slice(0, 120)}`;
          if (v.report.resyncs[0] !== e.seq)
            problems.push(`no resync for seq ${e.seq}`);
          if (
            !v.log.some(
              (l) =>
                l.event === "resync" &&
                l.seq === e.seq &&
                l.reason === "coding",
            )
          )
            problems.push(
              `the host logged no resync (reason coding) for seq ${e.seq}`,
            );
          if (
            !v.log.some(
              (l) =>
                l.event === "sabotage" &&
                l.kind === "predict-stale" &&
                l.seq === e.seq,
            )
          )
            problems.push(
              "the host logged no predict-stale sabotage line for that seq",
            );
          if (v.report.full_after_resync.length === 0)
            problems.push("no full transaction followed");
          if (!v.report.end || v.report.fatal)
            problems.push(`end ${v.report.end}, fatal ${v.report.fatal}`);
          if (v.report.errors.length !== 1)
            problems.push(
              `${v.report.errors.length} errors (one stale patch expected)`,
            );
        }
      }
      checks.push(check(id, criterion, problems, detail));
    }
  }
  return checks;
}
