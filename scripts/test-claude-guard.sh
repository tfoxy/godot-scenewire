#!/usr/bin/env bash
# Self-test for scripts/claude-guard-bash.sh. Two-sided: the must-allow half replays the command
# lines in docs/, because a guard that blocks a documented workflow is worse than no guard.
#
# Every case runs twice, once per HARNESS: the Claude Code envelope, and the Codex CLI envelope
# (extra fields, no $CLAUDE_PROJECT_DIR, and a cwd one level down inside the repo, because Codex
# hooks run in the session cwd rather than at the repo root). The same guard file is registered
# with both CLIs, so an envelope-shape difference that changes a verdict is a bug.
#
# The cwd is NOT incidental here: rule 3 deliberately warns when a package manager runs outside the
# repo root, so cases that trip it have a different — and correct — verdict under the Codex
# harness. Those declare it with the 4th argument to `expect`; everything else must match.

set -uo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
REPO="$PWD"
GUARD="$REPO/scripts/claude-guard-bash.sh"

pass=0; fail=0

verdict() { # verdict <cmd> [cwd] [claude|codex|agents]
  local cmd="$1" cwd="${2:-$REPO}" harness="${3:-claude}" out
  if [ "$harness" = codex ]; then
    # Codex runs the hook in the session cwd, which is routinely a subdirectory.
    if [ -d "$cwd/packages" ]; then cwd="$cwd/packages"; fi
    out="$(jq -n --arg c "$cmd" --arg d "$cwd" \
            '{hook_event_name:"PreToolUse",tool_name:"Bash",cwd:$d,
              session_id:"0195f0de-0000-7000-8000-000000000000",
              turn_id:"turn_1",transcript_path:($d+"/.codex/transcript.jsonl"),
              permission_mode:"default",tool_use_id:"call_1",
              tool_input:{command:$c}}' \
          | env -u CLAUDE_PROJECT_DIR bash "$GUARD")"
  elif [ "$harness" = agents ]; then
    out="$(jq -n --arg c "$cmd" --arg d "$cwd" \
            '{hookEventName:"PreToolUse",cwd:$d,
              toolCall:{id:"call_1",name:"run_command",args:{CommandLine:$c}}}' \
          | env -u CLAUDE_PROJECT_DIR bash "$GUARD")"
  else
    out="$(jq -n --arg c "$cmd" --arg d "$cwd" \
            '{hook_event_name:"PreToolUse",tool_name:"Bash",cwd:$d,tool_input:{command:$c}}' \
          | bash "$GUARD")"
  fi
  if   printf '%s' "$out" | grep -qE '"(permissionDecision|decision)":[[:space:]]*"deny"'; then echo deny
  elif printf '%s' "$out" | grep -q 'additionalContext'; then echo warn
  else echo allow; fi
}

expect() { # expect <want> <cmd> [cwd] [codex-want]  — asserted under ALL three harnesses
  local want="$1" cmd="$2" cwd="${3:-$REPO}" codex_want="${4:-$1}" got harness w
  for harness in claude codex agents; do
    w="$want"
    [ "$harness" = codex ] && w="$codex_want"
    [ "$harness" = agents ] && [ "$w" = warn ] && w=allow
    got="$(verdict "$cmd" "$cwd" "$harness")"
    if [ "$got" = "$w" ]; then pass=$((pass+1)); else
      fail=$((fail+1)); printf 'FAIL  [%s] want=%-5s got=%-5s  %s\n' "$harness" "$w" "$got" "$cmd" >&2
    fi
  done
}

echo "== must block =="
expect deny 'xvfb-run -a pnpm test:webgpu-composite'
expect deny 'xvfb-run -a -s "-screen 0 2560x1440x24" pnpm bench:canvas-upload'
expect deny '../sts2-couch-coop/scripts/run-gpu.sh pnpm test:canvas-pixel'

echo "== must block: force-adding the private companion =="
expect deny 'git add -f private'
expect deny 'git add --force private/AGENTS.md'
expect deny 'git add -fA ./private'
expect deny 'git -C /tmp/x add -f -- private/docs'
expect deny 'cd x && git add -f private/'
expect deny "git add -f 'private/x y'"
echo "== must allow: other adds =="
expect allow 'git add private'
expect allow 'git add -f privateer.md'
expect allow 'git add -f docs/private/x'
expect allow 'git -C private add -f .'
expect allow 'git add -A'
expect allow 'git commit -m "git add -f private"'

echo "== must block: loops polling a self-matching pgrep -f =="
expect deny 'while pgrep -f "codex_task.py gate pacing --model" >/dev/null; do sleep 15; done; head x'
expect deny 'until ! pgrep -af foo; do sleep 1; done'
expect deny "timeout 3 bash -c 'while pgrep -f probe >/dev/null; do sleep 1; done'"
expect deny 'while pkill -0 -f server; do sleep 1; done'
echo "== must warn: one-shot pgrep -f =="
expect warn 'pgrep -af "codex_task.py gate|claude -p" | cut -c1-150'
expect warn 'pkill -f my-server'
echo "== must allow: other process waits =="
expect allow 'while pgrep -x godot >/dev/null; do sleep 1; done'
expect allow 'tail --pid=123 -f /dev/null'
expect allow 'git log --grep pgrep'

