#include "doctest/doctest.h"
// has to go first as it violates our requirements

#include "absl/algorithm/container.h"
#include "ast/ast.h"
#include "core/ErrorQueue.h"
#include "core/FileHash.h"
#include "core/NullFlusher.h"
#include "core/Unfreeze.h"
#include "core/core.h"
#include "main/lsp/LSPConfiguration.h"
#include "main/lsp/LSPFileUpdates.h"
#include "main/lsp/LSPMessage.h"
#include "main/lsp/LSPOutput.h"
#include "main/lsp/json_types.h"
#include "main/options/options.h"
#include "payload/payload.h"
#include "spdlog/sinks/null_sink.h"

namespace sorbet::realmain::lsp::test {

using namespace std;
using namespace sorbet::realmain::lsp;

namespace {
uint32_t nextHash = 0;
unique_ptr<core::FileHash> getFileHash() {
    auto hash = make_unique<core::FileHash>();
    hash->localSymbolTableHashes.hierarchyHash = nextHash++;
    return hash;
}

shared_ptr<core::File> makeFile(string path, string contents) {
    auto file = make_shared<core::File>(move(path), move(contents), core::File::Type::Normal);
    file->setFileHash(getFileHash());
    return file;
}

void addFile(LSPFileUpdates &updates, core::FileRef fref, string path, string contents) {
    updates.updatedFileRefs.push_back(fref);
    updates.updatedFiles.push_back(makeFile(move(path), move(contents)));
}

// ---- computeAffectedSet (Phase 2) test scaffolding --------------------------------------------
auto affNullSink = make_shared<spdlog::sinks::null_sink_mt>();
auto affLogger = make_shared<spdlog::logger>("affected-set-test", affNullSink);

options::Options makeAffOpts(uint32_t maxFilesOnFastPath = 100) {
    options::Options opts;
    opts.rawInputDirNames.emplace_back(""); // LSPConfiguration requires exactly one input dir
    opts.lspMaxFilesOnFastPath = maxFilesOnFastPath;
    return opts;
}

shared_ptr<LSPConfiguration> makeAffConfig(const options::Options &opts) {
    auto config = make_shared<LSPConfiguration>(opts, make_shared<LSPOutputToVector>(), affLogger, false);
    InitializeParams initParams("", make_unique<ClientCapabilities>());
    initParams.rootPath = "";
    initParams.initializationOptions = make_unique<SorbetInitializationOptions>();
    config->setClientConfig(make_shared<LSPClientConfiguration>(initParams));
    config->markInitialized();
    return config;
}

// A small resolved-shape GlobalState:
//   module P2M
//   class  P2A < Object; include P2M   (a.rb)
//   class  P2B < P2A                    (b.rb)
//   class  P2C < P2B                    (c.rb)
//   class  P2E < Object   (unrelated)   (e.rb)
// plus files that only USE a subclass by name (never naming the edited class):
//   use_b.rb  -> usages {P2B}
//   use_c.rb  -> usages {P2C}
//   use_e.rb  -> usages {P2E}
//   P2AliasA = P2A                      (alias.rb)   a re-exported constant / class alias
//   use_alias.rb -> usages {P2AliasA}                references P2A ONLY through the alias
struct Hierarchy {
    unique_ptr<core::GlobalState> gs;
    core::FileRef fa, fb, fc, fe, fUseB, fUseC, fUseE, fAlias, fUseAlias;
    // Type-alias and enum-value-alias fixtures (holes 4/5 and hole 3):
    //   P2TypeAlias = T.type_alias { P2A }        (fTAlias)  -> use_talias.rb references P2TypeAlias
    //   class P2Enum; class P2Val < P2Enum; Val = <P2Val>   (fEnum, the enum + its per-value class)
    //   P2ValAlias = P2Enum::Val                  (fEnumAlias) -> use_enum_alias.rb refs P2ValAlias
    core::FileRef fTAlias, fUseTAlias, fEnum, fEnumAlias, fUseEnumAlias;
    core::ClassOrModuleRef M, A, B, C, E, Enum, Val;
    core::WithoutUniqueNameHash hA, hB, hC, hE, hAliasA, hEnum, hTypeAlias, hValAlias;

    // A CLEAN subtree with NO alias / sealed indirection — the SAFE class. Editing SafeA is provably
    // complete via {name-mention ∪ ancestor closure}, so it must NOT cap:
    //   module P2SafeM; class P2SafeA < Object; include P2SafeM   (fSafeMod, fSafeA)
    //   class P2SafeB < P2SafeA (fSafeB); class P2SafeC < P2SafeB (fSafeC)
    //   use_safe_b.rb -> {P2SafeB};  use_safe_c.rb -> {P2SafeC}   (never name P2SafeA)
    core::FileRef fSafeMod, fSafeA, fSafeB, fSafeC, fUseSafeB, fUseSafeC;
    core::ClassOrModuleRef SafeM, SafeA, SafeB, SafeC;
    core::WithoutUniqueNameHash hSafeA, hSafeB, hSafeC;

