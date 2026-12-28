import { execFileSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const launcher = fileURLToPath(
  new URL("./receiver-engine.sh", import.meta.url),
);

export function checkReceiver(
  project: string,
  program: string,
  dir: string,
  args: string[],
): void {
  execFileSync("bash", [launcher, "check", project, program, dir, ...args]);
}

export function receiverIdentity() {
  const [receiver_template_sha256, receiver_editor_sha256] = execFileSync(
    "bash",
    [launcher, "identity"],
    { encoding: "utf8" },
  )
    .trim()
    .split(" ");
  return { receiver_template_sha256, receiver_editor_sha256 };
}