echo "== must warn, not block =="
expect warn 'tsx render-stream/scripts/report-gate7.ts'
expect warn 'pnpm test' "$REPO/packages/input"

echo "== must allow =="
# `pnpm` cases warn under the Codex harness on purpose: its session cwd is a subdirectory, which is
# exactly what rule 3 (run package managers from the repo root) exists to catch.
expect allow 'mise exec -- pnpm test:webgpu-composite' "" warn
expect allow 'pnpm test:canvas-pixel' "" warn
expect allow 'xvfb-run -a pnpm exec vitest run packages/input/test/pointerBrowser.test.ts' "" warn
expect allow 'mise exec -- pnpm check' "" warn
expect allow 'mise exec -- pnpm build' "" warn
expect allow 'mise exec -- pnpm test' "" warn
expect allow 'mise exec -- pnpm test:input-godot' "" warn
expect allow 'tsx --conditions=development render-stream/scripts/report-gate7.ts'
expect allow 'mise exec -- pnpm render-stream:report2' "" warn
expect allow 'biome check .'
expect allow 'vitest run packages/direct-peer'
expect allow 'bash scripts/install-agent-config.sh'

echo "== must warn: git push outside the remote wrapper =="
expect warn 'git push'
expect warn 'git push origin main'
expect warn 'git push --tags'
expect warn 'git push origin v1.2.3'
expect warn 'git -C .worktrees/x push origin HEAD:main'
expect warn 'git -C /tmp/y push origin feature'
expect warn 'cd x && git push'
expect warn 'mise exec -- pnpm test; git push origin topic'
expect warn '(git push)'
expect warn 'git push --force origin topic'
expect warn 'git push origin topic'
expect warn 'env GIT_SSH=x git -c core.x=y push origin topic'

strong() { # strong <yes|no> <cmd> — the stronger text appears (or not), under both harnesses
  local want="$1" cmd="$2" out has_strong
  out="$(jq -n --arg c "$cmd" --arg d "$REPO" '{cwd:$d,tool_input:{command:$c}}' | bash "$GUARD")"
  if printf '%s' "$out" | grep -q 'npm/NuGet publish'; then has_strong=yes; else has_strong=no; fi
  if [ "$has_strong" = "$want" ]; then pass=$((pass+1)); else
    fail=$((fail+1)); printf 'FAIL  strong-text want=%s got=%s  %s\n' "$want" "$has_strong" "$cmd" >&2
  fi
}
for c in 'git push' 'git push origin' 'git push origin main' 'git push origin HEAD:main' \
         'git push origin refs/heads/master' 'git push --tags' 'git push origin v1.2.3' \
         'git push --follow-tags origin topic' 'git push origin refs/tags/x' 'git push --mirror' \
         'git push --all' 'git push --force origin topic' 'git push -f origin topic' \
         'git push --force-with-lease origin topic' 'git push origin +topic'; do
  strong yes "$c"
done
for c in 'git push origin topic' 'git push -u origin topic' 'git -C /tmp/y push origin feature'; do
  strong no "$c"
done

echo "== must allow: sanctioned wrapper and non-push git =="
expect allow 'scripts/remote-validate.sh --only pure'
expect allow 'bash scripts/remote-validate.sh --only bench-instr --no-wait'
expect allow 'scripts/remote-run-branch.sh list'
expect allow 'git status'
expect allow 'git log --grep push'
expect allow 'git stash push -m wip'
expect allow 'echo pushing'
expect allow 'git pull'

echo "== must allow: command lines in docs/ =="
expected_deny_re='xvfb-run.*(test:(webgpu-composite|webgl-composite|canvas-pixel)|bench:canvas-upload)'
harvested=0; flagged=0
while IFS= read -r line; do
  harvested=$((harvested+1))
  for harness in claude codex agents; do
    if [ "$(verdict "$line" "$REPO" "$harness")" = deny ] \
       && ! printf '%s' "$line" | grep -Eq "$expected_deny_re"; then
      flagged=$((flagged+1))
      printf 'FAIL  [%s] guard denies a documented command: %s\n' "$harness" "$line" >&2
    fi
  done
done < <(
  awk '/^```/{inblock=!inblock; next} inblock' docs/*.md README.md AGENTS.md 2>/dev/null \
  | sed 's/^[[:space:]]*//' \
  | grep -E '^(pnpm|npm|npx|mise|tsx|node|xvfb-run|vitest|biome|godot)' \
  | sort -u
)
fail=$((fail+flagged))
echo "  replayed $harvested documented command lines under 3 harnesses, $flagged false positives"

echo
if [ "$fail" -eq 0 ]; then echo "guard self-test: $pass checks passed, 0 failures"
else echo "guard self-test: $pass passed, $fail FAILED" >&2; exit 1; fi
