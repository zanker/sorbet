#ifndef RUBY_TYPER_LSP_LSPFILEUPDATES_H
#define RUBY_TYPER_LSP_LSPFILEUPDATES_H

#include "ast/ast.h"
#include "common/common.h"
#include "core/FileHash.h"
#include "core/SymbolRef.h"
#include "main/lsp/LSPConfiguration.h"

namespace sorbet::realmain::lsp {
/**
 * Encapsulates an update to LSP's file state in a compact form.
 */
class LSPFileUpdates final {
public:
    // The file refs in the indexer's global state that correspond to files at the same index in the `updatedFiles`
    // vector.
    //
    // FileRefs are used here, because we explicitly ensure that the file refs match up between the indexer and
    // typechecker global states when applying updates in the slow path.
    std::vector<core::FileRef> updatedFileRefs;

    // Files that have been updated in this edit, and need to be sync'd with the typechecker's global state.
    std::vector<std::shared_ptr<core::File>> updatedFiles;

    // Any additional files implicated in a fast path edit.
    //
    // FileRefs are used here, because we explicitly ensure that the file refs match up between the indexer and
    // typechecker global states when applying updates in the slow path.
    std::vector<core::FileRef> fastPathExtraFiles;

    // This specific update contains edits with the given epoch
    uint32_t epoch = 0;

    // The total number of edits that this update represents. Used for stats and assertions.
    uint32_t editCount = 0;

    // The total number of edits in this update that are already committed & had diagnostics sent out (via preemption).
    // Used for stats and assertions.
    uint32_t committedEditCount = 0;

    // (Used in tests) Ensures that a slow path typecheck waits until this number of preemption occurs before finishing.
    int preemptionsExpected = 0;

    TypecheckingPath typecheckingPath = TypecheckingPath::Slow;

    // Indicates whether or not the incremental namer should be used on the fast path.
    bool fastPathUseIncrementalNamer = false;

    // Indicates that this update contains a new file. Is a hack for determining if combining two updates can take the
    // fast path.
    bool hasNewFiles = false;

    // If true, this update caused a slow path to be canceled.
    bool canceledSlowPath = false;

    // (Used in tests) Ensures that a slow path typecheck on these updates waits until it gets cancelled.
    bool cancellationExpected = false;

    /**
     * Merges the given (and older) LSPFileUpdates object into this LSPFileUpdates object.
     *
     * Resets `getTypecheckingPath`.
     */
    void mergeOlder(const LSPFileUpdates &older);

    /**
     * Returns a copy of this LSPFileUpdates object. Does not handle deepCopying `updatedGS`.
     */
    LSPFileUpdates copy() const;

    LSPFileUpdates() = default;
    LSPFileUpdates(LSPFileUpdates &&other) = default;
    LSPFileUpdates &operator=(LSPFileUpdates &&other) = default;

    LSPFileUpdates(const LSPFileUpdates &other) = delete;
    LSPFileUpdates &operator=(const LSPFileUpdates &other) = delete;

    struct FastPathFilesToTypecheckResult {
        // The number of files that would be checked in the fast path.
        uint32_t totalChanged = 0;

        // True when we should use the incremental namer, which happens if a symbol name changed and we brought in
        // additional related files to check.
        bool useIncrementalNamer = false;

        // Extra files that need to be typechecked because the file mentions the name of one of the changed symbols.
        std::vector<core::FileRef> extraFiles;
    };

    // It would be nice to have this accept `...<const core::File>...`
    // As written, it's possible to mutate the files, but that's not intentional.
    static FastPathFilesToTypecheckResult
    fastPathFilesToTypecheck(const core::GlobalState &gs, const LSPConfiguration &config,
                             const std::vector<std::shared_ptr<core::File>> &updatedFiles);

    // Overload because sometimes we have to look up the old file's hash in GlobalState (when
    // running on the typechecker thread), and sometimes we have to look it up in evictedFiles (when
    // running on the indexer thread).
    static FastPathFilesToTypecheckResult
    fastPathFilesToTypecheck(const core::GlobalState &gs, const LSPConfiguration &config,
                             const std::vector<std::shared_ptr<core::File>> &updatedFiles,
                             const UnorderedMap<core::FileRef, std::shared_ptr<core::File>> &evictedFiles);

