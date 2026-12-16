// Replay benchmark arms for a desktop or a selected phone.

export interface PlannedLeg {
  name: string;
  arm: "dev" | "ctl" | "native";
  device: string | null;
  workload: null;
  kind: "gsw" | "native" | null;
  required: boolean;
  report_only: boolean;
  /** Increments that must land before the leg can run (empty: runnable now). */
  needs: string[];
  /** Why it runs only sometimes (a precondition the plan cannot decide). */
  condition: string | null;
}

/** The g7-bench plan for the selected inputs. */
export function planGate7Bench(
  deviceId: string | null,
  inputs: readonly string[],
): PlannedLeg[] {
  const legs: PlannedLeg[] = [];
  for (const input of inputs) {
    if (deviceId === null) {
      legs.push({
        name: `native-bench-${input}`,
        arm: "native",
        device: null,
        workload: null,
        kind: "native",
        required: false,
        report_only: true,
        needs: [],
        condition: null,
      });
      legs.push({
        name: `ctl-bench-${input}-gsw`,
        arm: "ctl",
        device: null,
        workload: null,
        kind: "gsw",
        required: false,
        report_only: true,
        needs: [],
        condition: null,
      });
    } else {
      legs.push({
        name: `dev-bench-${input}-gsw-${deviceId}`,
        arm: "dev",
        device: deviceId,
        workload: null,
        kind: "gsw",
        required: false,
        report_only: false,
        needs: [],
        condition: null,
      });
    }
  }
  return legs;
}
