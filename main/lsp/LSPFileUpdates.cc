#include "main/lsp/LSPFileUpdates.h"
#include "common/sort/sort.h"
#include "core/core.h"
#include <algorithm>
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

bool LSPFileUpdates::nameHashesIntersect(const vector<core::WithoutUniqueNameHash> &changed,
                                         const vector<core::WithoutUniqueNameHash> &used) {
    return intersects(changed, used);
}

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

// Depth bound for collectReferencedClasses. A resolved type is a shallow tree; this only guards
// against a pathological cycle reached through an AliasType -> static-field -> resultType hop.
constexpr int COLLECT_CLASSES_MAX_DEPTH = 32;

// Append every ClassOrModuleRef structurally referenced by `type` to `out` (bounded by `depth`).
//
// Used to fold alias-like static fields — `T.type_alias { A }` fields and enum-value / value-constant
// aliases (`V = SomeEnum::Value`) — back onto the class(es) whose resolved shape they depend on. A
// file that references an affected class ONLY through such a field writes the field's name, not the
// class's, so it is invisible to both the ancestor BFS (a static field is not a class edge) and the
// one-hop name fan-out; mapping the field to its referenced classes lets the alias-index fold reach
// it. Over-collecting is SOUND (it only widens the affected set); under-collecting is a containment
// miss, so every composite/proxy kind a type_alias or enum-value type can hold is covered.
void collectReferencedClasses(const core::GlobalState &gs, const core::TypePtr &type,
                              vector<core::ClassOrModuleRef> &out, int depth) {
    if (!type || depth <= 0) {
        return;
    }
    switch (type.tag()) {
        case core::TypePtr::Tag::ClassType:
            out.push_back(core::cast_type_nonnull<core::ClassType>(type).symbol);
            break;
        case core::TypePtr::Tag::AppliedType: {
            const auto &app = core::cast_type_nonnull<core::AppliedType>(type);
            out.push_back(app.klass);
            for (const auto &targ : app.targs) {
                collectReferencedClasses(gs, targ, out, depth - 1);
            }
            break;
        }
        case core::TypePtr::Tag::OrType: {
            const auto &o = core::cast_type_nonnull<core::OrType>(type);
            collectReferencedClasses(gs, o.left, out, depth - 1);
            collectReferencedClasses(gs, o.right, out, depth - 1);
            break;
        }
        case core::TypePtr::Tag::AndType: {
            const auto &a = core::cast_type_nonnull<core::AndType>(type);
            collectReferencedClasses(gs, a.left, out, depth - 1);
            collectReferencedClasses(gs, a.right, out, depth - 1);
            break;
        }
        case core::TypePtr::Tag::TupleType: {
            const auto &t = core::cast_type_nonnull<core::TupleType>(type);
            for (const auto &elem : t.elems) {
                collectReferencedClasses(gs, elem, out, depth - 1);
            }
            break;
        }
        case core::TypePtr::Tag::ShapeType: {
            const auto &s = core::cast_type_nonnull<core::ShapeType>(type);
            for (const auto &val : s.values) {
                collectReferencedClasses(gs, val, out, depth - 1);
            }
            break;
        }
        case core::TypePtr::Tag::MetaType: {
            const auto &m = core::cast_type_nonnull<core::MetaType>(type);
            collectReferencedClasses(gs, m.wrapped, out, depth - 1);
            break;
        }
        case core::TypePtr::Tag::AliasType: {
            auto sym = core::cast_type_nonnull<core::AliasType>(type).symbol;
            if (!sym.exists()) {
                break;
            }
            if (sym.isClassOrModule()) {
                out.push_back(sym.asClassOrModuleRef());
            } else if (sym.isFieldOrStaticField()) {
                collectReferencedClasses(gs, sym.resultType(gs), out, depth - 1);
            }
            break;
        }
        default:
            // A literal type (`:sym`, `"str"`, `1`) is a proxy over its class (Symbol/String/…):
            // fold that class so the over-approximation stays airtight even for a literal-typed
            // position. Type variables / self types / unresolved / untyped carry no concrete
            // reopened-hierarchy class, so they contribute nothing.
            if (core::is_proxy_type(type)) {
                collectReferencedClasses(gs, type.underlying(gs), out, depth - 1);
            }
            break;
    }
}

// Hop bound for followAliasChain; guards against an AliasType -> static-field -> AliasType cycle.
constexpr int FOLLOW_ALIAS_MAX_HOPS = 42;

