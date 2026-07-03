#include "main/lsp/LSPFileUpdates.h"
#include "common/sort/sort.h"
#include "core/core.h"
#include <cstdlib>

using namespace std;

namespace sorbet::realmain::lsp {
void LSPFileUpdates::mergeOlder(const LSPFileUpdates &older) {
    ENFORCE(this->updatedFiles.size() == this->updatedFileRefs.size());
    ENFORCE(older.updatedFiles.size() == older.updatedFileRefs.size());

    editCount += older.editCount;
    committedEditCount += older.committedEditCount;
    hasNewFiles = hasNewFiles || older.hasNewFiles;
    cancellationExpected = cancellationExpected || older.cancellationExpected;
    preemptionsExpected += older.preemptionsExpected;

    // For updates, we prioritize _newer_ updates.
    UnorderedSet<core::FileRef> encountered(this->updatedFileRefs.begin(), this->updatedFileRefs.end());

    auto ix = -1;
    for (auto fref : older.updatedFileRefs) {
        ++ix;

        if (encountered.contains(fref)) {
            continue;
        }
        encountered.emplace(fref);
        this->updatedFileRefs.push_back(fref);
        this->updatedFiles.push_back(older.updatedFiles[ix]);
    }
    typecheckingPath = TypecheckingPath::Slow;
}

LSPFileUpdates LSPFileUpdates::copy() const {
    LSPFileUpdates copy;
    copy.epoch = epoch;
    copy.editCount = editCount;
    copy.committedEditCount = committedEditCount;
    copy.typecheckingPath = typecheckingPath;
    copy.hasNewFiles = hasNewFiles;
    copy.updatedFileRefs = updatedFileRefs;
    copy.updatedFiles = updatedFiles;
    copy.cancellationExpected = cancellationExpected;
    copy.preemptionsExpected = preemptionsExpected;
    return copy;
}

namespace {

// Returns `true` if the two containers share a value, and `false` otherwise. This requires that the two containers are
// sorted, which is also a requirement of using `absl::c_set_intersetion`, so this is a drop-in replacement when the
// resulting set isn't needed.
//
// This is adapted from
// https://github.com/llvm/llvm-project/blob/b89e774672678ef26baf8f94c616f43551d29428/libcxx/include/__algorithm/set_intersection.h#L47-L123
// and modified to return early when any intersection is found.
bool intersects(const vector<core::WithoutUniqueNameHash> &changed, const vector<core::WithoutUniqueNameHash> &used) {
    auto changedIt = changed.begin();
    auto changedEnd = changed.end();
    auto usedIt = used.begin();
    auto usedEnd = used.end();

    bool prevEqual = false;

    while (usedIt != usedEnd) {
        auto changedNext = std::lower_bound(changedIt, changedEnd, *usedIt);
        std::swap(changedNext, changedIt);
        bool changedEqual = changedNext == changedIt;

        // If we didn't advance `changedIt`, and the previous lower_bound call for `used` also didn't advance `usedIt`,
        // we've found a match.
        if (changedEqual && prevEqual) {
            return true;
        }
        prevEqual = changedEqual;

        if (changedIt == changedEnd) {
            break;
        }

        auto usedNext = std::lower_bound(usedIt, usedEnd, *changedIt);
        std::swap(usedNext, usedIt);
        bool usedEqual = usedNext == usedIt;

        // If we didn't advance `usedIt`, and the previous lower_bound call for `changed` also didn't advance
        // `changedIt`, we've found a match.
        if (usedEqual && prevEqual) {
            return true;
        }
        prevEqual = usedEqual;
    }

    return false;
}

// An output iterator that only writes out the `nameHash` component of a `SymbolHash`. This allows us to avoid
// materializing a vector of `WithoutUniqueNameHash` when we're only interested in the `nameHash` components.
class NameHashOutputIterator final {
public:
    using container_type = vector<core::WithoutUniqueNameHash>;

    NameHashOutputIterator(container_type &container) : container{container} {}

    NameHashOutputIterator &operator=(const core::SymbolHash &symHash) {
        container.emplace_back(symHash.nameHash);
        return *this;
    }

    NameHashOutputIterator &operator++() {
        return *this;
    }

