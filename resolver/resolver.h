#ifndef SORBET_RESOLVER_RESOLVER_H
#define SORBET_RESOLVER_RESOLVER_H

#include "ast/ast.h"
#include "common/concurrency/WorkerPool.h"
#include <memory>
#include <optional>

namespace sorbet::resolver {

class Resolver final {
public:
    static ast::ParsedFilesOrCancelled run(core::GlobalState &gs, std::vector<ast::ParsedFile> trees,
                                           WorkerPool &workers);
    Resolver() = delete;

    /**
     * Only runs tree passes, used for incremental changes that do not affect global state. Assumes
     * that `run` was called on a tree that contains same definitions before (LSP uses heuristics
     * that should only have false negatives to find this)
     *
     *
     * These two versions are explicitly instantiated in resolver.cc
     */
    static ast::ParsedFilesOrCancelled runIncremental(core::GlobalState &gs, std::vector<ast::ParsedFile> trees,
                                                      bool ranIncrementalNamer, WorkerPool &workers,
                                                      absl::Span<const core::ClassOrModuleRef> symbolsToRecompute);

    // used by autogen only
    static std::vector<ast::ParsedFile> runConstantResolution(core::GlobalState &gs, std::vector<ast::ParsedFile> trees,
                                                              WorkerPool &workers);

    static void finalizeSymbols(core::GlobalState &gs,
                                std::optional<absl::Span<const core::ClassOrModuleRef>> symbolsToRecompute);

    // Phase 3 (dossier 01, blocker B1): subset-scoped ancestor finalization + linearization.
    //
    // `finalizeAncestors(gs, affectedClasses)` resolves `todo` superClasses for only the affected
    // class closure (the Phase-2 affected set plus, via the recursion in `computeClassLinearization`,
    // their needed ancestors), producing BYTE-IDENTICAL superClass/linearization results to the full
    // `run` pass on those classes -- provided every class whose linearization can change has been
    // reset to its raw declared mixins (as the incremental namer does when re-entering an edited
    // file's classes) and `affectedClasses` is a superset of that changed closure.
    //
    // `finalizeAncestorsAndLinearizeIncremental` is the combined entry mirroring `run`'s
    // `finalizeAncestors` -> `computeLinearization` order.
    //
    // These are NOT wired into `runIncremental`/the fast path yet (that is Phase 4, which also needs
    // the raw-mixin reset + complement-diagnostic reuse); today they are exercised only by the
    // differential linearization-equality test.
    static void finalizeAncestors(core::GlobalState &gs, absl::Span<const core::ClassOrModuleRef> affectedClasses);
    static void finalizeAncestorsAndLinearizeIncremental(core::GlobalState &gs,
                                                         absl::Span<const core::ClassOrModuleRef> affectedClasses);

    // Full-pass ancestor finalization over `newClassOrModules()`. Called internally by `run`; also
    // public so the Phase-3 differential test can produce the from-scratch oracle it compares the
    // subset overload against.
    static void finalizeAncestors(core::GlobalState &gs);
};

} // namespace sorbet::resolver

#endif