// Follow an AliasType chain to the first non-AliasType symbol (a class, or a static field for an
// enum-value / value-constant alias). Returns a non-existent ref on a cycle (hop limit exceeded).
//
// We deliberately do NOT call Field::dealias: it emits a diagnostic (and returns untyped) on a
// >depthLimit cycle, whereas this pass must stay purely read-only on prevGS. The bounded follow
// matches dealiasWithDefault's AliasType walk minus the error emission (a chain that fails to
// bottom out within the limit resolves to untyped in the real resolve, so it can never gain a
// resolve-phase error and mapping it is unnecessary).
core::SymbolRef followAliasChain(const core::GlobalState &gs, core::SymbolRef sym) {
    for (int hops = 0; hops < FOLLOW_ALIAS_MAX_HOPS; ++hops) {
        if (!sym.exists()) {
            return core::SymbolRef();
        }
        const auto &rt = sym.resultType(gs);
        if (!core::isa_type<core::AliasType>(rt)) {
            return sym;
        }
        sym = core::cast_type_nonnull<core::AliasType>(rt).symbol;
    }
    return core::SymbolRef();
}

// Reverse-alias index over prevGS: target-class id -> the last-component name hashes of the
// static-field aliases whose referent depends on that class's resolved shape.
//
// A file that references a class ONLY through such an alias writes the alias's token, not the
// class's, so it is invisible to BOTH the ancestor BFS (a static field is not a class edge) and
// the one-hop name fan-out. The PROVABLY-COMPLETE-OR-CAP design does not try to fold every alias
// shape back into the fan-out (that was the whack-a-mole this rewrite abandons); instead the KEYS
// of this index name the classes whose reverse dependency escapes {name-mention ∪ ancestor
// closure}, and the callers CAP whenever an affected/mentioned class is one. Three alias shapes
// are indexed:
//   1. class alias / re-export (`AliasB = A`, `module M; X = A; end`): a static field whose
//      resultType is an AliasType; index under the ultimate class target, following chains
//      (`C = B = A`).
//   2. enum-value / value-constant alias (`V = SomeEnum::Value`): an AliasType chain bottoming out
//      at a static field; index under the class(es) that field's resultType represents (the enum's
//      per-value singleton subclass) AND under the field's owning class (the enum itself).
//   3. type alias (`T = T.type_alias { A }`, isStaticFieldTypeAlias): resultType is the aliased
//      type; index under every class the aliased type references.
// Over-collecting a target is SOUND (a superfluous cap only costs speed); under-collecting would
// let an alias user slip the cap, so every composite/proxy kind the resultType can hold is walked.
// The value carried (the alias name hashes) lets `computeAffectedSetForSlowPath` also fold aliases
// of sealed classes into its cross-file sealed-mention check.
UnorderedMap<uint32_t, vector<core::WithoutUniqueNameHash>> buildAliasTargetIndex(const core::GlobalState &prevGS) {
    UnorderedMap<uint32_t, vector<core::WithoutUniqueNameHash>> aliasNamesByTargetClass;
    const uint32_t nClasses = prevGS.classAndModulesUsed();
    const uint32_t nFields = prevGS.fieldsUsed();
    vector<core::ClassOrModuleRef> aliasTargets; // reused scratch
    for (uint32_t i = 1; i < nFields; ++i) {
        auto field = core::FieldRef(prevGS, i);
        auto data = field.dataAllowingNone(prevGS);
        if (!data->flags.isStaticField || !data->name.exists()) {
            continue;
        }
        auto nameHash = core::WithoutUniqueNameHash(prevGS, data->name);
        if (!nameHash.isDefined()) {
            continue;
        }

        aliasTargets.clear();
        if (data->isClassAlias()) {
            // Cases (1) and (2): resultType is an AliasType. Follow the chain to its landing symbol.
            auto landing = followAliasChain(prevGS, field);
            if (landing.exists()) {
                if (landing.isClassOrModule()) {
                    aliasTargets.push_back(landing.asClassOrModuleRef()); // (1) class alias
                } else if (landing.isFieldOrStaticField()) {
                    // (2) value-constant / enum-value alias: connect to the class(es) the aliased
                    // value's type represents, plus the class that owns the value.
                    collectReferencedClasses(prevGS, landing.resultType(prevGS), aliasTargets,
                                             COLLECT_CLASSES_MAX_DEPTH);
                    auto owner = landing.owner(prevGS);
                    if (owner.isClassOrModule()) {
                        aliasTargets.push_back(owner.asClassOrModuleRef());
                    }
                }
            }
        } else if (data->flags.isStaticFieldTypeAlias) {
            // (3) type alias: resultType is the aliased type itself.
            collectReferencedClasses(prevGS, data->resultType, aliasTargets, COLLECT_CLASSES_MAX_DEPTH);
        } else {
            continue; // ordinary static field: no alias edge.
        }

        for (auto target : aliasTargets) {
            if (target.exists() && target.id() < nClasses) {
                aliasNamesByTargetClass[target.id()].push_back(nameHash);
            }
        }
    }
    return aliasNamesByTargetClass;
}