    // A sealed class defined ENTIRELY in one file, plus a matcher that names it and a SEPARATE file
    // that (post-edit) adds a subclass of it — the newhole `sealed_crossfile` shape:
    //   module SEAL_Base; sealed!; class SEAL_A/SEAL_B include SEAL_Base   (fSealBase)
    //   seal_matcher.rb -> names SEAL_Base (exhaustive match)
    //   seal_sub.rb -> in prevGS defines only SEAL_Filler; the edit adds `class SEAL_C include SEAL_Base`
    core::FileRef fSealBase, fSealMatcher, fSealSub;
    core::ClassOrModuleRef SealBase, SealA, SealB, SealFiller;
    core::WithoutUniqueNameHash hSealBase, hSealFiller;
};

Hierarchy buildHierarchy() {
    Hierarchy h;
    auto errorQueue = make_shared<core::ErrorQueue>(*affLogger, *affLogger, make_shared<core::NullFlusher>());
    h.gs = make_unique<core::GlobalState>(errorQueue);
    unique_ptr<const OwnedKeyValueStore> kvstore;
    options::Options opts;
    payload::createInitialGlobalState(*h.gs, opts, kvstore);
    auto &gs = *h.gs;

    core::UnfreezeFileTable fileTable(gs);
    core::UnfreezeNameTable nameTable(gs);
    core::UnfreezeSymbolTable symbolTable(gs);

    // Bare files (no hash yet); the FileHash with usages is set below once the names exist.
    // (File::setFileHash is a no-op once a hash is present, so we must not pre-hash here.)
    auto mk = [&](string path) {
        return gs.enterFile(make_shared<core::File>(move(path), "", core::File::Type::Normal));
    };
    h.fa = mk("a.rb");
    h.fb = mk("b.rb");
    h.fc = mk("c.rb");
    h.fe = mk("e.rb");
    h.fUseB = mk("use_b.rb");
    h.fUseC = mk("use_c.rb");
    h.fUseE = mk("use_e.rb");
    h.fAlias = mk("alias.rb");
    h.fUseAlias = mk("use_alias.rb");
    h.fTAlias = mk("talias.rb");
    h.fUseTAlias = mk("use_talias.rb");
    h.fEnum = mk("enum.rb");
    h.fEnumAlias = mk("enum_alias.rb");
    h.fUseEnumAlias = mk("use_enum_alias.rb");

    auto nM = gs.enterNameConstant("P2M");
    auto nA = gs.enterNameConstant("P2A");
    auto nB = gs.enterNameConstant("P2B");
    auto nC = gs.enterNameConstant("P2C");
    auto nE = gs.enterNameConstant("P2E");

    h.M = gs.enterClassSymbol(core::Loc(h.fa, 0, 0), core::Symbols::root(), nM);
    h.A = gs.enterClassSymbol(core::Loc(h.fa, 0, 0), core::Symbols::root(), nA);
    h.B = gs.enterClassSymbol(core::Loc(h.fb, 0, 0), core::Symbols::root(), nB);
    h.C = gs.enterClassSymbol(core::Loc(h.fc, 0, 0), core::Symbols::root(), nC);
    h.E = gs.enterClassSymbol(core::Loc(h.fe, 0, 0), core::Symbols::root(), nE);

    h.M.data(gs)->setSuperClass(core::Symbols::Module());
    h.A.data(gs)->setSuperClass(core::Symbols::Object());
    h.A.data(gs)->mixins().emplace_back(h.M); // include P2M
    h.B.data(gs)->setSuperClass(h.A);
    h.C.data(gs)->setSuperClass(h.B);
    h.E.data(gs)->setSuperClass(core::Symbols::Object());

    h.hA = core::WithoutUniqueNameHash(gs, nA);
    h.hB = core::WithoutUniqueNameHash(gs, nB);
    h.hC = core::WithoutUniqueNameHash(gs, nC);
    h.hE = core::WithoutUniqueNameHash(gs, nE);

    // P2AliasA = P2A: a re-exported constant, i.e. a static field whose resultType is an AliasType
    // pointing at P2A (this is how namer represents `AliasA = A`). Its last-component name differs
    // from P2A, so a file referencing the alias records the P2AliasA name hash, NOT P2A.
    auto nAliasA = gs.enterNameConstant("P2AliasA");
    auto aliasA = gs.enterStaticFieldSymbol(core::Loc(h.fAlias, 0, 0), core::Symbols::root(), nAliasA);
    aliasA.data(gs)->resultType = core::make_type<core::AliasType>(core::SymbolRef(h.A));
    h.hAliasA = core::WithoutUniqueNameHash(gs, nAliasA);

    // P2TypeAlias = T.type_alias { P2A }: a static field flagged isStaticFieldTypeAlias whose
    // resultType IS the aliased type (ClassType(P2A)) — NOT an AliasType, so isClassAlias() is false
    // and the pre-fix constant-alias index skipped it. A file typing `x: P2TypeAlias` records the
    // P2TypeAlias name hash, never P2A.
    auto nTypeAlias = gs.enterNameConstant("P2TypeAlias");
    auto typeAlias = gs.enterStaticFieldSymbol(core::Loc(h.fTAlias, 0, 0), core::Symbols::root(), nTypeAlias);
    typeAlias.data(gs)->flags.isStaticFieldTypeAlias = true;
    typeAlias.data(gs)->resultType = core::make_type<core::ClassType>(h.A);
    h.hTypeAlias = core::WithoutUniqueNameHash(gs, nTypeAlias);

    // Enum shape: class P2Enum; class P2Val < P2Enum (the per-value singleton subclass); the enum
    // value constant P2Enum::Val is a static field typed ClassType(P2Val). P2ValAlias = P2Enum::Val
    // is an AliasType chain that bottoms out at that static field (NOT a class) — the pre-fix index
    // returned noClassOrModule for it.
    auto nEnum = gs.enterNameConstant("P2Enum");
    auto nValClass = gs.enterNameConstant("P2Val");
    h.Enum = gs.enterClassSymbol(core::Loc(h.fEnum, 0, 0), core::Symbols::root(), nEnum);
    h.Val = gs.enterClassSymbol(core::Loc(h.fEnum, 0, 0), core::Symbols::root(), nValClass);
    h.Enum.data(gs)->setSuperClass(core::Symbols::Object());
    h.Val.data(gs)->setSuperClass(h.Enum);
    h.hEnum = core::WithoutUniqueNameHash(gs, nEnum);

    auto nValConst = gs.enterNameConstant("Val");
    auto valConst = gs.enterStaticFieldSymbol(core::Loc(h.fEnum, 0, 0), h.Enum, nValConst);
    valConst.data(gs)->resultType = core::make_type<core::ClassType>(h.Val);

    auto nValAlias = gs.enterNameConstant("P2ValAlias");
    auto valAlias = gs.enterStaticFieldSymbol(core::Loc(h.fEnumAlias, 0, 0), core::Symbols::root(), nValAlias);
    valAlias.data(gs)->resultType = core::make_type<core::AliasType>(core::SymbolRef(valConst));
    h.hValAlias = core::WithoutUniqueNameHash(gs, nValAlias);

    auto setUsages = [&](core::FileRef fref, vector<core::WithoutUniqueNameHash> names) {
        core::WithoutUniqueNameHash::sortAndDedupe(names);
        auto hash = make_unique<core::FileHash>();
        hash->localSymbolTableHashes.hierarchyHash = 1;
        hash->usages.nameHashes = move(names);
        fref.data(gs).setFileHash(move(hash));
    };
    setUsages(h.fUseB, {h.hB});
    setUsages(h.fUseC, {h.hC});
    setUsages(h.fUseE, {h.hE});
    // use_alias.rb references P2A ONLY through the alias: it records P2AliasA, never P2A. So the
    // one-hop fan-out over {P2A} misses it; only the reverse-alias index reaches it.
    setUsages(h.fUseAlias, {h.hAliasA});
    // Definition files mention nothing relevant (isolates the ancestor-closure contribution).
    setUsages(h.fa, {h.hA});
    setUsages(h.fb, {h.hB});
    setUsages(h.fc, {h.hC});
    setUsages(h.fe, {h.hE});
    setUsages(h.fAlias, {h.hA}); // the alias definition names P2A (the RHS)
    // use_talias.rb references P2A ONLY through the type alias: records P2TypeAlias, never P2A.
    setUsages(h.fUseTAlias, {h.hTypeAlias});
    setUsages(h.fTAlias, {h.hA}); // the type-alias body names P2A
    // use_enum_alias.rb references the enum ONLY through the value alias: records P2ValAlias.
    setUsages(h.fUseEnumAlias, {h.hValAlias});
    setUsages(h.fEnum, {h.hEnum});
    setUsages(h.fEnumAlias, {h.hEnum}); // the value-alias body names P2Enum (P2Enum::Val)

    // ---- CLEAN subtree (no alias, no sealed): the SAFE class ----------------------------------
    h.fSafeMod = mk("safe_mod.rb");
    h.fSafeA = mk("safe_a.rb");
    h.fSafeB = mk("safe_b.rb");
    h.fSafeC = mk("safe_c.rb");
    h.fUseSafeB = mk("use_safe_b.rb");
    h.fUseSafeC = mk("use_safe_c.rb");
    auto nSafeM = gs.enterNameConstant("P2SafeM");
    auto nSafeA = gs.enterNameConstant("P2SafeA");
    auto nSafeB = gs.enterNameConstant("P2SafeB");
    auto nSafeC = gs.enterNameConstant("P2SafeC");
    h.SafeM = gs.enterClassSymbol(core::Loc(h.fSafeMod, 0, 0), core::Symbols::root(), nSafeM);
    h.SafeA = gs.enterClassSymbol(core::Loc(h.fSafeA, 0, 0), core::Symbols::root(), nSafeA);
    h.SafeB = gs.enterClassSymbol(core::Loc(h.fSafeB, 0, 0), core::Symbols::root(), nSafeB);
    h.SafeC = gs.enterClassSymbol(core::Loc(h.fSafeC, 0, 0), core::Symbols::root(), nSafeC);
    h.SafeM.data(gs)->setSuperClass(core::Symbols::Module());
    h.SafeA.data(gs)->setSuperClass(core::Symbols::Object());
    h.SafeA.data(gs)->mixins().emplace_back(h.SafeM); // include P2SafeM
    h.SafeB.data(gs)->setSuperClass(h.SafeA);
    h.SafeC.data(gs)->setSuperClass(h.SafeB);
    h.hSafeA = core::WithoutUniqueNameHash(gs, nSafeA);
    h.hSafeB = core::WithoutUniqueNameHash(gs, nSafeB);
    h.hSafeC = core::WithoutUniqueNameHash(gs, nSafeC);
    setUsages(h.fUseSafeB, {h.hSafeB});
    setUsages(h.fUseSafeC, {h.hSafeC});
    setUsages(h.fSafeMod, {});
    setUsages(h.fSafeA, {h.hSafeA});
    setUsages(h.fSafeB, {h.hSafeB});
    setUsages(h.fSafeC, {h.hSafeC});

    // ---- Sealed cross-file fixture (the newhole `sealed_crossfile` shape) ----------------------
    h.fSealBase = mk("seal_base.rb");
    h.fSealMatcher = mk("seal_matcher.rb");
    h.fSealSub = mk("seal_sub.rb");
    auto nSealBase = gs.enterNameConstant("SEAL_Base");
    auto nSealA = gs.enterNameConstant("SEAL_A");
    auto nSealB = gs.enterNameConstant("SEAL_B");
    auto nSealFiller = gs.enterNameConstant("SEAL_Filler");
    h.SealBase = gs.enterClassSymbol(core::Loc(h.fSealBase, 0, 0), core::Symbols::root(), nSealBase);
    h.SealA = gs.enterClassSymbol(core::Loc(h.fSealBase, 0, 0), core::Symbols::root(), nSealA);
    h.SealB = gs.enterClassSymbol(core::Loc(h.fSealBase, 0, 0), core::Symbols::root(), nSealB);
    h.SealFiller = gs.enterClassSymbol(core::Loc(h.fSealSub, 0, 0), core::Symbols::root(), nSealFiller);
    h.SealBase.data(gs)->setSuperClass(core::Symbols::Module());
    h.SealBase.data(gs)->flags.isSealed = true; // module SEAL_Base; sealed!
    h.SealA.data(gs)->setSuperClass(core::Symbols::Object());
    h.SealA.data(gs)->mixins().emplace_back(h.SealBase); // include SEAL_Base
    h.SealB.data(gs)->setSuperClass(core::Symbols::Object());
    h.SealB.data(gs)->mixins().emplace_back(h.SealBase);
    h.SealFiller.data(gs)->setSuperClass(core::Symbols::Object());
    h.hSealBase = core::WithoutUniqueNameHash(gs, nSealBase);
    h.hSealFiller = core::WithoutUniqueNameHash(gs, nSealFiller);
    setUsages(h.fSealBase, {h.hSealBase});
    setUsages(h.fSealMatcher, {h.hSealBase}); // the exhaustive matcher names SEAL_Base
    setUsages(h.fSealSub, {h.hSealFiller});   // prevGS seal_sub.rb mentions only its filler

    return h;
}

// A minimal GlobalState with a DANGLING binder: class DNG_Sub whose superclass is the unresolved
// StubSuperClass sentinel — exactly what the resolver leaves for `class DNG_Sub < Undefined`. Kept
// separate from buildHierarchy() so the workspace-level H3 guard does not cap the other fixtures.
struct DanglingGs {
    unique_ptr<core::GlobalState> gs;
    core::FileRef fSub, fUse;
    core::WithoutUniqueNameHash hSub;
};

DanglingGs buildDanglingGs() {
    DanglingGs d;
    auto errorQueue = make_shared<core::ErrorQueue>(*affLogger, *affLogger, make_shared<core::NullFlusher>());
    d.gs = make_unique<core::GlobalState>(errorQueue);
    unique_ptr<const OwnedKeyValueStore> kvstore;
    options::Options opts;
    payload::createInitialGlobalState(*d.gs, opts, kvstore);
    auto &gs = *d.gs;

    core::UnfreezeFileTable fileTable(gs);
    core::UnfreezeNameTable nameTable(gs);
    core::UnfreezeSymbolTable symbolTable(gs);

    d.fSub = gs.enterFile(make_shared<core::File>("dng_sub.rb", "", core::File::Type::Normal));
    d.fUse = gs.enterFile(make_shared<core::File>("dng_use.rb", "", core::File::Type::Normal));
    auto nSub = gs.enterNameConstant("DNG_Sub");
    auto sub = gs.enterClassSymbol(core::Loc(d.fSub, 0, 0), core::Symbols::root(), nSub);
    sub.data(gs)->setSuperClass(core::Symbols::StubSuperClass()); // dangling: `class DNG_Sub < Undefined`
    d.hSub = core::WithoutUniqueNameHash(gs, nSub);

    auto setUsages = [&](core::FileRef fref, vector<core::WithoutUniqueNameHash> names) {
        core::WithoutUniqueNameHash::sortAndDedupe(names);
        auto hash = make_unique<core::FileHash>();
        hash->localSymbolTableHashes.hierarchyHash = 1;
        hash->usages.nameHashes = move(names);
        fref.data(gs).setFileHash(move(hash));
    };
    setUsages(d.fSub, {d.hSub});
    setUsages(d.fUse, {d.hSub});
    return d;
}

bool contains(const vector<core::FileRef> &files, core::FileRef f) {
    return absl::c_find(files, f) != files.end();
}

} // namespace

TEST_CASE("MergeOlderVersions") {
    LSPFileUpdates oldUpdates;
    oldUpdates.editCount = 6;
    oldUpdates.epoch = 10;

    LSPFileUpdates newUpdates;
    newUpdates.editCount = 4;
    newUpdates.epoch = 14;

    newUpdates.mergeOlder(oldUpdates);

    CHECK_EQ(10, newUpdates.editCount);
    CHECK_EQ(14, newUpdates.epoch);
}

TEST_CASE("MergeOlderCancellationExpected") {
    LSPFileUpdates oldUpdates;
    oldUpdates.cancellationExpected = true;

    LSPFileUpdates newUpdates;
    newUpdates.cancellationExpected = false;

    newUpdates.mergeOlder(oldUpdates);
    CHECK(newUpdates.cancellationExpected);

    oldUpdates.cancellationExpected = false;
    newUpdates.mergeOlder(oldUpdates);
    CHECK(newUpdates.cancellationExpected);

    newUpdates.cancellationExpected = false;
    newUpdates.mergeOlder(oldUpdates);
    CHECK_FALSE(newUpdates.cancellationExpected);
}

TEST_CASE("MergeOlderHasNewFiles") {
    LSPFileUpdates oldUpdates;
    oldUpdates.hasNewFiles = true;

    LSPFileUpdates newUpdates;
    newUpdates.hasNewFiles = false;

    newUpdates.mergeOlder(oldUpdates);
    CHECK(newUpdates.hasNewFiles);

    oldUpdates.hasNewFiles = false;
    newUpdates.mergeOlder(oldUpdates);
    CHECK(newUpdates.hasNewFiles);

    newUpdates.hasNewFiles = false;
    newUpdates.mergeOlder(oldUpdates);
    CHECK_FALSE(newUpdates.hasNewFiles);
}

TEST_CASE("MergeUpdatedFiles") {
    LSPFileUpdates oldUpdates;
    oldUpdates.editCount = 6;
    oldUpdates.epoch = 10;
    addFile(oldUpdates, core::FileRef(1), "foo.rb", "foo");
    addFile(oldUpdates, core::FileRef(2), "bar.rb", "oldcontents");

    LSPFileUpdates newUpdates;
    newUpdates.editCount = 4;
    newUpdates.epoch = 14;
    addFile(newUpdates, core::FileRef(2), "bar.rb", "newcontents");
    addFile(newUpdates, core::FileRef(3), "baz.rb", " ");

    newUpdates.mergeOlder(oldUpdates);
    REQUIRE_EQ(3, newUpdates.updatedFiles.size());

    UnorderedMap<string, int> fileIndexes;
    int i = -1;
    for (auto &f : newUpdates.updatedFiles) {
        i++;
        auto path = string(f->path());
        CHECK_FALSE(fileIndexes.contains(path));
        fileIndexes[move(path)] = i;
    }
    {
        REQUIRE(fileIndexes.contains("bar.rb"));
        int i = fileIndexes["bar.rb"];
        CHECK_EQ("newcontents", newUpdates.updatedFiles[i]->source());
        CHECK_NE(oldUpdates.updatedFiles[1]->getFileHash()->localSymbolTableHashes.hierarchyHash,
                 newUpdates.updatedFiles[i]->getFileHash()->localSymbolTableHashes.hierarchyHash);
    }

    {
        REQUIRE(fileIndexes.contains("foo.rb"));
        int i = fileIndexes["foo.rb"];
        CHECK_EQ("foo", newUpdates.updatedFiles[i]->source());
        CHECK_EQ(oldUpdates.updatedFiles[0]->getFileHash()->localSymbolTableHashes.hierarchyHash,
                 newUpdates.updatedFiles[i]->getFileHash()->localSymbolTableHashes.hierarchyHash);
    }

    {
        REQUIRE(fileIndexes.contains("baz.rb"));
        CHECK_EQ(" ", newUpdates.updatedFiles[fileIndexes["baz.rb"]]->source());
    }
}

TEST_CASE("Copy") {
    LSPFileUpdates updates;
    updates.editCount = 10;
    updates.epoch = 10;
    updates.cancellationExpected = true;
    updates.typecheckingPath = TypecheckingPath::Fast;
    updates.hasNewFiles = true;
    addFile(updates, core::FileRef(1), "foo.rb", "foo");
    addFile(updates, core::FileRef(2), "bar.rb", "bar");

    LSPFileUpdates copy = updates.copy();
    CHECK_EQ(10, copy.epoch);
    CHECK_EQ(10, copy.editCount);
    CHECK(copy.cancellationExpected);
    CHECK(copy.typecheckingPath == TypecheckingPath::Fast);
    CHECK(copy.hasNewFiles);

    REQUIRE_EQ(2, copy.updatedFiles.size());

    CHECK_EQ("foo.rb", copy.updatedFiles[0]->path());
    CHECK_EQ("foo", copy.updatedFiles[0]->source());
    CHECK_EQ("bar.rb", copy.updatedFiles[1]->path());
    CHECK_EQ("bar", copy.updatedFiles[1]->source());

    CHECK_EQ(updates.updatedFiles[0]->getFileHash()->localSymbolTableHashes.hierarchyHash,
             copy.updatedFiles[0]->getFileHash()->localSymbolTableHashes.hierarchyHash);
    CHECK_EQ(updates.updatedFiles[1]->getFileHash()->localSymbolTableHashes.hierarchyHash,
             copy.updatedFiles[1]->getFileHash()->localSymbolTableHashes.hierarchyHash);
}

TEST_CASE("MergeOlderPreemptionExpected") {
    LSPFileUpdates oldUpdates;
    oldUpdates.preemptionsExpected = 2;

    LSPFileUpdates newUpdates;
    newUpdates.preemptionsExpected = 5;

    newUpdates.mergeOlder(oldUpdates);
    CHECK_EQ(7, newUpdates.preemptionsExpected);
}

// ---- Phase 2 (dossier 01, §6/§8): computeAffectedSet — PROVABLY-COMPLETE-OR-CAP ---------------
//
// The redesign's contract: for a definition-changing edit, computeAffectedSet returns EITHER a
// bounded set (exceededCap==false) provably ⊇ every file whose name/resolve diagnostics change, OR
// exceededCap==true (caller falls back to the full slow path). Never a confident-but-incomplete
// bounded set. The tests below assert, per edit class, that it is either CONTAINED or CAPPED — and
// prove each cap trigger BITES (a false cap only costs speed, but a missing cap costs correctness).

// SAFE CLASS: editing a class with NO alias/sealed indirection must stay BOUNDED and reach files
// that USE its (transitive) subclasses, even though those files never name the edited class. This
// is the ancestor/mixin back-edge that ENLARGES the safe class beyond a bare one-hop fan-out.
TEST_CASE("ComputeAffectedSetSafeAncestorClosureNotCapped") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts(); // cap = 2 * 100 -> no size cap here
    auto config = makeAffConfig(opts);

