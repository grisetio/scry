# AGENTS.md

- Read `ARCHITECTURE.md` before changing contracts, IPC schemas, CLI verbs, or directory ownership.
- Drive builds, formatting, comment checks, and tests through `Justfile`.
- Keep default test output concise, preserve exit status and complete diagnostics on failure, and support `--verbose`.
- Use `git+file://` flake URIs (never bare `.#` or `path:` URIs) so `.work/` and `.git/` are never copied into the Nix store.
- Build and link against C11, Objective-C ARC, `apple-sdk_15` (`darwinMinVersionHook "15.0"`), `jansson`, and Apple system frameworks (`AppKit`, `QuartzCore`, `CoreGraphics`, `ImageIO`, `Accelerate`, `ScreenCaptureKit`, `Virtualization`). Keep pure Tier 1 checks (`just check`) free of WindowServer dependencies.
- Zero comments in all code files, enforced by `just no-comments` and `checks.*.no-comments`. Put architectural rationale, invariants, and trade-offs in adjacent `README.md` files or `ARCHITECTURE.md`.
- Make one atomic commit per completed task, staging only task-owned hunks; report any overlap that blocks isolation.
- Never silently downgrade verification fidelity or report an unverified capability as passing. Every receipt and verdict must state observed evidence and unverified gaps explicitly.