// A "dangling binder" is a prevGS construct whose resolution can FLIP when a definition-changing
// edit adds or reopens a class: (a) a class with an unresolved superclass or mixin (the
// StubSuperClass / StubMixin / StubModule sentinels the resolver leaves for an unresolvable
// ancestor), or (b) a static-field class-alias / type-alias whose target dealiases to the
// unresolved-constant stub (StubModule).
//
// Why this must CAP (the eighth hole, found by adversarial probing): the binding edge (binder ->
// the newly-added class) does NOT exist in prevGS, so neither the reverse-ancestry closure nor the
// alias index — both built on prevGS — can traverse it. A file that references the binder
// INDIRECTLY (names the dangling subclass or alias, never the newly-bound class) is therefore NOT
// in {name-mention ∪ ancestor closure}, yet its name/resolve diagnostics change (e.g. a dangling
// `Alias = C` binding to a newly-added generic `C` makes `x: Alias` gain the 5045
// generic-without-type-args error). We cannot bound that indirection from prevGS, so we cap. This
// is intentionally a WORKSPACE-level guard (any dangling binder -> cap every definition-changing
// edit): in a workspace with no unresolved-ancestor/alias errors it never fires, and the canonical
// safe edit (a fresh leaf referenced DIRECTLY, whose only dangling references are ordinary
// expression sends, not ancestors/aliases) has no dangling binder and stays bounded. Precise
// name-matched dangling resolution would need a persisted reverse-dependency graph (Phase 4).
bool hasDanglingBinder(const core::GlobalState &prevGS) {
    const uint32_t nClasses = prevGS.classAndModulesUsed();
    for (uint32_t i = 1; i < nClasses; ++i) {
        auto klass = core::ClassOrModuleRef(prevGS, i);
        auto data = klass.data(prevGS);
        // An unresolved ancestor is left as one of the stub sentinels (StubSuperClass/StubMixin for
        // an unresolvable super/include, or the generic StubModule for an unresolvable constant).
        auto super = data->superClass();
        if (super == core::Symbols::StubSuperClass() || super == core::Symbols::StubModule()) {
            return true;
        }
        for (auto mixin : data->mixins()) {
            if (mixin == core::Symbols::StubMixin() || mixin == core::Symbols::StubModule()) {
                return true;
            }
        }
    }
    const uint32_t nFields = prevGS.fieldsUsed();
    vector<core::ClassOrModuleRef> refs; // reused scratch
    for (uint32_t i = 1; i < nFields; ++i) {
        auto field = core::FieldRef(prevGS, i);
        auto fdata = field.dataAllowingNone(prevGS);
        if (!fdata->flags.isStaticField) {
            continue;
        }
        if (fdata->isClassAlias()) {
            auto landing = followAliasChain(prevGS, field);
            if (landing.isClassOrModule() && landing.asClassOrModuleRef() == core::Symbols::StubModule()) {
                return true;
            }
        } else if (fdata->flags.isStaticFieldTypeAlias) {
            refs.clear();
            collectReferencedClasses(prevGS, fdata->resultType, refs, COLLECT_CLASSES_MAX_DEPTH);
            for (auto r : refs) {
                if (r == core::Symbols::StubModule()) {
                    return true;
                }
            }
        }
    }
    return false;
}

// True iff one of the edited files DEFINES a static-field class alias (`AliasA = A`,
// `module M; Y = A; end`, `Z = SomeClass::SLOT`) — a static field whose resultType is an AliasType.
//
// Why this must CAP (the class-alias re-point family — survivors found by adversarial probing):
// re-resolving the file that defines the alias can silently RE-POINT its target — either the RHS text
// changed (`X = A` -> `X = B`) or a bare-constant RHS now resolves through a changed ancestor chain
// (`X = SLOT` where the enclosing class's superclass flipped in the same edit). Class aliases are
// DELIBERATELY excluded from retypecheckableSymbolHashes (GlobalState::hash: they feed only
// classAliasHash/hierarchyHash, never the per-name map), so a re-point contributes NOTHING to
// changedNames and roots NEITHER the old nor the new target. The ancestor closure and the H1
// alias-target index — both keyed on the prevGS target — therefore never traverse the changed edge,
// so a file that references the alias ONLY through its token escapes {name-mention ∪ ancestor closure}
// even though its name/resolve diagnostics change (re-point to an abstract module -> 5023, to a
// generic class -> 5045, to a plain module superclass -> 5067). We cannot bound that from prevGS, so
// cap. (The canonical safe edit — a fresh leaf class referenced directly — defines no class alias, so
// it stays bounded.) Precise name-matched alias-user resolution would need a persisted
// reverse-dependency graph (Phase 4).
bool changedFileDefinesClassAlias(const core::GlobalState &prevGS, const vector<core::FileRef> &changedFiles) {
    if (changedFiles.empty()) {
        return false;
    }
    UnorderedSet<core::FileRef> changed(changedFiles.begin(), changedFiles.end());
    const uint32_t nFields = prevGS.fieldsUsed();
    for (uint32_t i = 1; i < nFields; ++i) {
        auto field = core::FieldRef(prevGS, i);
        auto data = field.dataAllowingNone(prevGS);
        if (!data->flags.isStaticField || !data->isClassAlias()) {
            continue;
        }
        for (auto loc : data->locs()) {
            if (loc.file().exists() && changed.contains(loc.file())) {
                return true;
            }
        }
    }
    return false;
}