    NameHashOutputIterator &operator*() {
        return *this;
    }

private:
    container_type &container;
};

} // namespace

LSPFileUpdates::FastPathFilesToTypecheckResult
LSPFileUpdates::fastPathFilesToTypecheck(const core::GlobalState &gs, const LSPConfiguration &config,
                                         const vector<shared_ptr<core::File>> &updatedFiles,
                                         const UnorderedMap<core::FileRef, shared_ptr<core::File>> &evictedFiles) {
    UnorderedMap<core::FileRef, size_t> changedFiles;
    vector<core::WithoutUniqueNameHash> changedSymbolNameHashes;

    FastPathFilesToTypecheckResult result;
    Timer timeit(config.logger, "compute_fast_path_file_set");
    auto idx = -1;
    for (const auto &updatedFile : updatedFiles) {
        idx++;
        auto fref = gs.findFileByPath(updatedFile->path());
        // We don't support new files on the fast path. This enforce failing indicates a bug in our fast/slow
        // path logic in LSPPreprocessor.
        ENFORCE(fref.exists());
        ENFORCE(updatedFile->getFileHash() != nullptr);
        if (config.opts.cacheSensitiveOptions.sorbetPackages && updatedFile->isPackage(gs)) {
            // Only relevant in --sorbet-packages mode. Package declarations do not have method
            // hashes. Instead we rely on recomputing packages if any __package.rb source
            // changes.
            continue;
        }
        if (!fref.exists()) {
            // Defensive (?)
            continue;
        }

        // When run from the indexer, the old file will actually have been evicted from the GlobalState so that the new
        // file can be given to the pipeline to be indexed (and thus have the new hashes computed), so that the
        // `updatedFile` and `fref.data(gs)` actually are the same File object. For this case, we have to find the old
        // File's hashes in `evictedFiles`.
        //
        // When run from the typechecker, the old file will not yet have been evicted before
        // fastPathFilesToTypecheck is called (it will be evicted later on that thread, right
        // before calling into the pipeline). On that thread, `updatedFile` represents the new
        // File, and the thing in GlobalState is the old File.
        const auto &oldLocalSymbolTableHashes = evictedFiles.empty()
                                                    ? fref.data(gs).getFileHash()->localSymbolTableHashes
                                                    : evictedFiles.at(fref)->getFileHash()->localSymbolTableHashes;
        const auto &newLocalSymbolTableHashes = updatedFile->getFileHash()->localSymbolTableHashes;
        const auto &oldRetypecheckableSymbolHashes = oldLocalSymbolTableHashes.retypecheckableSymbolHashes;
        const auto &newRetypecheckableSymbolHashes = newLocalSymbolTableHashes.retypecheckableSymbolHashes;

        // Find which hashes changed. Note: retypecheckableSymbolHashes are pre-sorted, so set_difference should work.
        // This will insert two entries into `retypecheckableSymbolHashes` for each changed method, but they
        // will get deduped later.
        absl::c_set_symmetric_difference(oldRetypecheckableSymbolHashes, newRetypecheckableSymbolHashes,
                                         NameHashOutputIterator(changedSymbolNameHashes));

        changedFiles.emplace(fref, idx);
    }

    result.totalChanged = changedFiles.size();

    if (changedSymbolNameHashes.empty()) {
        // Optimization--skip the loop over every file in the project (`gs.getFiles()`) if
        // the set of changed symbols is empty (e.g., running a completion request inside a
        // method body)
        return result;
    }

    result.useIncrementalNamer = true;

    core::WithoutUniqueNameHash::sortAndDedupe(changedSymbolNameHashes);

    size_t i = 0;
    // skip idx 0 (corresponds to File that does not exist, so it contains nullptr)
    for (auto &oldFile : gs.getFiles().subspan(1)) {
        i++;

        auto ref = core::FileRef(i);
        if (changedFiles.contains(ref)) {
            continue;
        }

        if (config.opts.cacheSensitiveOptions.sorbetPackages && oldFile->isPackage(gs)) {
            continue; // See note above about --sorbet-packages.
        }

        if (oldFile->isPayload()) {
            // Don't retypecheck files in the payload via incremental namer, as that might
            // cause well-known symbols to get deleted and assigned a new SymbolRef ID.
            continue;
        }

        ENFORCE(oldFile->getFileHash() != nullptr);
        if (!intersects(changedSymbolNameHashes, oldFile->getFileHash()->usages.nameHashes)) {
            continue;
        }

        result.extraFiles.emplace_back(ref);
        result.totalChanged += 1;

        if (result.totalChanged > (2 * config.opts.lspMaxFilesOnFastPath)) {
            // Short circuit, as a performance optimization.
            // (gs.getFiles() is usually 3-4 orders of magnitude larger than lspMaxFilesOnFastPath)
            //
            // The "2 * ..." is so that we can get a rough idea of whether there's an easy
            // bang-for-buck bump we could make to the threshold by reading the logs.
            //
            // One of three things could be true:
            // - We're running on the indexer thread via commitEdit to decide typecheckingPath,
            //   which only cares about how many extra files there are, not what they are.
            // - We're running on the indexer thread via canPreempt to decide whether preemption
            //   is possible, which also only cares about the count.
            // - We're running on the typechecker thread (knowing that typecheckingPath was already
            //   TypecheckingPath::Fast) and simply need to compute the list of files to typecheck.
            //   But that would be a contradiction--because otherwise the indexer would have marked
            //   the update as not being able to take the fast path.
            //
            // So it's actually only one of the first two things that's true, and neither of which
            // care about the full file list, so let's early exit.
            return result;
        }
    }

    return result;
}

namespace {
const UnorderedMap<core::FileRef, shared_ptr<core::File>> EMPTY_CONST_MAP;

// The `k` in the Phase-2 "fall back to the full slow path above k * lspMaxFilesOnFastPath" cap.
// Matches the `2 *` short-circuit already used by fastPathFilesToTypecheck.
constexpr size_t AFFECTED_SET_CAP_MULTIPLIER = 2;

} // namespace

LSPFileUpdates::FastPathFilesToTypecheckResult
LSPFileUpdates::fastPathFilesToTypecheck(const core::GlobalState &gs, const LSPConfiguration &config,
                                         const vector<shared_ptr<core::File>> &updatedFiles) {
    return fastPathFilesToTypecheck(gs, config, updatedFiles, EMPTY_CONST_MAP);
}

LSPFileUpdates::ComputeAffectedSetResult
LSPFileUpdates::computeAffectedSet(const core::GlobalState &prevGS, const LSPConfiguration &config,
                                   const vector<core::FileRef> &changedFiles,
                                   const vector<core::WithoutUniqueNameHash> &changedNames,
                                   const vector<core::ClassOrModuleRef> &changedSymbols) {
    Timer timeit(config.logger, "compute_affected_set");
    ComputeAffectedSetResult result;

    const size_t cap = AFFECTED_SET_CAP_MULTIPLIER * config.opts.lspMaxFilesOnFastPath;

    // The edited files themselves are always in the affected set.
    UnorderedSet<core::FileRef> affected;
    for (auto fref : changedFiles) {
        if (fref.exists()) {
            affected.insert(fref);
        }
    }

    // ---- Ancestor / mixin back-edges (blocker B2) --------------------------------------------
    // Build the reverse ancestry graph (parent -> direct children over the superClass edge AND
    // every mixin edge) and BFS from the shape-changed classes to their transitive subclasses /
    // mixin-users.
    //
    // We intentionally do NOT reuse getSubclassesSlow (lsp_helpers.cc): its memoization is
    // symbol-id-order dependent (it only recurses through superClass, checking mixins against
    // already-memoized ids) and so can miss a transitive include-through-a-module chain when the
    // module's id is greater than the user's. The containment obligation here requires an
    // order-independent, sound closure, which the explicit reverse-BFS below provides.
    const uint32_t nClasses = prevGS.classAndModulesUsed();
    vector<vector<core::ClassOrModuleRef>> reverseEdges(nClasses);
    for (uint32_t i = 1; i < nClasses; ++i) {
        auto klass = core::ClassOrModuleRef(prevGS, i);
        auto data = klass.data(prevGS);
        auto super = data->superClass();
        if (super.exists() && super.id() < nClasses) {
            reverseEdges[super.id()].push_back(klass);
        }
        for (auto mixin : data->mixins()) {
            if (mixin.exists() && mixin.id() < nClasses) {
                reverseEdges[mixin.id()].push_back(klass);
            }
        }
    }

    // ---- Constant-alias / re-export (dealias) back-edges -------------------------------------
    // A class alias (`AliasB = A`, a re-exported constant) is a static field whose resultType is an
    // AliasType — NOT a class edge — so neither the reverse ancestor BFS above nor the one-hop name
    // fan-out over A's own name reaches a file that references A ONLY through the alias: that file
    // writes the token `AliasB`, never `A`, and does not subclass A. But the resolver dealiases such
    // references before applying every name/resolve-phase check (type_syntax.cc: `maybeAliased.
    // dealias`, e.g. the generic-arity 5045 error), so any resolver-phase property of A propagates
    // to alias users invisibly. Build a reverse index target-class -> alias name hashes; when a
    // class in the affected closure is an alias target, fold the alias's own name into the fan-out
    // so files that reference it through the alias are caught. Alias chains (`C = B = A`) collapse
    // to their ultimate class target, so every link is indexed under A.
    //
    // We deliberately do NOT call Field::dealias here: it emits a diagnostic (and returns untyped)
    // on a >depthLimit cycle, whereas computeAffectedSet must stay purely read-only on prevGS. The
    // bounded follow below matches dealiasWithDefault's AliasType walk minus the error emission (a
    // chain that fails to bottom out at a class within the limit resolves to untyped in the real
    // resolve, so it can never gain a 5045 and folding it is unnecessary).
    UnorderedMap<uint32_t, vector<core::WithoutUniqueNameHash>> aliasNamesByTargetClass;
    auto dealiasToClass = [&prevGS](core::SymbolRef sym) -> core::ClassOrModuleRef {
        for (int hops = 0; hops < 42; ++hops) {
            const auto &rt = sym.resultType(prevGS);
            if (!core::isa_type<core::AliasType>(rt)) {
                return sym.isClassOrModule() ? sym.asClassOrModuleRef() : core::ClassOrModuleRef();
            }
            sym = core::cast_type_nonnull<core::AliasType>(rt).symbol;
        }
        return core::ClassOrModuleRef();
    };
    const uint32_t nFields = prevGS.fieldsUsed();
    for (uint32_t i = 1; i < nFields; ++i) {
        auto field = core::FieldRef(prevGS, i);
        auto data = field.dataAllowingNone(prevGS);
        if (!data->flags.isStaticField || !data->isClassAlias() || !data->name.exists()) {
            continue;
        }
        auto target = dealiasToClass(field);
        if (!target.exists() || target.id() >= nClasses) {
            continue;
        }
        auto nameHash = core::WithoutUniqueNameHash(prevGS, data->name);
        if (nameHash.isDefined()) {
            aliasNamesByTargetClass[target.id()].push_back(nameHash);
        }
    }

    // The fan-out name set: the caller's changed names plus the names of every class in the
    // ancestor closure, so files that merely *use* a subclass (and never name the edited class)
    // are reached by the name fan-out below.
    vector<core::WithoutUniqueNameHash> fanoutNames = changedNames;

    vector<bool> visited(nClasses, false);
    vector<core::ClassOrModuleRef> worklist;
    for (auto root : changedSymbols) {
        if (root.exists() && root.id() < nClasses && !visited[root.id()]) {
            visited[root.id()] = true;
            worklist.push_back(root);
        }
    }
    while (!worklist.empty()) {
        auto klass = worklist.back();
        worklist.pop_back();
        auto data = klass.data(prevGS);
        // Files that DEFINE this class (a reopened class has multiple locs / files).
        for (auto loc : data->locs()) {
            if (loc.file().exists()) {
                affected.insert(loc.file());
            }
        }
        // Its name feeds the fan-out so *users* of the subclass are caught.
        if (data->name.exists()) {
            auto nameHash = core::WithoutUniqueNameHash(prevGS, data->name);
            if (nameHash.isDefined()) {
                fanoutNames.push_back(nameHash);
            }
        }
        // Any alias / re-exported constant whose dealiased target is this class: its name feeds the
        // fan-out so files that reference the class ONLY through the alias are caught (the
        // re-exported-constant hole).
        auto aliasIt = aliasNamesByTargetClass.find(klass.id());
        if (aliasIt != aliasNamesByTargetClass.end()) {
            for (const auto &nh : aliasIt->second) {
                fanoutNames.push_back(nh);
            }
        }
        for (auto child : reverseEdges[klass.id()]) {
            if (!visited[child.id()]) {
                visited[child.id()] = true;
                worklist.push_back(child);
            }
        }
    }

    auto finalize = [&result](UnorderedSet<core::FileRef> &affected) {
        result.files.assign(affected.begin(), affected.end());
        fast_sort(result.files);
    };

    // The ancestor closure alone can already exceed the cap (e.g. a deep/wide subclass tree); a
    // caller reusing the prior resolved table must then take the full slow path.
    if (affected.size() > cap) {
        result.exceededCap = true;
        finalize(affected);
        return result;
    }

    // ---- One-hop name fan-out over the augmented name set -------------------------------------
    // Mirrors fastPathFilesToTypecheck's usages.nameHashes intersection, but over
    // (changedNames ∪ ancestor-closure names).
    if (fanoutNames.empty()) {
        finalize(affected);
        return result;
    }
    core::WithoutUniqueNameHash::sortAndDedupe(fanoutNames);

    size_t i = 0;
    // skip idx 0 (corresponds to the File that does not exist, so it contains nullptr)
    for (auto &oldFile : prevGS.getFiles().subspan(1)) {
        i++;
        auto ref = core::FileRef(i);
        if (oldFile == nullptr || oldFile->isPayload()) {
            continue;
        }
        if (affected.contains(ref)) {
            continue;
        }
        if (oldFile->getFileHash() == nullptr) {
            continue;
        }
        if (!intersects(fanoutNames, oldFile->getFileHash()->usages.nameHashes)) {
            continue;
        }
        affected.insert(ref);
        if (affected.size() > cap) {
            // Unbounded fan-out: a caller reusing the prior resolved table must take the full slow
            // path. Stop early (like fastPathFilesToTypecheck's short-circuit).
            result.exceededCap = true;
            finalize(affected);
            return result;
        }
    }

    finalize(affected);
    return result;
}

LSPFileUpdates::ComputeAffectedSetResult
LSPFileUpdates::computeAffectedSetForSlowPath(const core::GlobalState &prevGS, const LSPConfiguration &config,
                                              const LSPFileUpdates &updates) {
    ComputeAffectedSetResult result;

    // A new file introduces symbols not present in `prevGS`; the affected set cannot be bounded
    // against the previous resolved table, so signal the full-slow-path fallback (matches the
    // negative-control expectation in §8).
    if (updates.hasNewFiles) {
        result.exceededCap = true;
        return result;
    }

    // Derive the three inputs of computeAffectedSet from the edit.
    //
    // This runs on the typechecker thread before the slow-path GlobalState copy, so the edited
    // files' OLD hashes are still in `prevGS` at their FileRefs (evictedFiles is empty here — the
    // "typechecker thread" case documented on fastPathFilesToTypecheck).
    vector<core::FileRef> changedFiles;
    vector<core::WithoutUniqueNameHash> changedNames;
    UnorderedSet<core::FileRef> changedFileSet;

    ENFORCE(updates.updatedFileRefs.size() == updates.updatedFiles.size());
    for (size_t idx = 0; idx < updates.updatedFileRefs.size(); ++idx) {
        auto fref = updates.updatedFileRefs[idx];
        const auto &newFile = updates.updatedFiles[idx];
        if (!fref.exists() || newFile == nullptr) {
            continue;
        }
        changedFiles.push_back(fref);
        changedFileSet.insert(fref);

        const auto oldHash = fref.data(prevGS).getFileHash();
        const auto newHash = newFile->getFileHash();
        if (oldHash == nullptr || newHash == nullptr) {
            continue;
        }
        // Names of every symbol that changed in this edited file (same key the one-hop fan-out
        // uses). retypecheckableSymbolHashes are pre-sorted, so set_symmetric_difference works.
        absl::c_set_symmetric_difference(oldHash->localSymbolTableHashes.retypecheckableSymbolHashes,
                                         newHash->localSymbolTableHashes.retypecheckableSymbolHashes,
                                         NameHashOutputIterator(changedNames));
    }
    core::WithoutUniqueNameHash::sortAndDedupe(changedNames);

    // changedSymbols: every class/module with a definition loc in an edited file. This is a sound
    // over-approximation of "the classes whose shape changed" — on the slow path we know a file's
    // hierarchyHash changed but not which class, so every class it defines is a candidate root.
    //
    // Test hook (inert in production): SORBET_LSP_AFFECTED_SET_NO_ANCESTOR degrades this to the bare
    // one-hop name fan-out (empty roots) so the containment gate can prove that the ancestor closure
    // is load-bearing — the B2 cases (a subclass-using file that never names the edited class) go
    // uncontained without it. Used only by run_containment.rb --prove-bites.
    vector<core::ClassOrModuleRef> changedSymbols;
    const char *noAncestor = std::getenv("SORBET_LSP_AFFECTED_SET_NO_ANCESTOR");
    if (noAncestor == nullptr || noAncestor[0] == '\0') {
        const uint32_t nClasses = prevGS.classAndModulesUsed();
        for (uint32_t i = 1; i < nClasses; ++i) {
            auto klass = core::ClassOrModuleRef(prevGS, i);
            for (auto loc : klass.data(prevGS)->locs()) {
                if (changedFileSet.contains(loc.file())) {
                    changedSymbols.push_back(klass);
                    break;
                }
            }
        }
    }

    return computeAffectedSet(prevGS, config, changedFiles, changedNames, changedSymbols);
}

} // namespace sorbet::realmain::lsp
