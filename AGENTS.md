# AGENTS.md

A change is one unit of work: a feature, a fix, a refactor. It can span several commits or a whole PR.

## Commits

- One-line Conventional Commits subject, scoped to the area it touches (`fix(android): …`, `feat(react-native): …`, `perf(jsc): …`). Add a brief body only when the subject is not enough.
- No attribution lines (`Co-Authored-By` or similar).

## Every change

- Add an entry to the root `CHANGELOG.md` under `## Unreleased`, and to `packages/react-native/CHANGELOG.md` as well when it touches React Native. Keep changelogs current; a release renames `Unreleased` to the version, and that section becomes the GitHub release notes.
- Other packages under `packages/` only publish prebuilt runtimes and have no changelog of their own.
- Update the `README.md` of each package it touches when behaviour, APIs or setup change.
- Find the simplest solution, and verify it before calling it done.
- Every feature and fix goes into both the JSI and the Node-API implementations, and is cross-checked by running the same specs on both. A feature built in only one is a silent no-op in the other.
- A fix isn't verified until it has run on every engine it touches. A green V8 run says nothing about Hermes, JSC, QuickJS or PrimJS.

## Code

- Few comments, technical only. No references to plans, tickets or history.
- No unnecessary tests, and none for project files such as CI or scripts. Use temporary test files while implementing, and never commit or push them.
- `NativeScript/jsi` is shared with Android: no Objective-C or Foundation imports there. `npm run check:jsi-neutral` and `npm run check:ffi-boundaries` must pass.
- `vendor/<engine>/` holds third-party engine sources. Change them only through the patch scripts (for example `npm run patch-quickjs`), never by hand.
- `packages/react-native` ships the ObjC bridge sources inside its pod, without `napi/`. Anything it includes from `napi/` builds here and breaks for users.

## Verifying

- Run QuickJS on any change to object lifetime or ownership: it aborts where V8 and JSC leak silently.
- Android timing specs need a real device; the emulator's scheduling fakes failures.
- Check that a native change actually shipped in the build you're testing before trusting a green run.

## Pull requests

- Keep the body short and unwrapped. Say what was implemented and what changed: what it adds, fixes or breaks. Don't list files or code references.
- For performance work, add a before/after table, and re-run the full benchmark table rather than only the entries you changed.