    // Edit safe_a.rb (defines P2SafeA — no alias, not sealed). changedSymbols = {P2SafeA};
    // changedNames = {P2SafeA}. No file's usages contain P2SafeA, so the one-hop fan-out alone
    // reaches nobody; the ancestor closure is what makes this provably complete.
    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fSafeA}, {h.hSafeA}, {h.SafeA});

    CHECK_FALSE(result.exceededCap);            // <-- the SAFE class stays bounded (the win)
    CHECK(contains(result.files, h.fSafeA));    // seed (edited)
    CHECK(contains(result.files, h.fSafeB));    // defines P2SafeB < P2SafeA
    CHECK(contains(result.files, h.fSafeC));    // defines P2SafeC < P2SafeB
    CHECK(contains(result.files, h.fUseSafeB)); // uses P2SafeB (never names P2SafeA)
    CHECK(contains(result.files, h.fUseSafeC)); // uses P2SafeC (never names P2SafeA)
    // Unrelated (aliased/sealed) subtrees are untouched by this clean edit.
    CHECK_FALSE(contains(result.files, h.fUseE));
    CHECK_FALSE(contains(result.files, h.fUseAlias));
}

// SAFE CLASS (mixin edge): editing a clean *module* must reach classes that include it and their
// subclasses, still bounded.
TEST_CASE("ComputeAffectedSetMixinBackEdgeNotCapped") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fSafeMod}, {}, {h.SafeM});

    CHECK_FALSE(result.exceededCap);
    CHECK(contains(result.files, h.fSafeA));    // includes P2SafeM
    CHECK(contains(result.files, h.fSafeB));    // P2SafeB < P2SafeA
    CHECK(contains(result.files, h.fSafeC));    // P2SafeC < P2SafeB
    CHECK(contains(result.files, h.fUseSafeB)); // uses P2SafeB
    CHECK(contains(result.files, h.fUseSafeC)); // uses P2SafeC
    CHECK_FALSE(contains(result.files, h.fUseE));
}

