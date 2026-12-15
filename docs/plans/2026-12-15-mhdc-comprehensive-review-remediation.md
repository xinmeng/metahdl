# mhdlc Comprehensive Review Remediation Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Project override:** do not create git commits. The worktree has existing uncommitted user work; only edit files listed by each task. Development execution is delegated to `@dev-executor` per `AGENTS.md`.

**Goal:** Fix the seven Major findings from the 2026-12-15 whole-compiler review, close their regression-test gaps, synchronize documentation, and pass the full serial regression.

**Architecture:** Keep the existing compiler pipeline and add narrowly scoped fixes: driver dependency/output safety, inference constraint scope/type identity, lowering fail-closed behavior for unsupported instance-array/include/generate interactions, and diagnostic deduplication. Each fix is locked by a failing test before implementation.

**Tech Stack:** C++20 (mhdlc, vendored slang CST), CMake/Ninja build, Catch2 unit tests, shell regression runners, Verilator lint gate, org-mode user manual.

**Spec:** `docs/workbook.org`, section `编译器：全面 Review 发现的问题（2026-12-15）` (items 1–9). The review findings and exact scenarios are also reproduced in the tasks below.

## Global Constraints

- Do not commit, push, or create tags. Leave all changes uncommitted.
- Follow TDD: add or update the failing test first, run it to observe the documented failure, then implement the minimal fix, then rerun the test.
- Build command: `cmake --build build -j8` from `/Users/zh0019/.data/works/m/metahdl/src/wt/slang_mhdlc`.
- Targeted unit binary: `./build/tests/slang-mhdlc/mhdlc_tests`.
- Full serial regression: `ctest --test-dir build --output-on-failure`; required result 44/44.
- Generated SystemVerilog for every new positive case must pass the shared Verilator gate (`tests/slang-mhdlc/verilator_lint.sh`).
- Negative cases must exit non-zero, report the expected diagnostic code, and emit no output files.
- `tests/` is a separate local git repository; edit files there but do not commit.
- Do not modify vendored `slang/`, `slang_mhdlc_py`, `pyslang`, `analysis_dispatch.cpp`, `options.cpp`, or `main.cpp` for the compiler fixes; design-analysis mode must remain unaffected.
- Update `docs/user_manual/org/metahdl_doc.org`, rebuild `metahdl_doc.tex` / `metahdl_doc.pdf`, and sync `docs/user_manual/metahdl_doc.pdf` in the documentation task.
- Update `docs/workbook.org` TODO statuses and append the final development record in the documentation task.

---

### Task 1: Driver deferred dependency resolution

**Files:**
- Modify: `mhdlc/src/driver.cpp` (`compileMetaHDL` deferred-dependency loop around line 824).
- Test: `tests/slang-mhdlc/parameter/driver/run_test.sh`.

**Interfaces:**
- Consumes: `Compiler::knownModules_`, `Compiler::moduleDb_`, `DependencyRef`.
- Produces: deferred dependencies that are satisfied by modules loaded later in the same compilation no longer report `mhdl::driver.missing-module`.

- [ ] **Step 1: Add the failing driver regression**

Append this block after the existing module-summary tests in `tests/slang-mhdlc/parameter/driver/run_test.sh`:

```bash
# A later-loaded SV file can define a module needed by an earlier deferred
# dependency. Both orderings must compile.
mkdir -p "$MHDL/defer"
cat > "$MHDL/defer/dep.sv" <<'DEPEOF'
module dep(input logic i, output logic o);
  assign o = i;
endmodule

module xmod(input logic i, output logic o);
  assign o = i;
endmodule
DEPEOF

cat > "$MHDL/defer_x_first.mhdl" <<'MHDL1EOF'
input  a;
output b;
output c;

xmod u_xmod (.i(a), .o(b));
dep  u_dep  (.i(b), .o(c));
MHDL1EOF

cat > "$MHDL/defer_dep_first.mhdl" <<'MHDL2EOF'
input  a;
output b;
output c;

dep  u_dep  (.i(a), .o(b));
xmod u_xmod (.i(b), .o(c));
MHDL2EOF

for case_name in defer_x_first defer_dep_first; do
  mkdir -p "$SV/$case_name"
  set +e
  run_logged /dev/null "$LOG/$case_name.err" \
    "$BIN" -CL -mb "$MHDL" -ib "$MHDL/defer" -o "$SV/$case_name" "$case_name.mhdl"
  rc=$?
  set -e
  test "$rc" -eq 0
  test -f "$SV/$case_name/$case_name.sv"
  if grep -q 'missing-module' "$LOG/$case_name.err"; then
    cat "$LOG/$case_name.err" >&2
    exit 1
  fi
  lint_driver_sv "$case_name" "$case_name" "$SV/$case_name/$case_name.sv" \
    "$MHDL/defer/dep.sv"
done
```

- [ ] **Step 2: Run the test and verify the failure**

Run:

```bash
bash tests/slang-mhdlc/parameter/driver/run_test.sh --build
```

Expected before the fix: `defer_x_first` fails with exit 1 and stderr contains
`cannot find MetaHDL or SystemVerilog source for module 'xmod' [mhdl::driver.missing-module]`.

- [ ] **Step 3: Implement the fix**

In the deferred-dependency loop, treat a module that became known during the
first pass as satisfied, exactly like a known interface:

```cpp
for (const auto& dependency : deferredDependencies) {
  if (knownModules_.contains(dependency.moduleName) ||
      moduleDb_.findInterface(dependency.moduleName) != nullptr)
    continue;
  if (hierarchyDepthExceeded(dependency))
    continue;
  reportError("mhdl::driver.missing-module",
              "cannot find MetaHDL or SystemVerilog source for module '" +
                  dependency.moduleName + "'",
              dependency.location, &parsed->sourceManager());
  dependencyFailed = true;
}
```

Do not change `ensureDependency`; it already accepts known modules.

- [ ] **Step 4: Rerun the driver suite**

Run:

```bash
bash tests/slang-mhdlc/parameter/driver/run_test.sh --build
ctest --test-dir build -R '^driver$' --output-on-failure
```

Expected: both new cases pass; existing driver cases still pass.

---

### Task 2: `metahdl outfile` path safety

**Files:**
- Modify: `mhdlc/src/driver.cpp` (`Compiler::writeOutput` around line 540).
- Test: `tests/slang-mhdlc/parameter/driver/run_test.sh`.

**Interfaces:**
- Consumes: `MetaHDLVariables::outfile`, `Compiler::outputDirectoryFor`.
- Produces: fatal diagnostic `mhdl::driver.outfile` when `outfile` contains a path component or is absolute; no file is written outside `-o`.

- [ ] **Step 1: Add the failing security regression**

Append to `tests/slang-mhdlc/parameter/driver/run_test.sh`:

```bash
# outfile names a file, never a path: traversal and absolute values fail closed.
mkdir -p "$SV/outfile_safe"
cat > "$MHDL/outfile_escape.mhdl" <<'OUTFILEEOF'
input i;
output o;
assign o = i;

metahdl outfile = "../escape";
OUTFILEEOF

set +e
run_logged /dev/null "$LOG/outfile_escape.err" \
  "$BIN" -CL -mb "$MHDL" -o "$SV/outfile_safe" outfile_escape.mhdl
rc=$?
set -e
test "$rc" -eq 1
grep -q '\[mhdl::driver.outfile\]' "$LOG/outfile_escape.err"
test ! -e "$SV/escape.sv"
test ! -e "$SV/outfile_safe/../escape.sv"
```

- [ ] **Step 2: Run the test and verify the failure**

Run:

```bash
bash tests/slang-mhdlc/parameter/driver/run_test.sh --build
```

Expected before the fix: the compiler exits 0 and writes
`$SV/escape.sv` (one directory above `-o`).

- [ ] **Step 3: Implement the path check**

Add a local helper above `Compiler::writeOutput`:

```cpp
namespace {

bool isSafeOutfileName(const std::string& name) {
  if (name.empty() || name == "." || name == "..")
    return false;
  if (name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos)
    return false;
  return true;
}

} // namespace
```

At the start of `writeOutput`, before constructing the output path:

```cpp
if (!isSafeOutfileName(variables.outfile)) {
  reportError("mhdl::driver.outfile",
              "metahdl outfile must be a file name without path components; got '" +
                  variables.outfile + "'");
  return false;
}
```

- [ ] **Step 4: Rerun the driver suite**

Run:

```bash
bash tests/slang-mhdlc/parameter/driver/run_test.sh --build
ctest --test-dir build -R '^driver$' --output-on-failure
```

Expected: the new case fails closed; existing `renamed_file` / `stage_out`
cases still pass.

---

### Task 3: Procedure-local operand widths in mixed expressions

**Files:**
- Modify: `mhdlc/include/mhdlc/infer/width.hh` (`WidthConstraint`), `mhdlc/src/infer/infer.cpp` (`recordConstraint`, fixed-point preparation).
- Test: `tests/slang-mhdlc/infer/infer_width_test.cpp`.

**Interfaces:**
- Consumes: `Scope::localNames()`, `Scope::localType(name)`, persistent `ModuleIR::moduleScope`.
- Produces: `WidthConstraint::localTypes` (persistent map) and persistent constraint scopes; procedure-local widths participate in Phase A.

- [ ] **Step 1: Add the failing width regression**

Add to `tests/slang-mhdlc/infer/infer_width_test.cpp`:

```cpp
TEST_CASE("procedure-local operands keep their width in mixed expressions",
          "[infer][width][locals]") {
  MetaHDLParser parser(
      "input [3:0] a;\n"
      "input [3:0] b;\n"
      "output y;\n"
      "always @* begin\n"
      "  logic [7:0] temp;\n"
      "  temp = a;\n"
      "  y = temp | b;\n"
      "end\n",
      "widths_procedure_local.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  InferredModule inferred = inferModule(unit, "widths_procedure_local", fixture.db());
  std::string summary;
  for (const auto& diagnostic : inferred.diagnostics)
    summary += diagnostic.code + " " + diagnostic.message + "\n";
  INFO(summary);

  REQUIRE(inferred.findSignal("y"));
  CHECK(inferred.findSignal("y")->width.constantValue() == 8);
  CHECK_FALSE(hasErrors(inferred.diagnostics));
}
```

- [ ] **Step 2: Run the test and verify the failure**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[infer][width][locals]"
```

Expected before the fix: the assertion fails because `y` is 4 bits wide.

- [ ] **Step 3: Preserve local declarations in constraints**

Extend `WidthConstraint`:

```cpp
/// Procedure-local declarations visible when the assignment was recorded.
/// The map outlives the walker and is used to build a persistent evaluation
/// scope for the width fixed point.
std::map<std::string, const slang::syntax::DataTypeSyntax*> localTypes;
```

In `recordConstraint`, after choosing `constraint.scope`, walk the live scope
chain up to the module scope and copy local declarations:

```cpp
for (const Scope* current = &scope; current && !current->isModuleScope();
     current = current->parent()) {
  for (const auto& name : current->localNames()) {
    if (const DataTypeSyntax* type = current->localType(name))
      constraint.localTypes.try_emplace(name, type);
  }
}
```

After `collectNetGraph` and generate inference, create persistent scopes before
the fixed point:

```cpp
std::vector<std::unique_ptr<Scope>> constraintScopes;
for (auto& constraint : constraints) {
  if (constraint.localTypes.empty() ||
      (constraint.scope && constraint.scope->isGenerateScope()))
    continue;
  auto scope = std::make_unique<Scope>(result.ir.moduleScope.get());
  for (const auto& [name, type] : constraint.localTypes)
    scope->addLocal(name, type);
  constraint.scope = scope.get();
  constraintScopes.push_back(std::move(scope));
}
```

Keep this vector alive until inference returns (next to `generateScopes`).

- [ ] **Step 4: Rerun width and oracle suites**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[infer][width][locals]"
./build/tests/slang-mhdlc/mhdlc_tests "[infer][width]"
./build/tests/slang-mhdlc/mhdlc_tests "[infer][oracle]"
ctest --test-dir build -R '^(infer-width|infer-oracle|infer-direction|infer-generate)$' --output-on-failure
```

