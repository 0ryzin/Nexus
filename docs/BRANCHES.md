# Branches

Audit and migration of 15 December 2026. Everything below was checked with `git rev-list`,
`git cherry` (patch equivalence) and a file-by-file comparison of the branch tips. Nothing was
force-pushed and no history was rewritten.

## Working branches

| Branch | Purpose |
|---|---|
| `main` | Stable, approved NEXUS code and the release source. Not used for experiments. |
| `engine-dev` | Active development and integration: the independent emulation engine (`engine/nexus`), xenOS and the NEXUS application while the programme runs. Private test builds are made from it. |

Temporary feature branches (`feature/<name>`, for example `feature/maxwell-command-processor`)
are used when a task is isolated enough to benefit; they are merged into `engine-dev`, checked
and then deleted. `mobile-dev` and `console-dev` are not created until that work starts.

## How `engine-dev` was made

`engine-dev` = `android-dev` at `997981b` (all independent-engine work: CPU interpreter and JIT,
kernel, services, loaders, filesystem, nvdrv, vi; and the application up to 0.9.13), with `main`
merged in (`bfe4efc`: Terms of Service, Privacy Policy, README update; the only three commits of
`main` that were not in `android-dev`). The merge had no conflicts.

CI: `nexus-core` (the engine on Linux, Windows, arm64), `nexus-linux-app` and `nexus-android` now
run on `engine-dev`; `nexus-deliver` (private draft deliveries) is started from `engine-dev`.
`nexus-build` and `nexus-linux` (full application builds) still run on `main` and `build/**`
pushes and can be started by hand on `engine-dev`.

## Audit of the other branches (15 Dec 2026)

| Branch | Tip | Finding | Action |
|---|---|---|---|
| `android-dev` | `997981b` | Every commit is in `engine-dev` (its tip is an ancestor of `engine-dev`; `engine-dev` CI passed). | Approved for deletion 15 Dec 2026; **not yet deleted** (see below). Android work will return on `mobile-dev`. |
| `tmp-0911-linux` | `c0842f9` | Every commit is in `engine-dev` (it was the 0.9.11 Linux test branch). | Approved for deletion 15 Dec 2026; **not yet deleted** (see below). |
| `feature/qemu-mutation-check` | `c02866c` | Temporary: three deliberate AArch32 bugs on top of `engine-dev`, to prove `a32_vs_qemu` catches them. Its test code is identical to `engine-dev`'s; the bugs and the CI results are recorded in `docs/INDEPENDENT_ENGINE_PROGRESS.md`. | Approved for deletion 15 Dec 2026; **not yet deleted** (see below). |
| `crash-symbolize` | `49785ae` | One commit not in any other branch, labelled by its author "throwaway branch, not for merging": it replaces `nexus-linux.yml` with a crash-decoding job. | Kept (unmerged work is not deleted). |
| `build/engine-integration` | `6809358` (0.0.0) | On the history before the repository was restarted on 11 Nov 2026 (no common ancestor with `main`). Its files are all in `engine-dev` in later versions, except the 0.0.0 release notes. | Notes copied to `docs/releases/archive/`. Branch kept (its commits are not in the current history). |
| `build/0.1.0` | `80796ea` (0.1.0) | Same old history; superseded except the 0.1.0 release notes. | Same as above. |
| `capture-dev` | `8b60776` (0.3.0 + capture module) | Same old history. The capture module (including the CPU colour-conversion fallback) is in `engine-dev`'s `capture/`; its fast-check workflow is covered by `nexus-build`. Release notes 0.2.0, 0.3.0 were only here. | Notes copied to `docs/releases/archive/`. Branch kept. |

The archived notes are outside `docs/releases/v*.md` on purpose: `nexus-build` updates release
pages from that pattern.

## Cleanup of 15 Dec 2026

The owner approved deleting `android-dev`, `tmp-0911-linux` and `feature/qemu-mutation-check`.
The development session's attempt (`git push origin --delete ...`) was refused with HTTP 403 by
the network proxy the session runs behind: branch deletion is not allowed from there, and the
refusal was not worked around. **The three branches still exist.** The owner can delete them on
GitHub (Branches page, or `git push origin --delete android-dev tmp-0911-linux
feature/qemu-mutation-check` from their own clone); this table will then be updated to "Deleted".

Before the attempt, each branch was checked: `android-dev` and `tmp-0911-linux` have tips that are
ancestors of `engine-dev` (`git merge-base --is-ancestor`), so every commit is kept in
`engine-dev`'s history. `feature/qemu-mutation-check` differed from `engine-dev` only by the three
planted bugs, which are recorded with the CI runs that caught them. The tips are recorded above,
so any of them can be restored with `git push origin <sha>:refs/heads/<name>` while GitHub keeps
the objects.

## Notes

- The repository is public. Pushed branches are visible to anyone; private test builds are
  delivered as draft releases, which only people with write access can see.
- `main`'s last `nexus-build` run (`bfe4efc`) failed in the Linux application tests
  (`TestLifecyclePausesAndResumes`); the Windows engine and application job passed.