// True iff `klass` is a payload (Sorbet-shipped) class/module: it has a definition loc in a payload
// file. We check ALL locs (not just the primary) so that core roots reopened across payload rbis —
// Object/BasicObject/Module/… — register as payload even if their first, synthetic loc is not.
//
// Two uses: (a) scoping the sealed/abstract cross-file guard (H2) to USER bases — a user edit cannot
// soundly re-shape a payload sealed/abstract class, and payload abstract modules (e.g. T::Sig) are
// mentioned pervasively; (b) the user-ancestor guard (predicate (3)) — a payload ancestor is present
// in the per-file hashing GlobalState (which loads the payload), so a swap involving it is visible in
// the class's own retypecheckable entry and caught by predicate (2); only USER ancestors stub out.
bool classIsPayload(const core::GlobalState &prevGS, core::ClassOrModuleRef klass) {
    for (auto loc : klass.data(prevGS)->locs()) {
        if (loc.file().exists() && loc.file().data(prevGS).isPayload()) {
            return true;
        }
    }
    return false;
}

// True iff `klass` is `<root>` or a class in `<root>`'s singleton tower (T.class_of(<root>),
// T.class_of(T.class_of(<root>)), …). Adding ANY top-level class mutates the member-name list of
// every scope in this tower (the instance owner `<root>` gains the class; each singleton level gains
// the class's corresponding singleton), so they ALL enter changedNames on a top-level add — the
// benign owner-gained-a-member case. None can be reopened by user source to change its own shape, so
// excluding them from predicates (2)/(3) is sound. A USER owner scope (e.g. a module a class is nested
// under, or `T.class_of(C)` for an `extend`-target C) is NOT in this tower and still caps — so a
// genuine reopen/shadow/extend is never hidden.
bool isRootTowerScope(const core::GlobalState &prevGS, core::ClassOrModuleRef klass) {
    for (int i = 0; i < 16 && klass.exists(); ++i) {
        if (klass == core::Symbols::root()) {
            return true;
        }
        auto attached = klass.data(prevGS)->attachedClass(prevGS);
        if (!attached.exists()) {
            return false; // reached a non-singleton that is not <root>
        }
        klass = attached; // ascend the singleton tower toward its attached instance class
    }
    return false;
}

// True iff `klass` has a USER (non-payload) direct ancestor: a non-payload superclass, a non-payload
// mixin (include/prepend), or a non-payload mixin on its singleton class (extend). See predicate (3):
// a user ancestor resolves to a shared stub in the per-file hashing GlobalState, so an edit can swap
// one user ancestor for another without moving the class's own retypecheckable entry, escaping (2).
// Only a class that ALREADY has a user ancestor is exposed to that swap, so this is the cap key.
bool classHasUserAncestor(const core::GlobalState &prevGS, core::ClassOrModuleRef klass) {
    auto isUser = [&prevGS](core::ClassOrModuleRef c) { return c.exists() && !classIsPayload(prevGS, c); };
    auto data = klass.data(prevGS);
    if (isUser(data->superClass())) {
        return true;
    }
    for (auto mixin : data->mixins()) {
        if (isUser(mixin)) {
            return true;
        }
    }
    auto singleton = data->lookupSingletonClass(prevGS);
    if (singleton.exists()) {
        for (auto mixin : singleton.data(prevGS)->mixins()) {
            if (isUser(mixin)) {
                return true;
            }
        }
    }
    return false;
}

