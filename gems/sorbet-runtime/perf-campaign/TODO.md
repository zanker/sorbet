# sorbet-runtime perf campaign — parked state & TODOs

**Parked:** 2026-07-04, at commit `746262c8b` on branch `perf/sorbet-runtime-r7`.
**Delete this whole `perf-campaign/` directory before merging anything upstream** — it is a
parking lot, not shippable content.

## Where everything lives

- **`perf/sorbet-runtime-r7`** (this branch): the pure perf lineage — 49 commits over master
  (44 from campaign rounds 1–6, then round 7's three new benchmarks, the initializer inlining,
  and the SetterFactory sig unwrap). Tests: `995 runs, 2987 assertions, 8 failures, 0 errors`
  (the 8 are pre-existing Ruby-4.0 `Hash#inspect` cosmetic diffs, listed in `known_failures.txt`
  here). Verified with randomized seeds (`SEED=<n> bundle exec rake test`) — 10+ seeds clean.
  Rubocop clean.
- **`perf/sorbet-runtime-optimizations`** (main checkout `/usr/src/sorbet`): contains this same
  perf lineage **with an unrelated LSP/C++ workstream committed on top** (commits
  `0fadead7c..19e9cb658` and uncommitted `main/lsp/` changes owned by another session).
  ⚠️ Do not commit perf work there; do not touch the LSP work. Before any upstream PR, the two
  lineages must be untangled (cherry-pick or rebase the `gems/sorbet-runtime` commits onto a
  clean branch from master).
- To resume work: `git worktree add <dir> perf/sorbet-runtime-r7` (the /tmp worktree used during
  the campaign is disposable).

## Results so far (master → round-6 tip, all 18 bench tasks, min-of-5 both sides)

55 rows improved, 0 real regressions (the full comparison table was lost with the session
scratchpad — per-commit numbers live in every commit body, and TODO item 3 regenerates the
cumulative table as part of the closing sweep). Highlights: ifunset
getter −88%, `subtype_of?` Simple-vs-Union −73%, enum inspect −62%, `T.nilable(X)` construction
−53%, Hash validation −46%, `T::Props.new` −42%, setters −36%, kwargs sigs −23/−34%,
`from_hash` −32/−24%, sig declaration allocs −25%. Round-7 additions (after that table): new
`serialize` / `with` / `prop_memory` benchmarks (baselines in their commit bodies), initializer
nil/is_a? inlining (constructor −~12%), SetterFactory sig unwrap (prop_definition −~10%).

## TODOs, in priority order

1. **Adversarially review the five unreviewed round-7 commits.** Both round-7 pipeline runs were
   killed before their review phases ran. Unreviewed: the three benchmark commits
   (`bench/serialize.rb`, `bench/with.rb`, `bench/prop_memory.rb` + `tasks.rb` registrations),
   `1b07c95e8` (generated-initializer inlining), `746262c8b` (SetterFactory sig unwrap).
   Review lenses used all campaign: correctness (break it with real inputs — subclasses, plugins,
   frozen objects, boot-order), concurrency + constraint compliance, and for benchmarks:
   measurement validity (deterministic allocs, GC discipline, no config leakage). Every prior
   round's review caught real bugs (races, `NameError` load-order windows, contract breaks) —
   do not skip this.
2. **Implement the four remaining round-7 candidates**, specs with binding triage notes in
   `round7_candidates_final.json` here:
   - `enqueue-symbol-generators` (sonnet) — was mid-implementation when stopped; tree reverted,
     start fresh. Deterministic −40 allocs per 10-prop class expected.
   - `prop-dsl-unwrap-sig` (opus) — `checked(:never)` on `prop`/`const` DSL with exact
     error-path reproduction (~−15% prop_definition). The error-message parity assertions in the
     triage notes are binding.
   - `inheritance-bulk-import` (opus) — copy-on-write bulk prop import in `model_inherited`
     behind stock-decorator identity gates (−25-40% subclassing). Highest blast radius; the
     test matrix in the triage notes (include/extend/prepend, factory props, plugins) is binding.
   - `opt-with-generated-copy` (opus) — generated per-class `with()` replacing the
     serialize→merge→from_hash round-trip (probe floor −39/−44%; measured by the new `bench:with`).
     Must preserve: deserialize-transform-only semantics for changed values (no setter
     validation!), extra-props ArgumentError byte-parity, String+Symbol keys, override fallback
     via the `maybe_specialize_from_hash` owner-check seam.
3. **Run the closing sweep** after (2): master-side baselines for the three new benchmarks don't
   exist (they're branch-only); their "before" is in the benchmark commits' bodies. For the other
   15 tasks compare against a master worktree, min-of-5 both sides, `bench_tool.rb`.
4. **Untangle the branch topology** (see above) before any PR.
5. Unresolved loose end: a session note claimed an order-dependent (seed-dependent) test failure
   was introduced by some branch commit and mislabeled as flakiness. It does **not** reproduce at
   `1b07c95e8` across 10 random seeds. If it resurfaces, bisect with `SEED=<n> bundle exec rake
   test` against a master worktree at the same seed before blaming pre-existing failures.

## How to run the machinery

- **Benchmarks**: `bundle exec rake bench:<task>` from `gems/sorbet-runtime/`. The runner/
  comparator used all campaign is `bench_tool.rb` here:
  `BENCH_RUNTIME_DIR=<gem dir> ruby bench_tool.rb run <task> <runs> <out.json>` and
  `ruby bench_tool.rb compare <before.json> <after.json>`. Time metrics use min-of-N (noise
  floor ±3% at N=5); allocation rows are deterministic and are the robust signal.
- **Land bar** (unchanged all campaign): target metric ≥7% time win or a deterministic
  allocation reduction; no metric in any measured benchmark regresses ≥4%; full suite fingerprint
  identical (plus two randomized-seed runs); rubocop clean; exact semantics (same errors,
  messages, `T::Configuration` hooks); thread-safety preserved; Ruby ≥ 3.0.
- **Hard constraints**: no memoization keyed on unbounded call-site inputs (per-definition /
  per-type-object / existing pools fine); no WeakRef/ObjectSpace; no mere call-site inlining;
  never touch `call_validation_2_7.rb` or `tools/generate_call_validation.cc` (bazel-generated,
  not buildable here — CI diffs them).
- **Pipeline**: `sorbet-runtime-perf-round-v3.js` here is the orchestration script (serial
  implement→verify→commit-or-revert, then parallel adversarial review, then serial resolve),
  runnable via Claude Code's Workflow tool with
  `args: {specFile: <candidates json>, candidates: [{id, kind, complexity, benchmarks}]}`.
  Paths inside it point at the (disposable) /tmp worktree — update `BASE`/`WT` when resuming.

## Mechanisms already tried and closed (do not re-propose)

- def-based wrappers + hidden-alias dispatch for per-call sig speed: rejected twice, once fully
  implemented — per-method `module_eval` parse cost exceeds the win.
- Real-optional-param wrappers: alternating-arity call sites invert the win on Prism.
- kwargs `**kwargs` rebinding: semantics divergence (error-report ordering).
- Eager→lazy sig `caller_locations`: reverted — breaks the documented
  `sig_builder_error_handler` contract for handlers installed after class load.
- `frozen_string_literal` on generated code WITHOUT the generator default-literal audit:
  aliases shared frozen string defaults (landed later WITH the audit + `.dup`).
