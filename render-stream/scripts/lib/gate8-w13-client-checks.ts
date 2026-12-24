// Compare the live client's final draw after a coding resync to an honest run.
import { existsSync } from "node:fs";
import { join } from "node:path";
import {
  check,
  type G8aCheck,
  jsonl,
  readJson,
  readText,
} from "./gate8-adopt-checks";
import { shotDiff } from "./gate8-mesh-evidence";

interface ClientReport {
  ended?: boolean;
  first_frame?: boolean;
  subprotocol?: string;
  applied_seq?: number;
  submitted_seq?: number;
  resyncs?: { seq: number; reason: string }[];
  provenance?: { ok?: boolean };
  statuses?: { kind: string; reason?: string; detail?: string }[];
  residency?: {
    first: UploadSample & { arena: number; shared: number };
    rebuilds: (UploadSample & { uploadsBefore: number })[];
  };
}

export async function runG8w11cClient13(root: string): Promise<G8aCheck[]> {
  const legOf = async (
    name: string,
    fault?: "predict-stale" | "zr-overrun",
  ) => {
    const dir = join(root, name);
    const client = join(dir, "client");
    const report = await readJson<ClientReport>(
      join(client, "client-check.json"),
    );
    const host = await readJson<{
      connections?: {
        transactions?: number;
      }[];
    }>(join(dir, "host", "evidence", "live-summary.json"));
    const events = fault
      ? jsonl<{ event?: string; kind?: string; seq?: number }>(
          await readText(join(dir, "host", "tap", "live-1.jsonl")),
        ).filter((entry) => entry.event === "sabotage" && entry.kind === fault)
      : [];
    return {
      report,
      stale: events.length === 1 ? (events[0].seq ?? null) : null,
      last: host?.connections?.[0]?.transactions,
      shot: join(client, "final.png"),
      exit: (await readText(join(client, "exit-code.txt")))?.trim(),
      skipped: existsSync(join(dir, "host", "skipped-by-tier.txt")),
    };
  };

  const honest = await legOf("client13-honest");
  const checks: G8aCheck[] = [];
  for (const [id, leg, expected] of [
    ["client13-predict-resync", "client13-predict-stale", "complete"],
    ["client13-zr-rejected", "client13-zr-overrun", "zr-length"],
    [
      "client13-no-predict-reset-caught",
      "client13-sabotage-no-predict-reset",
      "stale-history",
    ],
  ] as const) {
    const criterion = {
      complete:
        "A client on render-stream/24 requests a coding resync for the bad patch, applies the final transaction and draws the honest leg's picture.",
      "zr-length":
        "The browser client rejects an overlong zero run at the corrupt transaction.",
      "stale-history":
        "Keeping stale prediction history after a coding resync prevents the client from completing the stream.",
    }[expected];
    const current = await legOf(
      leg,
      expected === "zr-length" ? "zr-overrun" : "predict-stale",
    );
    if (current.skipped) {
      checks.push({
        id,
        criterion,
        passed: true,
        status: "not-run",
        detail: `skipped-by-tier: ${leg}`,
        gating: false,
      });
      continue;
    }
    const problems: string[] = [];
    const report = current.report;
    if (
      honest.exit !== "0" ||
      !honest.report?.ended ||
      honest.last === undefined ||
      honest.report.submitted_seq !== honest.last ||
      !honest.report.resyncs ||
      honest.report.resyncs.length !== 0
    )
      problems.push("the honest client did not complete without resyncing");
    if (expected === "zr-length") {
      const rejected = report?.statuses?.some(
        ({ kind, reason, detail }) =>
          kind === "failed" &&
          reason === "zr-length" &&
          detail?.startsWith(`transaction seq ${current.stale}:`),
      );
      if (
        current.stale === null ||
        !rejected ||
        report?.ended ||
        report?.resyncs?.length !== 0 ||
        // The corrupt transaction can arrive before the draw of the one it follows.
        report?.applied_seq !== current.stale - 1 ||
        report.submitted_seq === undefined ||
        report.submitted_seq >= current.stale
      )
        problems.push(
          `${leg}: client did not reject the corrupt transaction (corrupt seq ${current.stale}, applied ${report?.applied_seq}, submitted ${report?.submitted_seq}, ended ${report?.ended}, resyncs ${report?.resyncs?.length}, failures ${JSON.stringify(report?.statuses?.filter(({ kind }) => kind === "failed"))})`,
        );
    }
    if (
      !report?.provenance?.ok ||
      !report.first_frame ||
      report.subprotocol !== "render-stream.24"
    )
      problems.push(`${leg}: browser, subprotocol or first draw missing`);
    if (
      expected !== "zr-length" &&
      (current.stale === null ||
        !report?.resyncs?.some(
          ({ seq, reason }) => seq === current.stale && reason === "coding",
        ))
    )
      problems.push(
        `${leg}: no coding resync for the host's bad patch ${current.stale}`,
      );
    let px: number | null = null;
    if (expected === "complete") {
      if (
        current.exit !== "0" ||
        !report?.ended ||
        current.last === undefined ||
        report.submitted_seq !== current.last ||
        report.statuses?.some(({ kind }) => kind === "failed")
      )
        problems.push(`${leg}: client did not end successfully`);
      px = await shotDiff(current.shot, honest.shot);
      if (px !== 0)
        problems.push(`${leg}: final shot diff ${px ?? "missing"} px`);
    } else if (expected === "stale-history") {
      if (
        !report ||
        report.ended ||
        report.submitted_seq !== (current.stale ?? 0) - 1 ||
        (report.resyncs?.length ?? 0) < 2
      )
        problems.push(`${leg}: client did not stall at stale history`);
    }
    checks.push(
      check(
        id,
        criterion,
        problems,
        `bad patch ${current.stale}, ${report?.resyncs?.length} resyncs, submitted seq ${report?.submitted_seq}${px === null ? "" : `, ${px} px differ`}`,
      ),
    );
  }
  return checks;
}

