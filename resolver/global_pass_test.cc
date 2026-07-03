#include "doctest/doctest.h"
// has to go first as it violates our requirements

#include "core/ErrorQueue.h"
#include "core/GlobalState.h"
#include "core/NullFlusher.h"
#include "core/Unfreeze.h"
#include "core/core.h"
#include "resolver/resolver.h"
#include "spdlog/sinks/null_sink.h"
#include "spdlog/spdlog.h"

using namespace std;

namespace sorbet::resolver::test {

namespace {
auto nullSink = make_shared<spdlog::sinks::null_sink_mt>();
auto testLogger = make_shared<spdlog::logger>("global_pass_test", nullSink);

// ---- Phase 3 (dossier 01, §6, blocker B1): subset-scoped finalizeAncestors + computeLinearization.
//
// The differential these tests run is:
//   full pass on the POST-edit hierarchy   ==   (V1 fully resolved) + (edit) + (subset recompute)
// for every class's *linearization vector* (its `mixins()` after `computeClassLinearization`).
//
// The synthetic hierarchy (a class/module graph is exactly what `resolveConstants` hands to
// `finalizeAncestors`/`computeLinearization`, so building the symbols directly is faithful to those
// two passes; only the earlier parse/name/resolveConstants steps are elided):
//
//   module P3N                                   (never edited)
//   module P3M   { include P3N (V2 only) }       (the edited module)
//   class  P3A < Object { include P3M }          (mixin-user of P3M)
//   class  P3D < Object { include P3M }          (mixin-user of P3M)
//   class  P3B < P3A                              (subclass; its own mixins() stay [])
//   class  P3U < Object                           (unrelated)
//
// The edit is "P3M gains `include P3N`". A full linearization then rewrites the linearization vectors
// of every class that includes P3M:
//   P3M []->[P3N],  P3A [P3M]->[P3M,P3N],  P3D [P3M]->[P3M,P3N].
// P3B's own mixins() stay [] (it inherits P3N lazily through its superclass chain); P3U stays [].
//
// So the affected *class* closure of this edit is {P3M, P3A, P3D} -- the edited module plus its
// transitive mixin-users, which is exactly what the Phase-2 ancestor/mixin back-edge closure yields
// (P3A/P3D are pulled in because they `include P3M`). P3N is an ancestor `computeClassLinearization`
// reaches by recursion.

struct Hierarchy {
    unique_ptr<core::GlobalState> gs;
    core::ClassOrModuleRef N, M, A, D, B, U;
};

Hierarchy build(bool includeNinM) {
    Hierarchy h;
    auto errorQueue = make_shared<core::ErrorQueue>(*testLogger, *testLogger, make_shared<core::NullFlusher>());
    h.gs = make_unique<core::GlobalState>(errorQueue);
    h.gs->initEmpty();
    auto &gs = *h.gs;

    core::UnfreezeNameTable nt(gs);
    core::UnfreezeSymbolTable st(gs);

    h.N = gs.enterClassSymbol(core::Loc::none(), core::Symbols::root(), gs.enterNameConstant("P3N"));
    h.M = gs.enterClassSymbol(core::Loc::none(), core::Symbols::root(), gs.enterNameConstant("P3M"));
    h.A = gs.enterClassSymbol(core::Loc::none(), core::Symbols::root(), gs.enterNameConstant("P3A"));
    h.D = gs.enterClassSymbol(core::Loc::none(), core::Symbols::root(), gs.enterNameConstant("P3D"));
    h.B = gs.enterClassSymbol(core::Loc::none(), core::Symbols::root(), gs.enterNameConstant("P3B"));
    h.U = gs.enterClassSymbol(core::Loc::none(), core::Symbols::root(), gs.enterNameConstant("P3U"));

    h.N.data(gs)->setIsModule(true);
    h.N.data(gs)->setSuperClass(core::Symbols::Module());

    h.M.data(gs)->setIsModule(true);
    h.M.data(gs)->setSuperClass(core::Symbols::Module());
    if (includeNinM) {
        h.M.data(gs)->mixins().emplace_back(h.N); // include P3N
    }

    h.A.data(gs)->setIsModule(false);
    h.A.data(gs)->setSuperClass(core::Symbols::Object());
    h.A.data(gs)->mixins().emplace_back(h.M); // include P3M

    h.D.data(gs)->setIsModule(false);
    h.D.data(gs)->setSuperClass(core::Symbols::Object());
    h.D.data(gs)->mixins().emplace_back(h.M); // include P3M

    h.B.data(gs)->setIsModule(false);
    h.B.data(gs)->setSuperClass(h.A);

    h.U.data(gs)->setIsModule(false);
    h.U.data(gs)->setSuperClass(core::Symbols::Object());

    return h;
}

// The linearization vector of a class: the show()n names of its `mixins()` after linearization.
vector<string> mixinNames(const core::GlobalState &gs, core::ClassOrModuleRef c) {
    vector<string> out;
    for (auto m : c.data(gs)->mixins()) {
        out.emplace_back(m.showFullName(gs));
    }
    return out;
}

// Simulate what the incremental namer does when it re-enters an edited file's class: drop the
// computed linearization and restore the raw, declared mixin list (in include order).
void resetToRawMixins(core::GlobalState &gs, core::ClassOrModuleRef c, vector<core::ClassOrModuleRef> rawMixins) {
    c.data(gs)->unsetClassOrModuleLinearizationComputed();
    c.data(gs)->mixins().clear();
    for (auto m : rawMixins) {
        c.data(gs)->mixins().emplace_back(m);
    }
}

// Run the honest full pass (from-scratch oracle) on a freshly-built hierarchy.
void runFullPass(core::GlobalState &gs) {
    core::UnfreezeNameTable nt(gs);
    core::UnfreezeSymbolTable st(gs);
    Resolver::finalizeAncestors(gs);
    gs.computeLinearization();
}

} // namespace

// GATE (the Phase-3 land bar): subset finalizeAncestors + computeLinearization over the affected
// closure {P3M, P3A, P3D} reproduces the full pass's linearization vectors BYTE-FOR-BYTE for every
// class in the workspace.
TEST_CASE("SubsetLinearizationMatchesFullPassOnAffectedClosure") {
    // Oracle: full pass on the POST-edit (V2) hierarchy.
    auto oracle = build(/*includeNinM*/ true);
    runFullPass(*oracle.gs);
    // The edit's whole point: mixin-users gained P3N in their linearization vector.
    REQUIRE(mixinNames(*oracle.gs, oracle.A) == vector<string>{"::P3M", "::P3N"});
    REQUIRE(mixinNames(*oracle.gs, oracle.D) == vector<string>{"::P3M", "::P3N"});
    REQUIRE(mixinNames(*oracle.gs, oracle.M) == vector<string>{"::P3N"});

    // Candidate: V1 fully resolved (the "prior resolved table"), then the edit + subset recompute.
    auto incr = build(/*includeNinM*/ false);
    {
        auto &gs = *incr.gs;
        core::UnfreezeNameTable nt(gs);
        core::UnfreezeSymbolTable st(gs);

        // Prior resolved table: full pass on V1 (P3M does not yet include P3N).
        Resolver::finalizeAncestors(gs);
        gs.computeLinearization();
        REQUIRE(mixinNames(gs, incr.A) == vector<string>{"::P3M"}); // pre-edit: no P3N yet

        // The edit: P3M now `include P3N`. On the real slow path the incremental namer re-enters the
        // classes in every affected file -- P3M's file plus the mixin-user files (P3A/P3D), pulled in
        // by the Phase-2 ancestor/mixin back-edges -- resetting them to their raw declared mixins with
        // linearization uncomputed. Model exactly that reset for the affected closure; the complement
        // (P3N, P3B, P3U) keeps its prior linearization untouched.
        resetToRawMixins(gs, incr.M, {incr.N}); // P3M includes P3N now
        resetToRawMixins(gs, incr.A, {incr.M});
        resetToRawMixins(gs, incr.D, {incr.M});

        vector<core::ClassOrModuleRef> affected{incr.M, incr.A, incr.D};
        Resolver::finalizeAncestorsAndLinearizeIncremental(gs, affected);
    }

    // Every class's linearization vector is identical to the full pass -- including the complement
    // classes the subset pass never touched.
    CHECK_EQ(mixinNames(*oracle.gs, oracle.N), mixinNames(*incr.gs, incr.N));
    CHECK_EQ(mixinNames(*oracle.gs, oracle.M), mixinNames(*incr.gs, incr.M));
    CHECK_EQ(mixinNames(*oracle.gs, oracle.A), mixinNames(*incr.gs, incr.A));
    CHECK_EQ(mixinNames(*oracle.gs, oracle.D), mixinNames(*incr.gs, incr.D));
    CHECK_EQ(mixinNames(*oracle.gs, oracle.B), mixinNames(*incr.gs, incr.B));
    CHECK_EQ(mixinNames(*oracle.gs, oracle.U), mixinNames(*incr.gs, incr.U));
}

// The gate BITES: if the affected closure is under-set (here P3D is omitted -- e.g. a caller that
// failed to close over all of P3M's mixin-users), P3D's linearization vector is left STALE and the
// byte-identity gate catches the divergence. Proves the equality assertion above is non-vacuous.
TEST_CASE("SubsetLinearizationUndersetAffectedClosureBites") {
    auto oracle = build(/*includeNinM*/ true);
    runFullPass(*oracle.gs);
    REQUIRE(mixinNames(*oracle.gs, oracle.D) == vector<string>{"::P3M", "::P3N"});

    auto incr = build(/*includeNinM*/ false);
    {
        auto &gs = *incr.gs;
        core::UnfreezeNameTable nt(gs);
        core::UnfreezeSymbolTable st(gs);

        Resolver::finalizeAncestors(gs);
        gs.computeLinearization();

        // Under-set: P3D's file is (wrongly) NOT in the affected set, so P3D is neither re-entered
        // (reset) nor recomputed -- it keeps its stale V1 linearization [P3M].
        resetToRawMixins(gs, incr.M, {incr.N});
        resetToRawMixins(gs, incr.A, {incr.M});

        vector<core::ClassOrModuleRef> underset{incr.M, incr.A}; // MISSING incr.D
        Resolver::finalizeAncestorsAndLinearizeIncremental(gs, underset);
    }

    // The recomputed classes still match...
    CHECK_EQ(mixinNames(*oracle.gs, oracle.M), mixinNames(*incr.gs, incr.M));
    CHECK_EQ(mixinNames(*oracle.gs, oracle.A), mixinNames(*incr.gs, incr.A));
    // ...but P3D is stale: the gate must observe a divergence.
    CHECK_NE(mixinNames(*oracle.gs, oracle.D), mixinNames(*incr.gs, incr.D));
    CHECK_EQ(vector<string>{"::P3M"}, mixinNames(*incr.gs, incr.D)); // stale V1 value survived
}

// finalizeAncestors half of the deliverable: the subset pass resolves `todo` superclasses to the
// same concrete defaults as the full pass (Object for a class, the implicit module superclass for a
// module).
TEST_CASE("SubsetFinalizeAncestorsResolvesTodoSuperClassLikeFullPass") {
    auto mkPair = [](core::GlobalState &gs) {
        core::UnfreezeNameTable nt(gs);
        core::UnfreezeSymbolTable st(gs);
        auto c = gs.enterClassSymbol(core::Loc::none(), core::Symbols::root(), gs.enterNameConstant("P3TodoClass"));
        auto m = gs.enterClassSymbol(core::Loc::none(), core::Symbols::root(), gs.enterNameConstant("P3TodoModule"));
        c.data(gs)->setIsModule(false);
        c.data(gs)->setSuperClass(core::Symbols::todo()); // namer default for a class with no `< Parent`
        m.data(gs)->setIsModule(true);
        m.data(gs)->setSuperClass(core::Symbols::todo());
        return make_pair(c, m);
    };

    // Full pass.
    auto errorQueue = make_shared<core::ErrorQueue>(*testLogger, *testLogger, make_shared<core::NullFlusher>());
    core::GlobalState fullGs(errorQueue);
    fullGs.initEmpty();
    auto [cFull, mFull] = mkPair(fullGs);
    {
        core::UnfreezeNameTable nt(fullGs);
        core::UnfreezeSymbolTable st(fullGs);
        Resolver::finalizeAncestors(fullGs);
    }

    // Subset pass on an independent GlobalState.
    auto errorQueue2 = make_shared<core::ErrorQueue>(*testLogger, *testLogger, make_shared<core::NullFlusher>());
    core::GlobalState subGs(errorQueue2);
    subGs.initEmpty();
    auto [cSub, mSub] = mkPair(subGs);
    {
        core::UnfreezeNameTable nt(subGs);
        core::UnfreezeSymbolTable st(subGs);
        vector<core::ClassOrModuleRef> affected{cSub, mSub};
        Resolver::finalizeAncestors(subGs, affected);
    }

    // Byte-identical superClass resolution.
    CHECK_EQ(cFull.data(fullGs)->superClass(), core::Symbols::Object());
    CHECK_EQ(cFull.data(fullGs)->superClass(), cSub.data(subGs)->superClass());
    CHECK_EQ(mFull.data(fullGs)->superClass(), mSub.data(subGs)->superClass());
    CHECK(mSub.data(subGs)->superClass().exists());
    CHECK_NE(mSub.data(subGs)->superClass(), core::Symbols::todo());
}

} // namespace sorbet::resolver::test