// The ancestor closure is LOAD-BEARING: without it (empty changedSymbols -> bare one-hop fan-out
// over changedNames), the subclass-using files go UNCONTAINED. So the closure is not decorative —
// removing it would turn the SAFE bounded set into an unsound one (which is why the safe class
// depends on it, and why anything the closure cannot bound is CAPPED, not silently trusted).
TEST_CASE("ComputeAffectedSetOneHopMissesSubclassUsers") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    // Same clean edit, but no ancestor roots. changedNames = {P2SafeA}; nobody's usages name it.
    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fSafeA}, {h.hSafeA}, {});

    CHECK_FALSE(result.exceededCap);
    CHECK(contains(result.files, h.fSafeA)); // only the seed
    CHECK_FALSE(contains(result.files, h.fUseSafeB));
    CHECK_FALSE(contains(result.files, h.fUseSafeC));
    CHECK_FALSE(contains(result.files, h.fSafeB));
    CHECK_FALSE(contains(result.files, h.fSafeC));
}

// CAP H1 (constant-alias / re-export / type-alias): editing a class that is the TARGET of any
// static-field alias must CAP. A file may reference such a class ONLY through the alias token
// (never naming the class or a subclass), so it escapes {name-mention ∪ ancestor closure}; rather
// than fold every alias shape (whack-a-mole), we cannot prove the bounded set complete, so we cap.
// P2A is the target of both P2AliasA (class alias) and P2TypeAlias (T.type_alias).
TEST_CASE("ComputeAffectedSetAliasTargetCaps") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts(); // generous size cap: the cap here is the ALIAS cap, not size
    auto config = makeAffConfig(opts);

    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fa}, {h.hA}, {h.A});
    CHECK(result.exceededCap); // <-- alias indirection into the closure -> full-slow-path fallback
}