Expected: new case passes; existing local/oracle behavior unchanged.

---

### Task 4: Local versus package canonical type identity

**Files:**
- Modify: `mhdlc/src/infer/net_graph.cpp` (`sameTypeState`), `mhdlc/src/infer/infer.cpp` (`sameUnpackedValueType`, local TypeState creation).
- Test: `tests/slang-mhdlc/infer/infer_direction_test.cpp`.

**Interfaces:**
- Consumes: `TypeState::canonicalName`, `TypeState::canonicalPackage`, `Scope::hasLocalTypedef`.
- Produces: local typedef canonical names namespaced as `module:<module>::<name>`; package identity requires exact `canonicalPackage` equality.

- [ ] **Step 1: Add the failing type-identity regression**

Add to `tests/slang-mhdlc/infer/infer_direction_test.cpp`:

```cpp
TEST_CASE("a local unpacked typedef is not the package typedef with the same name",
          "[infer][direction][unpacked][negative]") {
  const std::string source =
      "typedef struct {\n"
      "  logic [11:0] word;\n"
      "} frame_t;\n"
      "input  unpacked_alias_pkg::frame_t pkg_in;\n"
      "output frame_t local_out;\n"
      "assign local_out = pkg_in;\n";
  MetaHDLParser parser(source, "unpacked_local_vs_package.mhdl");
  auto& unit = parser.module();
  INFO(parser.diagnosticSummary());
  REQUIRE_FALSE(parser.hasErrors());

  InferFixture fixture;
  REQUIRE(fixture.db().find("unpacked_alias_ip") != nullptr);
  InferredModule inferred =
      inferModule(unit, "unpacked_local_vs_package", fixture.db());
  std::string summary;
  for (const auto& diagnostic : inferred.diagnostics)
    summary += diagnostic.code + " " + diagnostic.message + "\n";
  INFO(summary);

  CHECK(hasCode(inferred.diagnostics, "mhdl::infer.unpacked-assignment"));
  CHECK(hasErrors(inferred.diagnostics));
}
```

The local and package types are deliberately both 12 bits wide but have
different member layouts, so the test isolates type identity rather than
width conflict.

- [ ] **Step 2: Run the test and verify the failure**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[infer][direction][unpacked][negative]"
```

Expected before the fix: no `unpacked-assignment` error (possibly only a
width-conflict warning).

- [ ] **Step 3: Implement exact canonical identity**

When a TypeState is built from a declaration whose unqualified type is a module
local typedef, set its canonical name to
`"module:" + moduleName + "::" + decl.typeName` and keep the package empty.
Do the same for local member descriptors used by unpacked validation.

Change both type comparisons so a missing package no longer matches a
non-empty package:

```cpp
if (!lhs.canonicalPackage.empty() || !rhs.canonicalPackage.empty())
  return lhs.canonicalPackage == rhs.canonicalPackage;
```

Keep the existing name/package matching for two package types and for two local
types with the same namespaced canonical name.

- [ ] **Step 4: Rerun typed/unpacked tests**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[infer][direction][unpacked]"
./build/tests/slang-mhdlc/mhdlc_tests "[infer][direction][typed]"
ctest --test-dir build -R '^infer-direction$' --output-on-failure
```

Expected: local/package mismatch errors; local alias and package alias
same-type copies still pass.

---

### Task 5: Instance arrays with MetaHDL connection rules

