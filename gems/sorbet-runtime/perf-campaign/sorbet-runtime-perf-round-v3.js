export const meta = {
  name: 'sorbet-runtime-perf-round-v2',
  description: 'Serial implement->verify->commit loop supporting benchmark-addition candidates alongside optimizations, with adversarial review',
  phases: [
    { title: 'Implement', detail: 'one candidate at a time: benchmark additions land with stability criteria, optimizations with the perf bar' },
    { title: 'Review', detail: 'adversarial reviewers per landed commit' },
    { title: 'Resolve', detail: 'fix or revert commits with confirmed problems' },
  ],
}

// args = { candidates: [{ id, kind, complexity, benchmarks }], specFile: path }
// kind: 'benchmark' (adds new bench coverage) | 'optimization' (default)
const BASE = '/tmp/claude-0/-usr-src-sorbet/262ae392-0408-458b-803b-d53995a29786/scratchpad/r7-worktree/gems/sorbet-runtime'
const WT = '/tmp/claude-0/-usr-src-sorbet/262ae392-0408-458b-803b-d53995a29786/scratchpad/r7-worktree'
const SCRATCH = '/tmp/claude-0/-usr-src-sorbet/262ae392-0408-458b-803b-d53995a29786/scratchpad'
const BENCH_TOOL = `${SCRATCH}/bench_tool.rb`
const KNOWN_FAILURES = `${SCRATCH}/known_failures.txt`

const RESULT_SCHEMA = {
  type: 'object',
  required: ['id', 'status', 'measured', 'tests_ok', 'notes'],
  properties: {
    id: { type: 'string' },
    status: { type: 'string', enum: ['landed', 'rejected', 'escalate', 'error'] },
    commit_sha: { type: 'string', description: 'sha of the landed commit; NEVER put it anywhere except this field' },
    measured: { type: 'string' },
    tests_ok: { type: 'boolean' },
    notes: { type: 'string' },
    escalate_reason: { type: 'string' },
  },
}

const REVIEW_SCHEMA = {
  type: 'object',
  required: ['commit', 'verdict', 'must_fix', 'explanation'],
  properties: {
    commit: { type: 'string' },
    verdict: { type: 'string', enum: ['ok', 'problem'] },
    must_fix: { type: 'boolean' },
    explanation: { type: 'string' },
  },
}

const SHARED_RULES = `
SHARED RULES (both kinds):
- WORKING DIR: ${BASE} (branch perf/sorbet-runtime-r7, worktree root /tmp/claude-0/-usr-src-sorbet/262ae392-0408-458b-803b-d53995a29786/scratchpad/r7-worktree; the MAIN checkout /usr/src/sorbet belongs to a DIFFERENT active workstream (LSP/C++) - NEVER touch, build, stash, or commit there).
- Start and end porcelain-clean: "git -C /tmp/claude-0/-usr-src-sorbet/262ae392-0408-458b-803b-d53995a29786/scratchpad/r7-worktree status --porcelain" empty before you
  begin and after you commit/revert. A dirty tree corrupts the pipeline.
- Tests: "bundle exec rake test 2>&1 | tail -5" must show 995 runs, 2987 assertions, 8 failures,
  0 errors (the 8 known cosmetic failures listed in ${KNOWN_FAILURES}; verify names on any doubt).
  THEN run it twice more with random seeds: "SEED=<n> bundle exec rake test" (the seed reaches
  minitest via ENV, not TESTOPTS, on this minitest version) — record both seeds in your notes;
  each must also show 8 failures / 0 errors. An order-dependent failure that master does not
  exhibit with the same seed is YOURS (verify against a master worktree before blaming
  pre-existing flakiness — a prior agent mislabeled a branch-introduced bug that way).
- Rubocop: "bundle exec rubocop <changed files>" clean.
- Commit style: imperative one-liner + body with measured numbers, trailer line:
  Co-Authored-By: Claude Fable 5 <noreply@anthropic.com>
- Ruby >= 3.0 compat; thread-safety preserved; never touch call_validation_2_7.rb or
  tools/generate_call_validation.cc; never modify EXISTING bench/ or test/ files.
- ESCALATE (revert to pristine, status=escalate with precise notes) if the work needs a deeper
  redesign than you can verify.
- Your final message is consumed by a script - return the structured result, no prose, and put
  the commit sha ONLY in the commit_sha field.`

const OPT_PROTOCOL = `
OPTIMIZATION PROTOCOL - follow exactly, in order:
1. Confirm clean tree.
2. Fresh baselines BEFORE touching code, for every benchmark in your list:
   BENCH_RUNTIME_DIR=${BASE} ruby ${BENCH_TOOL} run <task> 5 ${SCRATCH}/<id>_<task>_before.json
3. Implement. Only touch files under ${BASE}/lib/.
4. Tests + rubocop per shared rules.
5. BENCH_RUNTIME_DIR=${BASE} ruby ${BENCH_TOOL} run <task> 5 ${SCRATCH}/<id>_<task>_after.json, then compare
   (bench_tool uses min-of-5 for time; noise floor ~+/-3%; allocation rows are deterministic).
6. DECISION: LAND if a declared target metric improved >=7% (time) or shows a deterministic
   allocation reduction, AND no metric in any measured benchmark regressed >=4%. BORDERLINE
   (target 5-9% or a non-target 3-5% regression): re-run the after side with 10 runs; if still
   ambiguous, REJECT. Otherwise REJECT and restore pristine.
HARD CONSTRAINTS: no memoization/caching keyed on unbounded call-site inputs (per-definition /
per-type-object / existing pools fine); no WeakRef/ObjectSpace; no mere call-site inlining;
EXACT semantics - same errors, same messages, same T::Configuration hooks.`