// CAP H1 BITES / non-vacuity: the SAME class, edited with the alias index unable to reach it,
// would NOT cap. We approximate "alias index can't reach it" by editing the clean P2SafeA (no
// alias) with the same generous cap: it must NOT cap. This isolates the alias cap as the cause
// of the cap above (rather than e.g. the size cap firing for both).
TEST_CASE("ComputeAffectedSetAliasCapIsAliasSpecific") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    auto aliased = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fa}, {h.hA}, {h.A});
    auto clean = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fSafeA}, {h.hSafeA}, {h.SafeA});
    CHECK(aliased.exceededCap);     // P2A is an alias target
    CHECK_FALSE(clean.exceededCap); // P2SafeA (same shape, no alias) is not
}

// CAP H1 (enum-value alias): editing an enum whose value singleton subclass is the target of a
// value-constant alias (`V = SomeEnum::Value`) must CAP — an exhaustive `case` reached only through
// such value-aliases would otherwise be missed. The value singleton is pulled into the closure by
// the ancestor BFS and is an alias target, so H1 fires.
TEST_CASE("ComputeAffectedSetEnumValueAliasTargetCaps") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fEnum}, {h.hEnum}, {h.Enum});
    CHECK(result.exceededCap);
}

// Preserved negative control — the OVERSIZE fan-out cap: an affected set larger than
// k * lspMaxFilesOnFastPath signals the full-slow-path fallback, so a Phase-4 caller never trusts
// an oversized partial set. Uses the clean subtree so the trigger is SIZE, not alias.
TEST_CASE("ComputeAffectedSetOversizeCapTriggersFallback") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts(1); // cap = 2 * 1 = 2; the clean closure already yields >2 files
    auto config = makeAffConfig(opts);

    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fSafeA}, {h.hSafeA}, {h.SafeA});
    CHECK(result.exceededCap);
}

