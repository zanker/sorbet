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
    // Affected-file set for a hierarchy-changing (slow-path) edit, computed under a single
    // load-bearing invariant:
    //
    //   PROVABLY-COMPLETE-OR-CAP. For every definition-changing edit, `computeAffectedSet` returns
    //   EITHER a bounded set (`exceededCap == false`) that is PROVABLY a superset of every file
    //   whose name/resolve-phase diagnostics change, OR `exceededCap == true` (the caller falls
    //   back to the full slow path, which is always correct). It NEVER returns a confident bounded
    //   set it cannot prove complete.
    //
    // Rather than enumerate every indirection edge and fold it into the fan-out (whack-a-mole:
    // adversarial fuzzing kept finding new holes — constant-alias, re-export, enum-value-alias,
    // T.type_alias-mixin, sealed-subclass-across-files — each a bounded set that MISSED a file
    // whose resolve diagnostics changed), we characterize the SAFE edit class for which the cheap
    // fan-out is PROVABLY complete and CAP everything else.
    //
    // THE SAFE CLASS. An edit is safe (kept bounded) iff every changed class's complete reverse
    // dependency is captured by
    //     {direct source-name mention (usages.nameHashes)}  ∪  {ancestor/subclass closure},
    // i.e. the closure = the changed classes plus their transitive subclasses/mixin-users over the
    // reverse superClass+mixin graph (their DEFINING files are pulled in and their names folded
    // into the one-hop fan-out, so files that merely USE a subclass are reached) — AND the edit
    // touches NONE of the indirection hazards below. When any hazard is present we cannot prove the
    // bounded set complete, so we CAP.
    //
    // CAP POLICY — `exceededCap` is returned when the edit is not provably in the safe class:
    //   (H1) alias / re-export / type-alias indirection: some class in the affected closure is the
    //        target of a static-field alias (`AliasB = A`, `module M; X = A; end`,
    //        `T = T.type_alias { A }`, enum-value alias `V = E::Value`). A file may reference such a
    //        class ONLY through the alias token and thus escape the {name-mention ∪ closure}
    //        fan-out. (`computeAffectedSet`, via the reverse-alias index.)
    //   (H2) sealed-subclass exhaustiveness across files: an edited file mentions (old or new
    //        source usages) a sealed class — or an alias of one — that is NOT itself defined in an
    //        edited file. Adding/removing a subclass of a sealed class changes the exhaustiveness
    //        diagnostics of matchers that name the PARENT (never the new subclass); when the parent
    //        is defined entirely elsewhere it is not in the fan-out. (`computeAffectedSetForSlowPath`.)
    //   (H3) dangling binder: prevGS holds an unresolved ancestor (StubSuperClass / StubMixin) or a
    //        class/type-alias to the unresolved-constant stub (StubModule). A definition-changing
    //        edit may newly bind it to an added/reopened class along an edge absent from prevGS
    //        (which the closure and alias index cannot see), flipping resolution in files that
    //        reference the binder only indirectly. (`computeAffectedSet`; no-op when the workspace
    //        has no unresolved-ancestor/alias errors.)
    //   Preserved negative controls: a new file (`hasNewFiles`) and an oversize fan-out
    //   (`> k * lspMaxFilesOnFastPath`) both cap, as before.
    // Over-capping only costs speed; a false bounded set costs correctness — so when in doubt, CAP.
    //
    // SCOPE / B3. The invariant covers name/resolve-phase diagnostics. It deliberately does NOT
    // close over indirect resolved-TYPE inference edges (blocker B3: `x.m.n` where the shape of
    // `m`'s return type changed and the caller names neither the class nor an alias of it). That
    // reverse-type closure is not transitively cheap; a caller reusing prior *typecheck* results
    // must still re-typecheck the whole workspace (the documented B3 fallback). Such a file's
    // name/resolve diagnostics do not change, so this does not violate the invariant above; the §8
    // `indirect_type_dependency` case is exactly this typecheck-only edge.
    //
    // Phase 2 is BEHAVIOR-NEUTRAL: this is computed alongside the existing fast/slow decision and
    // does not (yet) change it or any diagnostics. Wiring it into the slow path is Phase 4.
    struct ComputeAffectedSetResult {
        // Sorted (by FileRef id), unique. Only complete/meaningful when `exceededCap` is false.
        std::vector<core::FileRef> files;
        // True => the edit is not provably in the safe class (an indirection hazard, an oversize
        // fan-out, or a new file); a caller reusing the prior resolved table MUST fall back to the
        // full slow path (whole workspace). `files` is then an incomplete prefix and must not be
        // treated as the whole affected set.
        bool exceededCap = false;
    };

    // The testable primitive (dossier signature: computeAffectedSet(prevGS, changedNames,
    // changedSymbols); `config` supplies the cap threshold and `changedFiles` the seed). It
    // implements the safe fan-out plus the H1 (alias-target) and oversize caps. The H2 (sealed
    // cross-file) cap needs the edited files' NEW usages and so lives in
    // `computeAffectedSetForSlowPath`; a caller that invokes this primitive directly is responsible
    // for the sealed cap (or must know its edits introduce no cross-file sealed subclass).
    //   - changedFiles:   the edited files' FileRefs (in prevGS) — always in the result.
    //   - changedNames:   name hashes of symbols that changed in the edited files (the one-hop
    //                     fan-out key). Need not be pre-sorted.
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