const BENCH_PROTOCOL = `
BENCHMARK-ADDITION PROTOCOL (this candidate ADDS benchmark coverage; there is NO perf bar):
1. Confirm clean tree.
2. Create the new file under ${BASE}/bench/ and register its task(s) in bench/tasks.rb, following
   the spec's measurement design and house style (see bench/deserialize.rb for Benchmark.measure
   style, bench/typecheck_kwargs_splat.rb for time_block + GC.stat allocation-delta style).
   Do NOT modify any existing bench file except the tasks.rb require/task additions.
3. Landing criteria, all required:
   a. "bundle exec rake bench:<task>" runs cleanly from ${BASE}.
   b. BENCH_RUNTIME_DIR=${BASE} ruby ${BENCH_TOOL} run <task> 5 ${SCRATCH}/<id>_baseline.json parses every metric line
      (check the printed metric count matches what the file prints) - if bench_tool cannot parse
      a line format, adjust YOUR output format (label: value ns/us + "Allocations..." lines),
      not bench_tool.
   c. Stability: min-of-5 time metrics repeatable (run twice, compare: within ~+/-4%); any
      allocation metrics deterministic (identical across runs).
   d. The measured workload exercises the real library path it claims (no dead-code elision, no
      measuring the harness).
   e. Tests + rubocop per shared rules (the bench file itself must be rubocop-clean).
4. Commit the new file + tasks.rb registration. Record the baseline numbers in the commit body -
   they are the "before" for later optimization commits.`

function implPrompt(c, specFile, escalationNote) {
  const isBench = c.kind === 'benchmark'
  return `You are implementing ONE ${isBench ? 'NEW-BENCHMARK' : 'performance-optimization'} candidate
in sorbet-runtime and verifying it end-to-end.

YOUR CANDIDATE: ${c.id} (kind: ${c.kind || 'optimization'}; benchmarks: ${(c.benchmarks || []).join(', ')})
Read your full spec FIRST: the JSON array entry with id == "${c.id}" in ${specFile}.
Treat its triage_notes as binding instructions from the lead.

The spec is a starting point, not gospel - verify against the real code and adapt within the
candidate's scope. Earlier commits this round may have changed files since the survey: trust the
working tree over the spec's line numbers. If the premise is wrong, reject with notes.
${escalationNote ? `\nPREVIOUS ATTEMPT (weaker model) ESCALATED with these notes - use them:\n${escalationNote}` : ''}
${SHARED_RULES}
${isBench ? BENCH_PROTOCOL : OPT_PROTOCOL}`
}

const reviewLenses = [
  {
    key: 'correctness',
    forBench: false,
    prompt: (sha) => `Adversarially review commit ${sha} on branch perf/sorbet-runtime-r7
in /usr/src/sorbet (a performance change to sorbet-runtime). Read the full diff ("git show ${sha}")
AND the surrounding code at current HEAD. Your job is to BREAK it: find inputs or states where
behavior differs from before the commit - wrong results, different exceptions or messages,
changed nil/false handling, broken edge cases (frozen objects, subclasses, plugins, inheritance,
custom decorators, method overrides, re-wrapping), violated invariants, load-order/boot-order
assumptions (a handler or plugin installed AFTER classes load). Run targeted Ruby snippets from
${BASE} (require_relative 'lib/sorbet-runtime'). Do NOT rely on wall-clock timing. Do NOT modify
files. must_fix requires a concrete failure scenario you are confident in.`,
  },
  {
    key: 'concurrency-constraints',
    forBench: false,
    prompt: (sha) => `Adversarially review commit ${sha} on branch perf/sorbet-runtime-r7
in /usr/src/sorbet (sorbet-runtime runs in heavily multithreaded production apps). Read
"git show ${sha}" and surrounding code at HEAD. Lenses: (1) Concurrency/ordering: unsynchronized
lazy init, non-idempotent init, partial publication, racing first calls, stale state after
config/plugin changes. (2) Constraint compliance: bans on (a) memoization keyed on unbounded
call-site inputs, (b) WeakRef/ObjectSpace, (c) mere call-site inlining. (3) API compatibility:
decorator rules Hashes and Decorator methods are quasi-public plugin API - flag silent facade
breaks. Do NOT modify files. must_fix requires a concrete scenario.`,
  },
  {
    key: 'benchmark-validity',
    forBench: true,
    prompt: (sha) => `Review commit ${sha} on branch perf/sorbet-runtime-r7 in
/usr/src/sorbet - it ADDS a new benchmark to sorbet-runtime's bench/ suite. Verify measurement
validity: (1) it exercises the real library path it claims (trace what actually executes; watch
for dead-code elision, warmup contaminating GC.stat deltas, measuring harness overhead);
(2) allocation counts printed are deterministic (run the task twice, diff); (3) GC discipline is
correct (GC.start before disable; re-enable after); (4) the workload shape is representative
(not a pathological corner dressed as typical); (5) it does not perturb other benchmarks
(no global config left mutated - check tasks.rb ordering effects by running an adjacent task
after it in one process if the file mutates T::Configuration); (6) rubocop/test suite unaffected.
Run it from ${BASE}. You may run benchmarks here (you are the only reviewer of this commit
running timing). must_fix only for invalid measurement or side effects, not style.`,
  },
]