// ---- computeAffectedSetForSlowPath: the H2 (sealed cross-file) cap ------------------------------

// Build an LSPFileUpdates that edits one file, giving the NEW File the provided usages/hierarchy.
LSPFileUpdates makeSlowPathEdit(core::FileRef fref, string path, vector<core::WithoutUniqueNameHash> newUsages) {
    LSPFileUpdates updates;
    updates.hasNewFiles = false;
    auto file = make_shared<core::File>(move(path), "", core::File::Type::Normal);
    core::WithoutUniqueNameHash::sortAndDedupe(newUsages);
    auto hash = make_unique<core::FileHash>();
    hash->localSymbolTableHashes.hierarchyHash = nextHash++; // definition-changing edit
    hash->usages.nameHashes = move(newUsages);
    file->setFileHash(move(hash));
    updates.updatedFileRefs.push_back(fref);
    updates.updatedFiles.push_back(move(file));
    return updates;
}

// CAP H2 (sealed-subclass exhaustiveness across files — the newhole `sealed_crossfile`): adding a
// subclass of a sealed class in a DIFFERENT file than the one that defines the sealed class must
// CAP. The matcher names the sealed parent (never the new subclass), and the parent is defined
// entirely outside the edited file, so it is not in the fan-out — the bounded set would MISS the
// matcher. The signal: the edited file's NEW usages mention the sealed class (`include SEAL_Base`).
TEST_CASE("ComputeAffectedSetForSlowPathSealedCrossFileCaps") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    // Edit seal_sub.rb to add `class SEAL_C; include SEAL_Base; end`: its new usages now name
    // SEAL_Base, a sealed class defined only in seal_base.rb (NOT edited).
    auto updates = makeSlowPathEdit(h.fSealSub, "seal_sub.rb", {h.hSealFiller, h.hSealBase});
    auto result = LSPFileUpdates::computeAffectedSetForSlowPath(*h.gs, *config, updates);
    CHECK(result.exceededCap); // <-- cross-file sealed subclass add -> full-slow-path fallback
}

