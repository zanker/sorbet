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

    // Sorted-set intersection over two name-hash vectors (both MUST be sorted ascending). Used by the
    // fast-path fan-out and by the Option-B Gate (b) reverse-call check (dossier 01).
    static bool nameHashesIntersect(const std::vector<core::WithoutUniqueNameHash> &changed,
                                    const std::vector<core::WithoutUniqueNameHash> &used);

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

    // ---- Incremental-resolver affected set (dossier 01 §6; WHITELIST / sound-by-default) ------
    //
    // Affected-file set for a hierarchy-changing (slow-path) edit, computed under an INVERTED,
    // sound-by-default rule:
    //
    //   CAP-UNLESS-PROVABLY-SAFE. The default answer is `exceededCap == true` (the caller falls
    //   back to the full slow path, which is always correct). `computeAffectedSetForSlowPath`
    //   returns a bounded set (`exceededCap == false`) ONLY when the edit is POSITIVELY PROVEN to
    //   be in the safe class below. Any edit the predicate cannot clear — including an
    //   unenumerated hazard shape — caps automatically. It NEVER returns a bounded set it cannot
    //   prove complete.
    //
    // Why inverted. The previous design was a hazard BLACKLIST: return a bounded set UNLESS a known
    // indirection was detected (constant-alias, re-export, enum-value-alias, T.type_alias-mixin,
    // sealed-subclass-across-files, reopen-through-alias, superclass-rebind-through-bareconst,
    // dangling binder, edited-file-defines-alias, …). Three adversarial waves each found a NEW
    // hazard shape the blacklist had not enumerated, and a blacklist can never be proven complete.
    // We therefore INVERT: prove the SAFE class positively and cap everything else.
    //
    // THE SAFE CLASS (positive, provable). An edit is safe iff its hierarchyHash change is explained
    // ENTIRELY by NET-NEW leaf definitions — newly-added classes/modules/methods/constants that:
    //   (a) did not exist in prevGS (genuinely new symbols, not a reopen/modification of an existing
    //       one). Proven by: no changed name (symmetric-diff of retypecheckableSymbolHashes) matches
    //       an existing prevGS class/module — reopening/deleting a class moves its own entry, and a
    //       shape change moves it via ClassOrModule::hash (which mixes superclass/mixins/type-members/
    //       flags), while a net-new class's constant name is absent from prevGS; PLUS no existing
    //       edited-file class has a USER ancestor (a user-ancestor swap is invisible to the per-file
    //       hash, so it is capped structurally). The universal `<root>` owner-scope tower is excluded
    //       (a top-level add benignly perturbs its member list). See `provablySafeAdditive`.
    //   (b) are not sealed and do not derive from a sealed/abstract class — an edited file whose
    //       (old ∪ new) usages mention a non-payload sealed/abstract class not defined in the edit
    //       CAPS (H2, broadened to abstract).
    //   (c) have no subclasses — automatic: a net-new symbol has no pre-existing subclass.
    //   (d) are not the target of any alias/re-export/type-alias — automatic (nothing pre-existing
    //       could alias a symbol that did not exist); enforced belt-and-suspenders by H1 in
    //       `computeAffectedSet` and by the (a) class-alias-fingerprint check.
    //   (e) no edited file defines an alias (H4 + the class-alias-fingerprint check) and prevGS
    //       holds no dangling binder (H3). These existing conditions become the NEGATIVE guard.
    // For such an edit the bounded set {direct source-name mention (over the changed names) ∪
    // ancestor closure} is PROVABLY complete: a net-new symbol cannot be reached through any
    // pre-existing indirection (there was nothing to alias, subclass, match on, or dangle-bind it),
    // so only files that name it directly — whose previously-unresolved reference now resolves — can
    // be affected, and those all appear in the changed-name fan-out.
    //
    // H1–H4 remain as fast early-caps (they reject a hazardous edit cheaply and skip the fan-out
    // work), but the FINAL rule is the positive safe-class predicate, so soundness does NOT depend
    // on H1–H4 being exhaustive. An unenumerated hazard fails the positive predicate and caps.
    //   (H1) alias/re-export/type-alias target in the closure. (H2) sealed/abstract cross-file
    //   mention. (H3) dangling binder in prevGS. (H4) edited file defines a class alias. Preserved
    //   controls: a new file (`hasNewFiles`) and an oversize fan-out (`> k * lspMaxFilesOnFastPath`)
    //   both cap. Over-capping only costs speed; a false bounded set costs correctness — when in
    //   doubt, CAP.
    //
    // SCOPE / B3 (unchanged). The invariant covers name/resolve-phase diagnostics. It does NOT close
    // over indirect resolved-TYPE inference edges (blocker B3: `x.m.n` where the shape of `m`'s
    // return type changed and the caller names neither the class nor an alias of it). Such a file's
    // name/resolve diagnostics do not change, so a caller reusing prior *typecheck* results must
    // re-typecheck the whole workspace (the documented B3 fallback).
    //
    // BEHAVIOR-NEUTRAL: this is computed alongside the existing fast/slow decision and does not
    // (yet) change it or any diagnostics. Wiring it into the slow path's reuse decision is Phase 4.
    struct ComputeAffectedSetResult {
        // Sorted (by FileRef id), unique. Only complete/meaningful when `exceededCap` is false.
        std::vector<core::FileRef> files;
        // True => the edit is not provably in the safe class (not purely-additive net-new, an
        // indirection hazard, an oversize fan-out, or a new file); a caller reusing the prior
        // resolved table MUST fall back to the full slow path (whole workspace). `files` is then an
        // incomplete prefix and must not be treated as the whole affected set. This is the DEFAULT.
        bool exceededCap = false;
    };

    // The set BUILDER (dossier signature: computeAffectedSet(prevGS, changedNames, changedSymbols);
    // `config` supplies the cap threshold and `changedFiles` the seed). It builds the sound
    // over-approximation {changed-file seeds ∪ ancestor/subclass closure ∪ one-hop name fan-out}
    // and applies the LOCAL caps (H1 alias-target, H3 dangling binder, H4 edited-file-defines-alias,
    // oversize). It does NOT itself apply the whitelist (net-new additive) gate — that needs the
    // edited files' NEW hashes and lives in `computeAffectedSetForSlowPath`, which invokes this
    // builder only AFTER positively proving the edit is a safe net-new-additive edit. A caller that
    // invokes this builder directly gets the over-approximation-or-local-cap, not the whitelist.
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

    // Slow-path entry — the WHITELIST decision point (cap-unless-provably-safe). Runs on the
    // typechecker thread at the top of a cancelable slow path, where `prevGS` is still the previous
    // resolved table and the edited files' OLD hashes are still in `prevGS`. It defaults to
    // `exceededCap == true` and returns a bounded set ONLY when the edit is positively proven to be
    // a NET-NEW leaf-addition (see the SAFE CLASS above): it runs the positive `provablySafeAdditive`
    // gate, then the sealed/abstract (H2) guard, and only then invokes the `computeAffectedSet`
    // builder — which itself applies the H1 (alias-target), H3 (dangling-binder), H4
    // (edited-file-defines-alias) and oversize local caps.
    static ComputeAffectedSetResult computeAffectedSetForSlowPath(const core::GlobalState &prevGS,
                                                                  const LSPConfiguration &config,
                                                                  const LSPFileUpdates &updates);
};
} // namespace sorbet::realmain::lsp

#endif