function resolvePrompt(sha, findings) {
  return `Commit ${sha} on branch perf/sorbet-runtime-r7 in /usr/src/sorbet has
confirmed problems from adversarial review:

${findings.map((f, i) => `${i + 1}. [${f.key}] ${f.explanation}`).join('\n\n')}

Decide: FIX in place (follow-up commit preserving the commit's purpose) or REVERT
("git revert --no-edit ${sha}", resolving conflicts if later commits touched the same lines).
Fix only if confident; verify any perf claim via a controlled A/B against the commit's actual
parent (prior rounds reverted a commit for measuring against stale baselines - and later found
one such revert was itself based on a wrong A/B; measure carefully, min-of-5 one side at a time,
nothing else running).
${SHARED_RULES}
${OPT_PROTOCOL}`
}

let parsedArgs = args
if (typeof parsedArgs === 'string') parsedArgs = JSON.parse(parsedArgs)
const candidates = (parsedArgs && parsedArgs.candidates) || []
const specFile = parsedArgs && parsedArgs.specFile
if (!candidates.length || !specFile) return { error: 'need args.candidates and args.specFile' }

// ---- Phase 1: strictly serial (benchmarks are CPU-sensitive) ----
phase('Implement')
const results = []
for (const c of candidates) {
  log(`[${results.filter(r => r.status === 'landed').length} landed] starting ${c.id} (${c.kind || 'optimization'}, ${c.complexity})`)
  let r = await agent(implPrompt(c, specFile), {
    label: `impl:${c.id}`,
    phase: 'Implement',
    schema: RESULT_SCHEMA,
    model: c.complexity === 'opus' ? 'opus' : 'sonnet',
  })
  if (r && r.status === 'escalate' && c.complexity !== 'opus') {
    log(`${c.id}: escalated -> retrying with opus`)
    r = await agent(implPrompt(c, specFile, r.escalate_reason || r.notes), {
      label: `impl-opus:${c.id}`,
      phase: 'Implement',
      schema: RESULT_SCHEMA,
      model: 'opus',
    })
  }
  results.push(r || { id: c.id, status: 'error', measured: '', tests_ok: false, notes: 'agent died' })
}

// Recover shas the agent misplaced (empty commit_sha but landed) from git log by title match is
// not reliable in-script; instead flag them for the orchestrator.
const landed = results.filter(r => r.status === 'landed' && r.commit_sha)
const missingSha = results.filter(r => r.status === 'landed' && !r.commit_sha).map(r => r.id)
log(`Implement done: ${landed.length} landed with sha, ${missingSha.length} landed MISSING SHA (${missingSha.join(',')}), ${results.filter(r => r.status === 'rejected').length} rejected`)

// ---- Phase 2: adversarial review, parallel (read-only; benchmark-validity reviewers may time - they are one-per-commit) ----
phase('Review')
const reviews = await parallel(landed.flatMap(r => {
  const c = candidates.find(x => x.id === r.id) || {}
  const isBench = c.kind === 'benchmark'
  const lenses = reviewLenses.filter(l => l.forBench === isBench)
  return lenses.map(lens => () =>
    agent(lens.prompt(r.commit_sha), {
      label: `review:${lens.key}:${r.id}`,
      phase: 'Review',
      schema: REVIEW_SCHEMA,
      model: c.complexity === 'opus' ? 'opus' : 'sonnet',
    }).then(v => v && { ...v, key: lens.key, id: r.id }))
}))

const problems = reviews.filter(Boolean).filter(v => v.verdict === 'problem' && v.must_fix)
log(`Review done: ${problems.length} must-fix problems across ${landed.length} commits`)

// ---- Phase 3: serial resolve ----
phase('Resolve')
const resolutions = []
const byCommit = {}
for (const p of problems) (byCommit[p.commit] = byCommit[p.commit] || []).push(p)
for (const sha of Object.keys(byCommit)) {
  const res = await agent(resolvePrompt(sha, byCommit[sha]), {
    label: `resolve:${sha.slice(0, 8)}`,
    phase: 'Resolve',
    schema: RESULT_SCHEMA,
    model: 'opus',
  })
  resolutions.push(res)
}

return {
  results,
  missingSha,
  reviews: reviews.filter(Boolean),
  resolutions,
  landed_count: landed.length,
  problem_count: problems.length,
}