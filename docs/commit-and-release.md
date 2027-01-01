# Commits and releases

Scenewire uses Conventional Commits and records changes that affect stream hosts, receivers and
integrators in [CHANGELOG.md](../CHANGELOG.md).

## The short version

```
type(scope)!: imperative subject, <=72 chars, no trailing period

Body prose: what changed and why, wrapped at <=100 columns. Optional.

Changelog: one sentence an integrator would read — feat/fix/perf only, or `none`
```

- Enforced by `scripts/githooks/commit-msg` **on `main` only**. Feature branches are free.
- `scripts/githooks/pre-commit` checks staged Biome and Markdown/YAML formatting **on `main` only**.
- Installed by `scripts/install-agent-config.sh` (`core.hooksPath`), so it holds in every worktree.
- Emergency bypass: `git commit --no-verify`.

## Types

Nine, closed. If none fits, the commit is probably two commits.

| Type       | For                                                                                    | Trailer  |
| ---------- | -------------------------------------------------------------------------------------- | -------- |
| `feat`     | a capability a consumer can use                                                        | required |
| `fix`      | a defect a consumer could hit — including a geometry or appearance mismatch with Godot | required |
| `perf`     | a measured speed or memory win                                                         | required |
| `refactor` | no behaviour change — including retiring a shipped flag or experiment                  | —        |
| `docs`     | documentation only                                                                     | —        |
| `test`     | tests, benches, harnesses, fixtures, parity gates                                      | —        |
| `build`    | build, dependencies, packaging                                                         | —        |
| `ci`       | workflows and the release pipeline                                                     | —        |
| `chore`    | everything else                                                                        | —        |

Use a scope that identifies the affected area, such as `capture`, `rs-core`, `input` or
`render-stream-client`. Mark breaking changes with `!` before the colon and a `BREAKING CHANGE:`
footer explaining the impact on consumers.

## The `Changelog:` trailer

Write the release note when you make the commit.

```
fix(client): restore playback after reconnect

Resume the presentation loop after the receiver adopts the new session.

Changelog: The browser receiver resumes playback after reconnecting to its host.
```

- Only `feat`, `fix` and `perf` require a trailer. Use `Changelog: none` when the change has no
  effect on consumers.
- Describe what a host, receiver or downstream application sees. Name the affected package,
  export or protocol feature when it helps the integrator.
- Indent the continuation lines of a wrapped trailer. Each `Changelog:` trailer becomes one entry, so
  a commit can carry several.
- For changes that span repositories, an optional `Refs: sts2-couch-coop@<sha>` trailer can point
  to the corresponding consumer change.

## Branches and merging

`main` gets **one commit per coherent change**. A self-contained change commits straight to `main`;
longer work goes on a branch, where nothing is enforced, and comes back as a single squash commit:

```bash
git switch main
git merge --squash my-branch
git commit            # the .gitmessage template opens; this message is the one that is checked
```

The reason for squashing is legibility: `git log --oneline` on `main` should read as a list of
changes, and `git blame` should land on a commit whose body explains the whole change.

## Public tree check

This repository is public, and `scripts/check-public-tree.py` keeps internal material out of it.
It runs in `pnpm check` (alone: `pnpm check-public-tree`), in the `pre-push` hook that
`scripts/install-agent-config.sh` wires up, and in `scripts/remote-validate.sh` before its snapshot
push. It refuses:

- a tracked `*.md` / `*.mdx` file that is not on the allowlist in `scripts/public-tree.conf`;
- a path on that file's denylist (research results, handoffs, design notes, ledgers, `private/`),
  in the tree or added by any commit being pushed;
- text matching its personal-data patterns (documented placeholders are allowed);
- on push, a branch that still descends from history from before a rewrite of `main`.

A new public document needs one `allow-md` line in `scripts/public-tree.conf`, in the same change.
Material for maintainers only (investigations, results, plans, internal agent configuration)
belongs in the private companion checked out at `private/`, which is gitignored; the installer
links each worktree's `private` to the main checkout's. Run `bash scripts/test-check-public-tree.sh`
after changing the check itself.

## Release notes and tags

1. Run `scripts/collect-changelog.sh` to draft release notes from the trailers since the last tag.
   Review any `feat`, `fix` or `perf` commits the script lists as missing a trailer.
2. Edit the draft into a `## [x.y.z] - YYYY-MM-DD` section in `CHANGELOG.md`.
   Run `scripts/changelog-section.sh x.y.z` to check that the section can be extracted.
3. Commit the changelog and any release metadata. Maintainers create and push annotated tags.

Scenewire consumers build from source. Tags mark source releases. A `v*` tag also runs the native release
workflow, which builds the Windows DLLs from source and attaches them to a draft GitHub release; see
[Code signing policy](code-signing.md).

Branch and tag pushes require an explicit request. The documented remote-validation workflow
may push its temporary validation refs and stage its workflow as part of validation.

## Reading the history

`git log` on `main` is the history. **`priv` is not.** It is a frozen local archive of the
development history from before this repo was published — 597 commits, unrelated to `main`'s
history, in a mix of styles that predates this document. It is kept for archaeology, never
published, never committed to, and never a model for how to write a commit here.