// ---- THE WHITELIST PREDICATE (inverted, sound-by-default core) -------------------------------
// Returns true ONLY when the edit's hierarchyHash change is PROVABLY explained entirely by NET-NEW
// leaf definitions — i.e. it is purely additive and reopens/modifies/deletes NOTHING that existed
// in prevGS. Conditions (a)/(e-alias) of the SAFE CLASS (see the header); (b) sealed/abstract-derive
// and (e-dangling) H3 are the caller's separate guards, and (c)/(d) are automatic for net-new
// symbols.
//
//   (1) CLASS-ALIAS FINGERPRINT UNCHANGED per edited file. Class-alias static fields are DELIBERATELY
//       excluded from retypecheckableSymbolHashes (they feed only classAliasHash/hierarchyHash), so a
//       class-alias add / removal / silent re-point is invisible to changedNames; require
//       classAliasHash to be unchanged to catch it (the alias half of the SAFE CLASS (e)). This also
//       caps a parse failure (an invalid-parse FileHash carries the sentinel classAliasHash, which a
//       valid file never has).
//   (2) NO EXISTING CLASS REOPENED / SHADOWED. No prevGS class/module's (constant-kind) name hash
//       may appear in the symmetric-difference `changedNames`. A net-new class's constant name is
//       absent from prevGS's symbol table entirely; a reopen (same- or cross-file) or a shape change
//       to an existing class C changes C's own retypecheckable entry (ClassOrModule::hash mixes in
//       superClass, mixins, type_members, flags and owner — verified), so C's name enters
//       changedNames; a class DELETION leaves C in prevGS while dropping its entry from the new file
//       (also enters changedNames); and a net-new name that SHADOWS an existing class shares its
//       last-component hash — all cap. (WithoutUniqueNameHash is name-kind-sensitive, so a changed
//       *method* name — e.g. a common method like `value` shared with an ambient symbol — never
//       collides with a class name; only constant/class names collide. This is why (2), not a
//       retypecheckableSymbolHashes subset, is the right test: the per-file table aggregates by name
//       over the ambient symbol set, so adding a net-new method whose name pre-exists elsewhere
//       perturbs that name's aggregate — a genuine net-new leaf would fail a naive subset check.)
//   (3) NO EXISTING EDITED-FILE CLASS HAS A USER (non-payload) ANCESTOR. Ancestor tokens to USER
//       classes resolve to a shared stub in the per-file hashing GlobalState, so swapping one user
//       ancestor for another (`< UserA` -> `< UserB`, or `include UserM1` -> `include UserM2`) leaves
//       the class's own retypecheckable entry byte-identical and escapes (2) — only the synthetic
//       `<unresolved-ancestors>` method (a name shared across ALL classes, so unattributable) moves.
//       Such a swap is only possible for a class that ALREADY has a user ancestor, so we cap when any
//       existing class defined in an edited file (or its singleton, for `extend`) has a non-payload
//       superclass/mixin. (A payload-only ancestry — e.g. `< Object` + `extend T::Sig` — cannot be
//       user-swapped: swapping in a user ancestor moves it payload->stub, which (2) catches.)
//
// Soundness of the resulting bound: with (1)+(2)+(3), the ONLY files whose name/resolve diagnostics
// can change are those that directly reference a net-new name (a previously-unresolved reference that
// now resolves, or a reference whose last-component now resolves to the net-new symbol) — every such
// file records that name in usages.nameHashes and so is reached by the one-hop fan-out over
// changedNames. Nothing pre-existing can reach a net-new symbol through indirection because nothing
// existed to alias/subclass/match-on/dangle-bind it.
bool provablySafeAdditive(const core::GlobalState &prevGS, const LSPFileUpdates &updates,
                          const vector<core::WithoutUniqueNameHash> &changedNames,
                          const UnorderedSet<core::FileRef> &changedFileSet) {
    ENFORCE(updates.updatedFileRefs.size() == updates.updatedFiles.size());
    if (updates.updatedFileRefs.empty()) {
        // No files to inspect => cannot positively prove anything is safe.
        return false;
    }

    // (1) class-alias fingerprint unchanged per edited file.
    for (size_t idx = 0; idx < updates.updatedFileRefs.size(); ++idx) {
        auto fref = updates.updatedFileRefs[idx];
        const auto &newFile = updates.updatedFiles[idx];
        if (!fref.exists() || newFile == nullptr) {
            return false;
        }
        const auto &oldHash = fref.data(prevGS).getFileHash();
        const auto &newHash = newFile->getFileHash();
        if (oldHash == nullptr || newHash == nullptr) {
            return false;
        }
        if (oldHash->localSymbolTableHashes.classAliasHash != newHash->localSymbolTableHashes.classAliasHash) {
            return false;
        }
    }

    // (2) no existing class/module reopened, deleted, or shadowed; AND (3) no existing edited-file
    // class has a user ancestor (the local-hash-blind user-ancestor swap). Both iterate prevGS
    // classes once.
    const uint32_t nClasses = prevGS.classAndModulesUsed();
    for (uint32_t i = 1; i < nClasses; ++i) {
        auto klass = core::ClassOrModuleRef(prevGS, i);
        // Skip `<root>`'s singleton tower: a top-level add benignly perturbs every scope in it (see
        // isRootTowerScope). A genuine reopen/shadow/extend of a USER class always also puts a
        // non-root-tower class in changedNames, so this exclusion hides no hazard. (Adds nested under
        // a USER module still cap: that module's own entry moves, indistinguishable from a reopen — a
        // sound over-cap.)
        if (isRootTowerScope(prevGS, klass)) {
            continue;
        }
        auto data = klass.data(prevGS);

        // (2) reopen/delete/shadow of an existing class.
        if (!changedNames.empty() && data->name.exists()) {
            auto nameHash = core::WithoutUniqueNameHash(prevGS, data->name);
            if (nameHash.isDefined() && std::binary_search(changedNames.begin(), changedNames.end(), nameHash)) {
                return false;
            }
        }

        // (3) existing class defined in an edited file with a user (non-payload) ancestor.
        bool definedInEdit = false;
        for (auto loc : data->locs()) {
            if (loc.file().exists() && changedFileSet.contains(loc.file())) {
                definedInEdit = true;
                break;
            }
        }
        if (definedInEdit && classHasUserAncestor(prevGS, klass)) {
            return false;
        }
    }

    return true;
}

} // namespace

