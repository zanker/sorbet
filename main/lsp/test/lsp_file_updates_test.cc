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
    core::ClassOrModuleRef M, A, B, C, E;
    core::WithoutUniqueNameHash hA, hB, hC, hE, hAliasA;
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

    return h;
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

// ---- Phase 2 (dossier 01, §6/§8, blockers B2/B3): computeAffectedSet ---------------------------

// B2: editing a class must pull in files that USE its (transitive) subclasses, even though those
// files never name the edited class. This is the ancestor/mixin back-edge the one-hop fan-out lacks.
TEST_CASE("ComputeAffectedSetAncestorClosureReachesSubclassUsers") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts(); // cap = 2 * 100 -> no cap here
    auto config = makeAffConfig(opts);

    // Edit a.rb (defines P2A). changedSymbols = {P2A}; changedNames = {P2A} (as the slow path glue
    // would derive). No file's usages contain P2A, so the one-hop fan-out alone reaches nobody.
    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fa}, {h.hA}, {h.A});

    CHECK_FALSE(result.exceededCap);
    // The edited file, the files defining the transitive subclasses, and the files that USE those
    // subclasses (by name only) are all present.
    CHECK(contains(result.files, h.fa));    // seed (edited)
    CHECK(contains(result.files, h.fb));    // defines P2B < P2A
    CHECK(contains(result.files, h.fc));    // defines P2C < P2B
    CHECK(contains(result.files, h.fUseB)); // uses P2B (never names P2A)  <-- the B2 win
    CHECK(contains(result.files, h.fUseC)); // uses P2C (never names P2A)  <-- the B2 win
    // Unrelated subtree is untouched.
    CHECK_FALSE(contains(result.files, h.fe));
    CHECK_FALSE(contains(result.files, h.fUseE));
}

// B2 (mixin edge): editing a *module* must reach classes that include it and their subclasses.
TEST_CASE("ComputeAffectedSetMixinBackEdge") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    // Edit a.rb but treat the changed symbol as the module P2M (mixed into P2A).
    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fa}, {}, {h.M});

    CHECK_FALSE(result.exceededCap);
    CHECK(contains(result.files, h.fa));    // defines P2A (includes P2M)
    CHECK(contains(result.files, h.fb));    // P2B < P2A
    CHECK(contains(result.files, h.fc));    // P2C < P2B
    CHECK(contains(result.files, h.fUseB)); // uses P2B
    CHECK(contains(result.files, h.fUseC)); // uses P2C
    CHECK_FALSE(contains(result.files, h.fUseE));
}

// The gate BITES: without the ancestor closure (empty changedSymbols -> bare one-hop fan-out over
// changedNames), the subclass-using files go UNCONTAINED. Proves the closure is load-bearing.
TEST_CASE("ComputeAffectedSetOneHopMissesSubclassUsers") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    // Same edit, but no ancestor roots. changedNames = {P2A}; nobody's usages mention P2A.
    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fa}, {h.hA}, {});

    CHECK_FALSE(result.exceededCap);
    CHECK(contains(result.files, h.fa)); // only the seed
    CHECK_FALSE(contains(result.files, h.fUseB));
    CHECK_FALSE(contains(result.files, h.fUseC));
    CHECK_FALSE(contains(result.files, h.fb));
    CHECK_FALSE(contains(result.files, h.fc));
    // The alias-index fold is likewise driven by the visited-class closure: with no roots, the
    // re-exported-constant user is uncontained. Proves the alias index is load-bearing.
    CHECK_FALSE(contains(result.files, h.fUseAlias));
}

// B2 (constant-alias / re-export edge): editing a class must pull in files that reference it ONLY
// through a re-exported constant (`AliasA = A`), even though those files never write the token `A`
// and never subclass it. This is the reviewer's re-exported-constant hole: the resolver dealiases
// the reference before its name/resolve-phase checks (e.g. generic-arity 5045), so a resolver-phase
// property of A propagates to alias users the plain ancestor/one-hop fan-out cannot reach.
TEST_CASE("ComputeAffectedSetReachesReExportedConstantUsers") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts();
    auto config = makeAffConfig(opts);

    // Edit a.rb (defines P2A). changedSymbols = {P2A}; changedNames = {P2A}. use_alias.rb names only
    // P2AliasA, so neither the one-hop fan-out over {P2A} nor the ancestor BFS (the alias is a static
    // field, not a class edge) reaches it — only the reverse-alias index does.
    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fa}, {h.hA}, {h.A});

    CHECK_FALSE(result.exceededCap);
    CHECK(contains(result.files, h.fa));        // seed (edited)
    CHECK(contains(result.files, h.fUseAlias)); // references P2A only via the alias  <-- the fix
    // Unrelated subtree still untouched.
    CHECK_FALSE(contains(result.files, h.fUseE));
    CHECK_FALSE(contains(result.files, h.fe));
}

// The hard cap: an affected set larger than k * lspMaxFilesOnFastPath signals the full-slow-path
// fallback (exceededCap), so a Phase-4 caller never trusts an oversized partial set.
TEST_CASE("ComputeAffectedSetCapTriggersFallback") {
    auto h = buildHierarchy();
    auto opts = makeAffOpts(1); // cap = 2 * 1 = 2; the closure already yields >2 files
    auto config = makeAffConfig(opts);

    auto result = LSPFileUpdates::computeAffectedSet(*h.gs, *config, {h.fa}, {h.hA}, {h.A});
    CHECK(result.exceededCap);
}

} // namespace sorbet::realmain::lsp::test