// CAP H2 BITES / excuse control: editing the seal_sub.rb WITHOUT naming the sealed class must NOT
// cap on the sealed trigger (the file mentions only its own filler). Proves the H2 cap keys on the
// sealed mention, not merely on the existence of a sealed class in the workspace.
TEST_CASE("ComputeAffectedSetForSlowPathNoSealedMentionNotCapped") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    auto updates = makeSlowPathEdit(h.fSealSub, "seal_sub.rb", {h.hSealFiller});
    auto result = LSPFileUpdates::computeAffectedSetForSlowPath(*h.gs, *config, updates);
    CHECK_FALSE(result.exceededCap); // no sealed mention -> stays bounded
}

// CAP H3 (dangling binder — the eighth hole, found by adversarial probing): if prevGS holds an
// unresolved ancestor (StubSuperClass) — `class DNG_Sub < Undefined` — a definition-changing edit
// may bind it to a newly-added class along an edge absent from prevGS, flipping resolution in files
// that reference the dangling subclass/alias only indirectly (e.g. a dangling `Alias = C` binding a
// newly-added generic `C` gives `x: Alias` a 5045). computeAffectedSet cannot bound that, so CAPS.
TEST_CASE("ComputeAffectedSetDanglingBinderCaps") {
    auto d = buildDanglingGs();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    auto result = LSPFileUpdates::computeAffectedSet(*d.gs, *config, {d.fSub}, {d.hSub}, {});
    CHECK(result.exceededCap);
}