interface UploadSample {
  seq: number;
  uploads: number;
  heapBefore: number;
  heapAfter: number;
}

const HEAP_SLACK = 32 * 1024 * 1024;

export async function runG8w11cClientResidency(
  root: string,
): Promise<G8aCheck[]> {
  const checks: G8aCheck[] = [];
  for (const [leg, sabotage] of [
    ["client-drop-base", false],
    ["client-wrong-prefix", false],
    ["client-sabotage-uploads", true],
  ] as const) {
    const dir = join(root, leg);
    const client = join(dir, "client");
    const report = await readJson<ClientReport>(
      join(client, "client-check.json"),
    );
    const exit = (await readText(join(client, "exit-code.txt")))?.trim();
    const host = await readJson<{ connections?: { transactions?: number }[] }>(
      join(dir, "host", "evidence", "live-summary.json"),
    );
    const resync = report?.resyncs?.find(({ reason }) => reason === "coding");
    const rebuild = report?.residency?.rebuilds.find(
      ({ seq }) => resync && seq >= resync.seq,
    );
    const first = report?.residency?.first;
    const common: string[] = [];
    if (
      exit !== "0" ||
      !report?.provenance?.ok ||
      !report.ended ||
      !report.first_frame ||
      report.subprotocol !== "render-stream.24" ||
      host?.connections?.[0]?.transactions === undefined ||
      report.submitted_seq !== host.connections[0].transactions
    )
      common.push(`${leg}: client did not finish the render-stream/24 run`);
    if (!resync || !rebuild || rebuild.uploadsBefore <= 0)
      common.push(
        `${leg}: missing coding rebuild or texture uploads before it`,
      );
    if (!first || first.uploads <= 0)
      common.push(`${leg}: first draw had no texture uploads`);

    const verdict = (
      suffix: string,
      criterion: string,
      met: boolean,
      detail: string,
    ) => {
      const id = `${leg}-${suffix}`;
      if (existsSync(join(dir, "host", "skipped-by-tier.txt"))) {
        return {
          id,
          criterion,
          passed: true,
          status: "not-run",
          gating: false,
          detail: `skipped-by-tier: ${leg}`,
        } satisfies G8aCheck;
      }
      return check(id, criterion, met ? common : [...common, detail], detail);
    };
    const uploadDetail = rebuild
      ? `seq ${rebuild.seq}: ${rebuild.uploads}/${rebuild.uploadsBefore} B uploaded`
      : "no rebuild sample";
    const arenaDetail = first
      ? `seq ${first.seq}: ${first.arena} B arena, ${first.shared} B shared, ${first.uploads} B uploaded`
      : "no first draw sample";
    checks.push(
      verdict(
        sabotage ? "reupload-caught" : "resync-uploads",
        sabotage
          ? "Dropping texture residency reuploads more than half of the texture bytes."
          : "The rebuilt applier uploads at most half of the previously uploaded texture bytes.",
        !!rebuild && rebuild.uploads * 2 > rebuild.uploadsBefore === sabotage,
        uploadDetail,
      ),
      verdict(
        sabotage ? "arena-caught" : "first-apply-arena",
        sabotage
          ? "Copying uploads into the draw list uses the arena for more than half of the texture bytes."
          : "At most half the texture bytes in the first draw come from the draw list's arena.",
        !!first && first.arena * 2 > first.uploads === sabotage,
        arenaDetail,
      ),
    );
    if (sabotage) continue;
    for (const [suffix, sample] of [
      ["resync-heap", rebuild],
      ["first-apply-heap", first],
    ] as const) {
      checks.push(
        verdict(
          suffix,
          "WASM heap growth stays within 32 MiB through the draw.",
          !!sample &&
            sample.heapBefore > 0 &&
            sample.heapAfter >= sample.heapBefore &&
            sample.heapAfter - sample.heapBefore <= HEAP_SLACK,
          sample
            ? `seq ${sample.seq}: WASM heap ${sample.heapBefore} to ${sample.heapAfter} B`
            : "no heap sample",
        ),
      );
    }
  }
  return checks;
}