**Files:**
- Modify: `mhdlc/src/lower/lower.cpp` (instance-array branch around line 1070), `mhdlc/src/lower/lower_generate.cpp` (same rule for generated instances).
- Test: `tests/slang-mhdlc/syntax/lower_inst_test.cpp`, `tests/slang-mhdlc/syntax/golden/cases.conf`, new golden mhdl input.

**Interfaces:**
- Consumes: `InferredInstance::connections`, `InstanceConnection::expr`, `unconnected`.
- Produces: fatal `mhdl::lower.instance-array` when an instance array uses default/rule/implicit/bare connections that require scalar expansion.

- [ ] **Step 1: Add failing lowering tests**

Add sections to `tests/slang-mhdlc/syntax/lower_inst_test.cpp` covering:

```cpp
SECTION("instance arrays reject connection rules") {
  const std::string source =
      "moda u[1:0] ( pfx_ + );\n";
  // Existing lowering helper: expect LowerError / runCompiler failure with
  // [mhdl::lower.instance-array] and no output file.
}

SECTION("instance arrays reject regex connection rules") {
  const std::string source =
      "moda u[1:0] ( \"s/i/in/g\" );\n";
}

SECTION("instance arrays reject implicit default expansion") {
  const std::string source =
      "moda u[1:0] ();\n";
}
```

Use the existing `lowerText` / compiler-run helpers in that file; assert the
diagnostic code and absent output rather than generated text.

- [ ] **Step 2: Run the tests and verify the failures**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[lower][inst][array]"
```

Expected before the fix: all three currently compile and emit invalid or
semantically different SV.

- [ ] **Step 3: Implement fail-closed behavior**

Add one helper shared by both lowering paths:

```cpp
bool instanceArrayRequiresScalarExpansion(const infer::InferredInstance& instance) {
  return std::any_of(instance.connections.begin(), instance.connections.end(),
                     [](const infer::InstanceConnection& connection) {
                       return connection.unconnected || connection.expr == nullptr;
                     });
}
```

Before preserving an instance array in `lower.cpp` and `lower_generate.cpp`:

```cpp
if (isInstanceArray(instance) && instanceArrayRequiresScalarExpansion(instance)) {
  throw LowerError(Diagnostic{
      "mhdl::lower.instance-array",
      "instance array '" + instanceName +
          "' uses MetaHDL connection rules or implicit defaults; expand it into scalar instances or use explicit .port(actual) connections",
      member->getFirstToken().location()});
}
```

- [ ] **Step 4: Add a golden negative case**

Create `tests/slang-mhdlc/syntax/golden/mhdl/instance_array_rules.mhdl`:

```verilog
moda u[1:0] ( pfx_ + );
```

Add to `cases.conf`:

```text
instance_array_rules|instance_array_rules.mhdl|-CL -ib @IP@ @error:mhdl::lower.instance-array@||moda.sv
```

- [ ] **Step 5: Run lowering and golden suites**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[lower][inst]"
ctest --test-dir build -R '^(lower-inst|golden)$' --output-on-failure
```

Expected: new cases fail closed; existing legal explicit instance-array cases
still pass.

---

### Task 6: `include_mode preserve` module-item declarations

**Files:**
- Modify: `mhdlc/src/lower/lower.cpp` (preserve-include scan) and/or `mhdlc/src/lower/decl_emit.cpp` (`includedLocation` filters).
- Test: `tests/slang-mhdlc/syntax/e2e_compile_test.cpp`, optional golden negative.

**Interfaces:**
- Consumes: `EmitContext` include-location data, `includedLocation(location, ctx)`.
- Produces: fatal `mhdl::lower.preserved-include` when a preserved include contains a port/net/nonport declaration; parameters/typedefs/functions/instances/statements keep current filtered behavior.

- [ ] **Step 1: Add the failing include regression**

Add to `tests/slang-mhdlc/syntax/e2e_compile_test.cpp`:

```cpp
TEST_CASE("preserved includes reject module-item declarations",
          "[e2e][compile][include][negative]") {
  E2ECompileTree tree("preserve_include_decl");
  const fs::path mb = tree.mbRoot();
  std::ofstream(mb / "defs.vh")
      << "input [7:0] bus_a;\n";
  std::ofstream(mb / "top.mhdl")
      << "metahdl include_mode preserve;\n"
      << "`include \"defs.vh\"\n"
      << "output o;\n"
      << "assign o = bus_a[0];\n";

  mhdlc::Options options;
  options.mhdlBase = mb.string();
  options.outputBase = tree.outRoot().string();
  options.files = {"top.mhdl"};
  REQUIRE(mhdlc::runCompiler(options) != 0);
  REQUIRE_FALSE(fs::exists(tree.outRoot() / "top.sv"));
}
```

Adapt the tree helper names to the existing test utility; preserve the
semantic: preserve include + input declaration is fatal and emits no SV.

- [ ] **Step 2: Run the test and verify the failure**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[e2e][compile][include][negative]"
```

Expected before the fix: compiler succeeds and writes invalid SV that repeats
the port and replays the include at file scope.

- [ ] **Step 3: Implement fail-closed preserve-include validation**

During lowering, when an included member is in preserve mode and its syntax
kind is `PortDeclarationSyntax`, `DataDeclarationSyntax`,
`NetDeclarationSyntax`, or `MetaHDLNonPortDeclarationSyntax`, throw:

```cpp
LowerError(Diagnostic{
    "mhdl::lower.preserved-include",
    "preserved include '" + includeName + "' declares module ports/nets; preserve only parameters, typedefs, functions, instances or statements",
    member->getFirstToken().location()})
```

Keep the existing `includedLocation` filters for parameters/typedefs. Do not
silently synthesize ports/signals from preserved includes.

- [ ] **Step 4: Run include and e2e tests**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[e2e][compile][include]"
ctest --test-dir build -R '^(e2e-compile|e2e-basic|preprocess-expand|golden)$' --output-on-failure
```

Expected: new negative fails closed; existing preserve parameter/typedef cases
and nested include tests pass.

---

### Task 7: EVAR ordering for generate-contained ff/fsm

**Files:**
- Modify: `mhdlc/src/lower/lower_generate.cpp` (`orderBase` around line 288).
- Test: `tests/slang-mhdlc/control/lower_generate_test.cpp`.

**Interfaces:**
- Consumes: `GenerateNodeIR` / generate member source order, `ControlIR::order`.
- Produces: generated ff/fsm inside a generate construct see only controls declared before that construct.

- [ ] **Step 1: Add the failing generate control test**

Add to `tests/slang-mhdlc/control/lower_generate_test.cpp`:

```cpp
TEST_CASE("a control after a generate loop does not apply to its ff blocks",
          "[lower][generate][control]") {
  const std::string source =
      "input clock;\n"
      "input reset_n;\n"
      "input [3:0] d;\n"
      "output [7:0] q;\n"
      "for (genvar i = 0; i < 2; i++) begin : g\n"
      "  ff;\n"
      "  q[i], d, 1'b0;\n"
      "endff\n"
      "end\n"
      "metahdl clock = \"clk2\";\n";
  // Lower with the existing generate helper and assert the generated
  // always_ff inside `for (...)` uses `clock`, while a trailing ff block
  // uses `clk2`.
}
```

If the suite already has a compile-and-search helper, use it and assert:

```cpp
CHECK(sv.find("always_ff @(posedge clock or negedge reset_n)") !=
      std::string::npos);
CHECK(sv.find("always_ff @(posedge clk2") == std::string::npos);
```

- [ ] **Step 2: Run the test and verify the failure**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[lower][generate][control]"
```

Expected before the fix: the generate ff uses `clk2`.

- [ ] **Step 3: Clamp generate control order**

Replace the global `orderBase = max(control.order)+1` calculation with an
order base derived from the generate construct's own source/member order.
The generated body must pass `constructOrder + member.index` to
`appendFfBlock` / `appendFsmBlock`, not a value after all module controls.