    // ---- Phase 2 (dossier 01 incremental-resolver, §6, blockers B2/B3) ----------------------
    //
    // Transitively-closed affected-file set for a hierarchy-changing (slow-path) edit: a superset
    // of the files whose from-scratch resolution can change.
    //
    // The current one-hop fan-out (`fastPathFilesToTypecheck`) only reaches files that mention a
    // changed *name* by source token. A hierarchy change ripples through *subclasses*: reopening
    // `A` to add a mixin changes dispatch in every file that uses a subclass `B < A`, and those
    // files mention `B`, not `A`. `computeAffectedSet` closes that gap by adding
    // **ancestor/mixin back-edges** (blocker B2): from every shape-changed class it walks the
    // reverse superClass+mixin graph to all transitive subclasses / mixin-users, pulls in the
    // files that DEFINE them, and folds their names into the fan-out so files that merely USE a
    // subclass are reached too.
    //
    // Edit classes covered by a precise EDGE (the affected set contains the diverging file):
    //   - ancestor / mixin back-edges (B2): subclass-using and mixin-using files.
    //   - class-alias / re-export edges (`AliasB = A`, `module M; X = A; end`): files that
    //     reference the class only through the alias (folded via the alias reverse-index).
    //   - type-alias edges (`T = T.type_alias { A }`): files that type `x: T` and dispatch on it —
    //     the alias's name is folded onto every class its aliased type references.
    //   - enum-value / value-constant alias edges (`V = SomeEnum::Value`): an exhaustive `case`
    //     over the enum through such value-aliases is folded onto the enum (and its per-value
    //     singleton subclass), so gaining/losing an enum value reaches the matcher.
    //   - classes REOPENED in a file that (in prevGS) held no loc for them: rooted by changedNames
    //     (`computeAffectedSetForSlowPath`) so the ancestor BFS + alias fold fire for them.
    //
    // Soundness — empirically gated on the §8 + harden falsification corpora (see
    // scratchpad/audit/run_containment.rb): the returned set is a SUPERSET of every file whose
    // name/resolve-phase output changes, i.e. it is sound for *resolve* reuse. It deliberately does
    // NOT close over indirect resolved-type inference edges (blocker B3, e.g. `x.m.n` where the
    // shape of `m`'s return type changed and the caller never names it, nor any of its aliases):
    // that reverse-type closure is not transitively cheap, so a caller that wants to reuse prior
    // *typecheck* results must still re-typecheck the whole workspace (the documented B3 fallback).
    // The one §8 case not covered — `indirect_type_dependency` — is exactly this B3 edge. When the
    // affected set cannot be bounded (exceeds k * lspMaxFilesOnFastPath), `exceededCap` signals the
    // sound full-slow-path fallback.
    //
    // Phase 2 is BEHAVIOR-NEUTRAL: this is computed alongside the existing fast/slow decision and
    // does not (yet) change it or any diagnostics. Wiring it into the slow path is Phase 4.
    struct ComputeAffectedSetResult {
        // Sorted (by FileRef id), unique. Only complete/meaningful when `exceededCap` is false.
        std::vector<core::FileRef> files;
        // True => the affected set exceeded `k * lspMaxFilesOnFastPath`; a caller reusing the prior
        // resolved table MUST fall back to the full slow path (whole workspace). `files` is then an
        // incomplete prefix and must not be treated as the whole affected set.
        bool exceededCap = false;
    };

    // The testable primitive (dossier signature: computeAffectedSet(prevGS, changedNames,
    // changedSymbols); `config` supplies the cap threshold and `changedFiles` the seed).
    //   - changedFiles:   the edited files' FileRefs (in prevGS) — always in the result.
    //   - changedNames:   name hashes of symbols that changed in the edited files (the existing
    //                     one-hop fan-out key). Need not be pre-sorted.
    //   - changedSymbols: the classes/modules whose shape may have changed (roots of the reverse
    //                     ancestry walk); a sound over-approximation is "every class defined in an
    //                     edited file".
    static ComputeAffectedSetResult computeAffectedSet(const core::GlobalState &prevGS, const LSPConfiguration &config,
                                                       const std::vector<core::FileRef> &changedFiles,
                                                       const std::vector<core::WithoutUniqueNameHash> &changedNames,
                                                       const std::vector<core::ClassOrModuleRef> &changedSymbols);

    // Slow-path glue: derives (changedFiles, changedNames, changedSymbols) from `updates` against
    // the previous resolved GlobalState `prevGS`, then calls `computeAffectedSet`. Intended to run
    // on the typechecker thread at the top of a cancelable slow path, where `prevGS` is still the
    // previous resolved table and the edited files' OLD hashes are still in `prevGS`.
    static ComputeAffectedSetResult computeAffectedSetForSlowPath(const core::GlobalState &prevGS,
                                                                  const LSPConfiguration &config,
                                                                  const LSPFileUpdates &updates);
};
} // namespace sorbet::realmain::lsp

#endif