// CAP H3 non-vacuity: buildHierarchy() has NO dangling binder, so a clean edit there stays bounded
// (guarding against the H3 guard capping everything). This complements the safe-ancestor test.
TEST_CASE("ComputeAffectedSetNoDanglingBinderStaysBounded") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fSafeA}, {h.hSafeA}, {h.SafeA});
    CHECK_FALSE(result.exceededCap);
}

// CAP H2 excuse: editing the sealed class's OWN file (SEAL_Base is defined in the edited file) must
// NOT cap on the sealed trigger — SEAL_Base is then a fan-out root, so the matcher that names it is
// reached. This is why the same-file sealed edit (and enum-value-add) stays in the safe class.
TEST_CASE("ComputeAffectedSetForSlowPathSealedSameFileNotCapped") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    // Edit seal_base.rb itself (still mentions SEAL_Base — its own definition).
    auto updates = makeSlowPathEdit(h.fSealBase, "seal_base.rb", {h.hSealBase});
    auto result = LSPFileUpdates::computeAffectedSetForSlowPath(*h.gs, *config, updates);

    CHECK_FALSE(result.exceededCap);               // SEAL_Base defined-in-edit -> not sealed-capped
    CHECK(contains(result.files, h.fSealMatcher)); // the matcher naming SEAL_Base is reached
}

// CAP H4 (class-alias re-point — the alias-DEFINITION side, the four surviving cap holes): editing a
// file that DEFINES a static-field class alias (`P2AliasA = P2A`) must CAP. Re-resolving that file
// can silently re-point the alias — its RHS text changing (`X = A` -> `X = B`, the repoint_* /
// alias_slow survivors) or a bare-constant RHS re-resolving through a flipped superclass in the SAME
// edit (`X = SLOT`, the rebind_super_bareconst survivor). Class aliases are excluded from
// retypecheckableSymbolHashes, so the re-point contributes NOTHING to changedNames and roots neither
// target; a file naming ONLY the alias token then escapes {name-mention ∪ ancestor closure}. So the
// bounded set cannot be proven complete regardless of what the edit adds to
// changedNames/changedSymbols — here nothing (the invisible re-point) — and H4 must cap on the
// alias-definition-in-edit signal alone.
TEST_CASE("ComputeAffectedSetClassAliasDefinedInEditCaps") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts(); // generous size cap: the cap here is the class-alias cap, not size
    auto config = makeAffConfig(opts);

    // Edit alias.rb (defines P2AliasA = P2A). Empty changedNames/changedSymbols models the invisible
    // re-point (plus, in the survivors, a piggybacked unrelated class that roots nothing reaching the
    // alias users). H4 must still cap.
    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fAlias}, {}, {});
    CHECK(result.exceededCap);
}

// CAP H4 BITES / non-vacuity: editing a file that defines NO class alias (the clean safe_a.rb) with
// the SAME empty inputs must NOT cap — proving H4 keys on the alias DEFINITION being in the edited
// file, not merely on some class alias existing elsewhere in the workspace. Isolates the H4 cap as
// the cause of the cap above (rather than e.g. the size or dangling-binder guards firing for both).
TEST_CASE("ComputeAffectedSetClassAliasCapIsDefinitionSpecific") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    auto aliasEdit = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fAlias}, {}, {});
    auto cleanEdit = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fSafeA}, {h.hSafeA}, {h.SafeA});
    CHECK(aliasEdit.exceededCap);       // alias.rb defines the class alias P2AliasA -> capped
    CHECK_FALSE(cleanEdit.exceededCap); // safe_a.rb defines only a class (no alias) -> bounded
}

// CAP H4 via the slow-path entry point (the shape the four survivors actually take): a didChange to
// an alias-defining file, derived end-to-end by computeAffectedSetForSlowPath, must CAP even though
// the class-alias re-point contributes nothing to the derived changedNames/changedSymbols.
TEST_CASE("ComputeAffectedSetForSlowPathClassAliasDefinedInEditCaps") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    // alias.rb's OLD usages named P2A (its RHS). The re-point is invisible to the file hash, so the
    // derived changedNames is empty; H4 caps on the alias-definition-in-edit signal alone.
    auto updates = makeSlowPathEdit(h.fAlias, "alias.rb", {h.hA});
    auto result = LSPFileUpdates::computeAffectedSetForSlowPath(*h.gs, *config, updates);
    CHECK(result.exceededCap); // <-- alias-definition-in-edit -> full-slow-path fallback
}

} // namespace sorbet::realmain::lsp::test