- [ ] **Step 4: Run generate and control suites**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[lower][generate]"
ctest --test-dir build -R '^(lower-generate|infer-generate|infer-control)$' --output-on-failure
```

Expected: generate ff uses the earlier/default control; controls after the
construct still apply to later module-level blocks.

---

### Task 8: Regex connection-rule diagnostic deduplication

**Files:**
- Modify: `mhdlc/src/infer/net_graph.cpp` (invalid rule diagnostics around lines 244–275).
- Test: `tests/slang-mhdlc/infer/regex_syntax_test.cpp` or `infer_direction_test.cpp`.

**Interfaces:**
- Consumes: connection-rule compile results.
- Produces: one `mhdl::infer.bad-connection-rule` / regex diagnostic per invalid rule, independent of the number of connections.

- [ ] **Step 1: Add the failing diagnostic-count test**

Add a test that instantiates a module with at least eight default ports and
declares one invalid rule such as `"s/(/"`. Assert:

```cpp
const auto diagnostics = findAll(inferred.diagnostics,
                                 "mhdl::infer.bad-connection-rule");
CHECK(diagnostics.size() == 1);
```

Use the actual existing diagnostic code for malformed/invalid regex rules.

- [ ] **Step 2: Run the test and verify the failure**

Run the targeted regex tag. Expected before the fix: one diagnostic per port
(eight or more identical errors).

- [ ] **Step 3: Move diagnostics to rule compilation**

Report compile/parse failures once when the rule is processed, and keep
per-connection reporting only for runtime match failures. Use a
`std::set<std::string>` keyed by rule text if the rule is attempted multiple
times in one module.

- [ ] **Step 4: Run regex and direction suites**

Run:

```bash
./build/tests/slang-mhdlc/mhdlc_tests "[infer][regex]"
./build/tests/slang-mhdlc/mhdlc_tests "[infer][direction]"
ctest --test-dir build -R '^(regex-syntax|infer-direction)$' --output-on-failure
```

---

### Task 9: Documentation, coverage audit, and stale README sync

**Files:**
- Modify: `mhdlc/README.md`.
- Modify: `docs/user_manual/org/metahdl_doc.org` (and rebuilt tex/pdf).
- Modify: `docs/workbook.org` (TODO status and final development record).
- Create: `tests/slang-mhdlc/syntax/autogen/mhdl/t_struct_unpacked.mhdl`.
- Modify: `tests/slang-mhdlc/syntax/autogen/coverage_audit.md`, `tests/slang-mhdlc/syntax/autogen/README.md`.
- Test: `tests/slang-mhdlc/syntax/golden/cases.conf` plus one `-verilog` unpacked negative case.

**Interfaces:**
- Consumes: final behavior from Tasks 1–8.
- Produces: documentation and coverage inventories that match the current compiler.

- [ ] **Step 1: Add the autogen positive case**

Create `tests/slang-mhdlc/syntax/autogen/mhdl/t_struct_unpacked.mhdl`:

```verilog
typedef struct {
  logic [7:0] hdr;
  logic [3:0] body;
} frame_t;

typedef union {
  logic [15:0] wide;
  logic [7:0]  narrow;
} data_u;

input  frame_t din;
input  data_u  uin;
output frame_t dout;
output data_u  uout;
output [7:0] hdr_o;

