# AGENTS.md

## Purpose

Scenewire streams a running Godot game's 2D canvas to native and browser receivers. It owns engine capture, the versioned wire protocol, the receivers and the browser client.

## Godot references

Prefer local, version-matched references.

- Hosts, capture, fixtures and reference renders use Godot 4.5.1. Consult `../godot-4.5.1-stable` and `../godot-docs-4.5`.
- The native receiver uses Godot 4.8. Consult `../godot-4.8-stable` and `../godot-docs-4.8`.

Use upstream documentation when the local references are insufficient or the question is about another Godot version.

## Architecture rules

- Keep capture, protocol, decoding and rendering responsibilities in their respective layers. See [Architecture](docs/architecture.md).
- Treat the [render-stream wire specs](render-stream/protocol/) and [input protocol](docs/input.md) as consumer contracts. Update specs and golden vectors deliberately when changing those contracts.
- Keep Scenewire independent of the scene renderer. `pnpm check-scenewire-boundary` checks references to the extracted packages and paths.
- Keep generated artifacts, screenshots, browser dumps, Godot temporary project files and build outputs ignored. Record a vendored third-party binary's digest, license and provenance beside it.

## Tooling

Use mise-managed tools and run package managers from the repo root unless a package-specific command requires its own directory.

```bash
mise exec -- pnpm install --frozen-lockfile
mise exec -- pnpm check
mise exec -- pnpm build
mise exec -- godot --version # Host editor
```

Use [the receiver setup](render-stream/receiver/README.md#build) for native receiver imports, scripts and replays.

Heavy package scripts queue through `scripts/heavy.sh`. Use `rig queue` to check a stalled command and retry on exit 75. For integration tests, follow the [runner and quiet-lock instructions](render-stream/scripts/README.md).

`pnpm typecheck` and `pnpm typecheck:render-stream` use TypeScript 7.1 beta. Its compiler is native, so code that parses TypeScript uses `typescript/sync` and `typescript/ast`. Declaration emit uses tsdown's TypeScript 7 generator. Editors need the TypeScript Native Preview extension. Run `pnpm typecheck:ts6` for type-level changes because downstream projects also typecheck our source with TypeScript 6.

## Validation

- Run the relevant package tests and typechecks. Use `render-stream/scripts/validate-increment.sh --plan` to see which integration legs a diff reaches.
- Protocol changes need codec and golden-vector checks. Changes to rendering need a receiver replay or a downstream consumer check that exercises the affected drawing.
- Keep run evidence under the ignored `artifacts/` tree. Use the repo runners for rendered Godot checks so they run in a private headless gamescope session.

## Consuming from source

Use the `development` export condition for TypeScript source. Node probes need a TypeScript-aware loader, for example `pnpm exec tsx --conditions=development`, to resolve extensionless source imports. Some downstream projects map package names directly to `packages/*/src`. Test against the assigned checkout using the consumer's source-root override.

## Commits

Follow [Commits and releases](docs/commit-and-release.md). Commit finished work. Use one commit per coherent change on `main`, squashing feature branches when integrating. Push branches or tags only on explicit request. Temporary validation refs and workflow staging are authorized as part of the documented remote-validation workflow.

## Worktrees

Create linked worktrees with `scripts/create-worktree.sh <name>`. It sets up shared links to keep version-matched sibling checkouts accessible. Use `scripts/worktree-admin.py inventory` to list checkouts. Its `migrate` and `prune` commands preview by default and apply changes with `--apply`.

Run `scripts/install-agent-config.sh` after cloning and in each new worktree. It links the supported agent configurations and installs the PreToolUse guard. The guard blocks nested `xvfb-run` and self-matching `pgrep -f` polling loops. It warns on pushes, `tsx` calls without the source condition, one-shot `pgrep -f` and package manager runs outside the repo root.

## Public and private material

This repository is public. Internal R&D lives in the private companion `tfoxy/godot-scenewire-internal`, checked out at `private/`. The agent config installer links that checkout into worktrees.

- Public material includes code, tests, fixtures, protocol specs, contributor and integration docs, and benchmarks with instructions.
- Keep research reports, performance investigations, results, handoffs, plans, internal agent configuration and device specifics in `private/`.
- Source comments should state the contract and the reason. Keep private references and results out of public commits, PR bodies, release notes and CI logs.
- `scripts/check-public-tree.py` enforces `scripts/public-tree.conf`. Add an allowlist entry for each new public Markdown document.

@private/AGENTS.md