LSPFileUpdates::FastPathFilesToTypecheckResult
LSPFileUpdates::fastPathFilesToTypecheck(const core::GlobalState &gs, const LSPConfiguration &config,
                                         const vector<shared_ptr<core::File>> &updatedFiles) {
    return fastPathFilesToTypecheck(gs, config, updatedFiles, EMPTY_CONST_MAP);
}

LSPFileUpdates::ComputeAffectedSetResult LSPFileUpdates::computeAffectedSet(
    const core::GlobalState &prevGS, const LSPConfiguration &config, const vector<core::FileRef> &changedFiles,
    const vector<core::WithoutUniqueNameHash> &changedNames, const vector<core::ClassOrModuleRef> &changedSymbols) {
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

    auto finalize = [&result](UnorderedSet<core::FileRef> &affected) {
        result.files.assign(affected.begin(), affected.end());
        fast_sort(result.files);
    };

    // ---- CAP TRIGGER (H3): dangling binder in the workspace ----------------------------------
    // If any unresolved ancestor/alias exists in prevGS, a definition-changing edit may newly bind
    // it to an added/reopened class along an edge that does not exist in prevGS (so the closure and
    // alias index cannot see it), flipping resolution in files that reference the binder only
    // indirectly. We cannot bound that, so cap. (No-op in a workspace with no such errors.)
    if (hasDanglingBinder(prevGS)) {
        result.exceededCap = true;
        finalize(affected);
        return result;
    }

    // ---- CAP TRIGGER (H4): an edited file DEFINES a class alias --------------------------------
    // A static-field class alias whose definition is in an edited file may be silently RE-POINTED by
    // re-resolving that file, along an edge invisible to changedNames (class aliases are excluded from
    // retypecheckableSymbolHashes) and unrooted (neither old nor new target enters the closure). Files
    // that reference the alias only through its token would then slip {name-mention ∪ ancestor
    // closure}, so the bounded set cannot be proven complete -> cap. (No-op unless an edited file
    // actually defines a class alias; the canonical safe edit does not.)
    if (changedFileDefinesClassAlias(prevGS, changedFiles)) {
        result.exceededCap = true;
        finalize(affected);
        return result;
    }

    // ---- Ancestor / mixin back-edges (the sound closure that ENLARGES the safe class) ---------
    // Build the reverse ancestry graph (parent -> direct children over the superClass edge AND
    // every mixin edge) so a BFS from the shape-changed classes reaches their transitive
    // subclasses / mixin-users. Pulling in those files (and folding their names into the one-hop
    // fan-out) is what makes a plain subclass-add/reopen provably complete without indirection.
    //
    // We intentionally do NOT reuse getSubclassesSlow (lsp_helpers.cc): its memoization is
    // symbol-id-order dependent (it only recurses through superClass, checking mixins against
    // already-memoized ids) and so can miss a transitive include-through-a-module chain when the
    // module's id is greater than the user's. The completeness obligation here requires an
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

    // ---- Reverse-alias index (the CAP DETECTOR H1, not a fold) --------------------------------
    // The KEYS name the classes whose reverse dependency escapes {name-mention ∪ ancestor closure}
    // because some file references them ONLY through a static-field alias's token. We do not fold
    // (that was the whack-a-mole this rewrite abandons); instead, when the affected closure touches
    // an alias target, we cannot prove the bounded set complete, so we CAP.
    const auto aliasNamesByTargetClass = buildAliasTargetIndex(prevGS);

    // ---- Ancestor/subclass closure BFS from the changed classes -------------------------------
    // The fan-out name set = the caller's changed names plus the names of every class in the
    // closure, so files that merely *use* a subclass (and never name the edited class) are reached
    // by the name fan-out below.
    vector<core::WithoutUniqueNameHash> fanoutNames = changedNames;

    vector<bool> visited(nClasses, false);
    vector<core::ClassOrModuleRef> worklist;
    for (auto root : changedSymbols) {
        if (root.exists() && root.id() < nClasses && !visited[root.id()]) {
            visited[root.id()] = true;
            worklist.push_back(root);
        }
    }
    bool aliasIndirection = false;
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
        // CAP TRIGGER (H1): this changed/closure class is the target of some static-field alias, so
        // a file may depend on its resolved shape while naming only the alias — outside the
        // {name-mention ∪ ancestor-closure} fan-out. The bounded set cannot be proven complete.
        if (aliasNamesByTargetClass.contains(klass.id())) {
            aliasIndirection = true;
        }
        for (auto child : reverseEdges[klass.id()]) {
            if (!visited[child.id()]) {
                visited[child.id()] = true;
                worklist.push_back(child);
            }
        }
    }

    // H1: any alias indirection into the affected closure -> fall back to the full slow path.
    if (aliasIndirection) {
        result.exceededCap = true;
        finalize(affected);
        return result;
    }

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