assign dout = din;
assign uout = uin;
assign hdr_o = din.hdr;
```

Update `coverage_audit.md` S6 to:

```text
| S6 | struct/union unpacked | `struct_union` | ✓ | `t_struct_unpacked`：接受并给出 `mhdl::infer.unpacked-type` warning；宽度/整体拷贝/成员访问按 packed 规则 |
```

Update the autogen README feature row and case count.

- [ ] **Step 2: Add the Verilog-2001 negative case**

Create `tests/slang-mhdlc/syntax/golden/mhdl/unpacked_verilog.mhdl` using the
local unpacked typedef from `unpacked_types.mhdl`, and add:

```text
unpacked_verilog|unpacked_verilog.mhdl|-CL -verilog @error:mhdl::verilog-unsupported@||
```

- [ ] **Step 3: Update `mhdlc/README.md`**

Replace the stale test inventory:
- Catch2 filter groups: 26 (add `regex-syntax`, `parameter-domain`, `infer-generate`, `lower-generate`, `dwc-macros`).
- Golden: 47 manifest cases (44 byte snapshots + 3 `@error` cases; now includes interface, generate, MDA, typed/unpacked, and negative diagnostics).
- Mention that golden/SVUG/autogen/e2e outputs are Verilator-linted.

- [ ] **Step 4: Update the user manual**

Add/adjust:
- `metahdl outfile` must be a file name without path components; path traversal/absolute values fail with `mhdl::driver.outfile`.
- Instance arrays support explicit `.port(actual)` connections; MetaHDL connection rules/implicit defaults inside an instance array fail with `mhdl::lower.instance-array`.
- Preserved includes may contain parameters/typedefs/functions/instances/statements, but module port/net declarations fail with `mhdl::lower.preserved-include`.
- Generate-contained ff/fsm controls follow the generate construct's source position; later controls do not apply retroactively.
- Known Limitations: unpacked typed constructs are rejected in Verilog-2001 mode by the existing typed-declaration guard.
- Token Concatenation section: document the `` `` `` lexer-boundary paste. `` `` `` marks the end of one expanded token and the start of the next, so `i_`A``_i` concatenates the prefix, the expansion of `` `A ``, and the suffix into `i_3_i`. Include the user example:

```verilog
`define A 3

assign i_`A``_i = 1;       // assign i_3_i = 1;
```

- Keep the existing unpacked struct/union description and design-analysis-mode isolation note.

Rebuild and sync the manual:

```bash
cd docs/user_manual/org
python3 -c 'import pty,sys; sys.exit(pty.spawn(["make","metahdl_doc.pdf"]))'
cp metahdl_doc.pdf ../metahdl_doc.pdf
```

- [ ] **Step 5: Update workbook**

- Mark `编译器：SVUG 套件暴露的限制` item 5 `[X]` with the unpacked implementation evidence.
- Mark every fixed item in `编译器：全面 Review 发现的问题（2026-12-15）` `[X]`; leave unfixed minor/deferred items `[ ]` with reasons.
- Append a development record covering: implementation summary, diagnostics, tests added, manual PDF page count, and full serial ctest result.

---

### Task 10: Final verification and review report

**Files:**
- No source changes unless a final review finds a defect.
- Write final status to `/tmp/mhdc_review_remediation_report.md`.

**Interfaces:**
- Consumes: all changes from Tasks 1–9.
- Produces: verified full regression and a concise summary for the user.

- [ ] **Step 1: Build and run targeted suites**

```bash
cmake --build build -j8
ctest --test-dir build -R '^(options|input-resolver|ib-parser|module-db|mhdl-pp|mhdl-parser|infer-ir|infer-direction|regex-syntax|infer-width|infer-oracle|infer-params|parameter-domain|infer-fsm|infer-control|infer-generate|lower-skeleton|lower-ff|lower-fsm|lower-inst|lower-generate|lower-fidelity|lower-verilog|metahdl-vars|e2e-compile|dwc-macros|driver|e2e-basic|golden|autogen|svug|analysis-dispatch|analysis-regression|analysis-python)$' --output-on-failure
```

- [ ] **Step 2: Run the full serial regression**

```bash
ctest --test-dir build --output-on-failure
```

Required result: 44/44 tests pass.

- [ ] **Step 3: Verify no forbidden files changed**

```bash
git status --short
git -C tests status --short
git diff --stat
```

Confirm no changes under `slang/`, `slang_mhdlc_py`, `pyslang`, or analysis dispatch files.

- [ ] **Step 4: Write the final report**

Record:
- fixed findings (frontend/inference/lowering),
- tests added per finding,
- remaining minor findings and test gaps (from the four review reports) that were intentionally deferred,
- full ctest result and manual PDF page count.

Do not commit.