LSPFileUpdates::ComputeAffectedSetResult LSPFileUpdates::computeAffectedSetForSlowPath(const core::GlobalState &prevGS,
                                                                                       const LSPConfiguration &config,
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

    // ---- THE WHITELIST GATE: cap unless PROVABLY a net-new leaf addition ----------------------
    // This is the inversion. The default is to CAP; we return a bounded set only if the edit is
    // positively proven to be purely additive (adds net-new symbols, reopens/modifies/deletes
    // nothing that existed in prevGS). Any edit that fails this proof — including an unenumerated
    // hazard shape — caps here, before the fan-out is even built. `provablySafeAdditive` covers
    // SAFE-CLASS condition (a) [no existing class reopened/deleted/shadowed + no user-ancestor swap]
    // and the alias half of (e) [classAliasHash stable]. The remaining guards (b) sealed/abstract-
    // derive, (e) H3/H4, (d) H1 run below / inside the builder. See the header for the full argument.
    if (!provablySafeAdditive(prevGS, updates, changedNames, changedFileSet)) {
        result.exceededCap = true;
        return result;
    }

    // ---- CAP TRIGGER (H2): sealed/abstract exhaustiveness / hierarchy across files ------------
    // SAFE-CLASS condition (b): a net-new leaf must NOT derive from a sealed or abstract class.
    //
    // A sealed class's exhaustiveness diagnostics depend on its COMPLETE subclass set — a non-local
    // property. Adding a subclass of a sealed class S changes the diagnostics of every file that
    // exhaustively matches on S; such a matcher names S (never the new subclass), so the
    // {name-mention ∪ ancestor-closure} fan-out reaches it ONLY IF S is itself in the fan-out. S is
    // in the fan-out iff S is defined in an edited file (then S is a fan-out root, so matchers naming
    // S are reached — and matchers naming S through an alias are caught by the alias cap H1). If S is
    // defined ENTIRELY OUTSIDE the edited files (the cross-file subclass-add hole — the newhole
    // sealed_crossfile corpus) then S is not in the fan-out and we CAP. Abstract bases are folded in
    // for the same reason (a net-new concrete subclass of an abstract class can shift abstract-method
    // resolution/override checking in files that name the base, not the new subclass).
    //
    // To make a net-new class derive from S an edited file must name S or an alias of S; so we cap
    // when any edited file's (old ∪ new) source-name usages mention a sealed/abstract class — or an
    // alias of one — not itself defined in an edited file. The guard is scoped to non-payload (user)
    // bases: a user edit cannot soundly add a subclass to a payload sealed/abstract class in a way
    // that changes another file's name/resolve diagnostics, and payload abstract modules (e.g.
    // T::Sig) are mentioned pervasively. "Defined in an edited file" is a loc scan, INDEPENDENT of
    // the SORBET_LSP_AFFECTED_SET_NO_ANCESTOR test hook, so the same-file cases still BITE with the
    // closure off.
    {
        const uint32_t nClasses = prevGS.classAndModulesUsed();
        const auto aliasNamesByTargetClass = buildAliasTargetIndex(prevGS);
        UnorderedSet<core::WithoutUniqueNameHash> sealedMentionNames;
        for (uint32_t i = 1; i < nClasses; ++i) {
            auto klass = core::ClassOrModuleRef(prevGS, i);
            auto data = klass.data(prevGS);
            if (!data->flags.isSealed && !data->flags.isAbstract) {
                continue;
            }
            if (classIsPayload(prevGS, klass)) {
                continue; // user edits cannot soundly re-shape a payload sealed/abstract base.
            }
            bool definedInEdit = false;
            for (auto loc : data->locs()) {
                if (changedFileSet.contains(loc.file())) {
                    definedInEdit = true;
                    break;
                }
            }
            if (definedInEdit) {
                continue; // S is a fan-out root -> its matchers are reached (or alias-capped by H1).
            }
            if (data->name.exists()) {
                auto nh = core::WithoutUniqueNameHash(prevGS, data->name);
                if (nh.isDefined()) {
                    sealedMentionNames.insert(nh);
                }
            }
            // An `include SAlias` / `X < SAlias` reaches S through an alias's token, not S's own —
            // fold the alias names of sealed targets too so that path is caught.
            auto aliasIt = aliasNamesByTargetClass.find(klass.id());
            if (aliasIt != aliasNamesByTargetClass.end()) {
                for (const auto &nh : aliasIt->second) {
                    sealedMentionNames.insert(nh);
                }
            }
        }
        if (!sealedMentionNames.empty()) {
            auto mentionsSealed = [&sealedMentionNames](const shared_ptr<const core::FileHash> &h) {
                if (h == nullptr) {
                    return false;
                }
                for (const auto &nh : h->usages.nameHashes) {
                    if (sealedMentionNames.contains(nh)) {
                        return true;
                    }
                }
                return false;
            };
            for (size_t idx = 0; idx < updates.updatedFileRefs.size(); ++idx) {
                auto fref = updates.updatedFileRefs[idx];
                const auto &newFile = updates.updatedFiles[idx];
                if (!fref.exists()) {
                    continue;
                }
                if (mentionsSealed(fref.data(prevGS).getFileHash()) ||
                    (newFile != nullptr && mentionsSealed(newFile->getFileHash()))) {
                    result.exceededCap = true;
                    return result;
                }
            }
        }
    }

    // changedSymbols: every class/module with a definition loc in an edited file. This is a sound
    // over-approximation of "the classes whose shape changed" — on the slow path we know a file's
    // hierarchyHash changed but not which class, so every class it defines is a candidate root.
    //
    // Test hook (inert in production): SORBET_LSP_AFFECTED_SET_NO_ANCESTOR degrades this to the bare
    // one-hop name fan-out (empty roots) so the containment gate can prove that the ancestor closure
    // is load-bearing — the B2 cases (a subclass-using file that never names the edited class) go
    // uncontained without it. Used only by run_containment.rb --prove-bites.
    //
    // A class is a root if EITHER (a) it has a definition loc in an edited file, OR (b) its name is
    // in changedNames. Case (b) catches a class REOPENED in a file that, in prevGS, held no loc for
    // it — e.g. `class RT_A` first defined in def_a1.rb and reopened in the edited def_a2.rb to add
    // a type_member. Such a class is not found by the loc scan (its prevGS locs predate the edit),
    // but its name+shape enters changedNames via the retypecheckableSymbolHashes symmetric
    // difference, so we root it by name. Rooting it makes the ancestor BFS and the alias cap H1
    // fire for it (its subclasses drive the closure; a re-export of it would otherwise silently
    // dodge the cap). Over-rooting (a class that merely shares a name with a changed method/field)
    // is a sound over-approximation.
    vector<core::ClassOrModuleRef> changedSymbols;
    const char *noAncestor = std::getenv("SORBET_LSP_AFFECTED_SET_NO_ANCESTOR");
    if (noAncestor == nullptr || noAncestor[0] == '\0') {
        const uint32_t nClasses = prevGS.classAndModulesUsed();
        for (uint32_t i = 1; i < nClasses; ++i) {
            auto klass = core::ClassOrModuleRef(prevGS, i);
            auto data = klass.data(prevGS);
            bool rooted = false;
            for (auto loc : data->locs()) {
                if (changedFileSet.contains(loc.file())) {
                    rooted = true;
                    break;
                }
            }
            if (!rooted && !changedNames.empty() && data->name.exists()) {
                auto nameHash = core::WithoutUniqueNameHash(prevGS, data->name);
                if (nameHash.isDefined() && std::binary_search(changedNames.begin(), changedNames.end(), nameHash)) {
                    rooted = true;
                }
            }
            if (rooted) {
                changedSymbols.push_back(klass);
            }
        }
    }

    return computeAffectedSet(prevGS, config, changedFiles, changedNames, changedSymbols);
}

} // namespace sorbet::realmain::lsp
