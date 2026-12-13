# M2 Typed Connections, Packages, and Interfaces Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make MetaHDL connections type-aware for named struct/union/enum ports, synthesize package imports, and support interface instances with modport validation, automatic same-name connection, parameters, and array dimensions.

**Architecture:** The IB parser builds a per-compilation-unit type table and interface-definition table from package typedefs and `interface` declarations. `ModuleDB` caches both next to module interfaces. Inference attaches named types to declared and inferred nets, unifies them at instance ports, rejects width-only substitutes, and records package dependencies. Lowering prints typed declarations plus deduplicated `import pkg::*;` lines, and prints interface instances before module instances. Verilog mode rejects every typed/interface construct instead of degrading it.

**Tech Stack:** C++17, slang v11 (vendored, MetaHDL-patched), CMake/CTest, bash test runners under the git-ignored `tests/` tree.

**Spec:** `docs/specs/2026-12-11-slang-mhdlc-rewrite-design.md` (§11 M2, "M2 类型化连接与参数规则")

## Global Constraints

- Preserve all M1 behavior for plain `logic`/integer ports and instances. Every task ends with the full `ctest` green.
- Only named or inline packed struct/union/enum types with resolvable packed widths are in scope. Multi-dimensional packed types, unpacked data types, MDA, and unresolved symbolic widths stay errors or `widthUnknown`; never silently coerce a typed port to a same-width `logic` vector.
- Type widths resolve from constants and constant-foldable ranges only. Parameterized widths remain symbolic; do not fold an instance parameter value into a typedef definition.
- A signal connected to a struct/union/enum port must carry the same named type (same type name and same owning package when both are known). Equal bit width is not compatibility.
- Interface connections must be same-type interface instances and the port modport must exist in the interface definition. M2 uses same-name auto-connect or an explicit `.port(inst)` connection; no heuristic prefix/regex matching for interface ports.
- Generated SV must contain deduplicated `import <package>::*;` before the first typed use, or an equivalent qualified name. Prefer imports.
- `-verilog` mode fails closed with `mhdl::verilog-unsupported` (fatal, source-located) for typed ports, typed nets, package imports, interface instances, and interface ports.
- All user-facing diagnostics carry a source location and a stable code: `mhdl::infer.type-mismatch`, `mhdl::infer.unknown-type`, `mhdl::infer.unresolved-interface`, `mhdl::infer.interface-type-mismatch`, `mhdl::infer.modport-mismatch`, `mhdl::infer.interface-array-unresolved`, `mhdl::verilog-unsupported`.
- Generated files stay deterministic: no absolute paths, no checkout paths, no output paths. Tests compile with relative `-mb mhdl`. `-CL` remains opt-in.
- Test sources live under the git-ignored `tests/` tree. Commit product code and docs only; never `git add ../tests`.
- No new third-party dependencies.

---

### Task 1: IB type table, typed port metadata, and interface definitions

**Files:**
- Modify: `mhdlc/include/mhdlc/module_db.hh`
- Modify: `mhdlc/include/mhdlc/ib_parser.hh` (if present; otherwise keep the parser API in `module_db.hh`)
- Modify: `mhdlc/src/ib_parser.cpp`
- Modify: `mhdlc/src/module_db.cpp`
- Test: `../tests/slang-mhdlc/ib_parser_test.cpp`
- Test fixture: `../tests/slang-mhdlc/fixtures/typed_ip.sv`
- Test fixture: `../tests/slang-mhdlc/fixtures/if_ip.sv`

**Interfaces:**
- Produces:

```cpp
namespace mhdlc {

enum class IbTypeKind { Unknown, Integer, Struct, Union, Enum, Named };

struct IbTypeInfo {
  std::string name;        // typedef name
  std::string package;     // owning package, empty for module-local types
  std::string widthExpr;   // packed range text, e.g. "32:0"; empty if unknown
  bool widthUnknown = true;
  IbTypeKind kind = IbTypeKind::Unknown;
};

struct IbModportInfo {
  std::string name;
};

struct IbInterfaceInfo {
  std::string name;
  std::vector<ParamInfo> params;
  std::vector<IbModportInfo> modports;
  std::string sourcePath;
};

struct PortInfo {
  // existing fields...
  bool isTyped = false;          // named or inline struct/union/enum
  std::string typeName;          // typedef name; empty for inline types
  std::string typePackage;       // package owning typeName
  IbTypeKind typeKind = IbTypeKind::Unknown;
  std::string arrayDimExpr;      // unpacked range inner text, e.g. "P_TLPEL_COUNT_PER_Q-1:0"
  bool arrayDimUnknown = false;
};

struct ModuleInterface {
  // existing fields...
  std::vector<IbTypeInfo> types;
  std::vector<IbInterfaceInfo> interfaces;

  const IbTypeInfo* findType(std::string_view name) const;
  const IbInterfaceInfo* findInterface(std::string_view name) const;
};

class ModuleDB {
public:
  const IbTypeInfo* findType(std::string_view name) const;
  const IbInterfaceInfo* findInterface(std::string_view name) const;
};

} // namespace mhdlc
```

- `findType` returns `nullptr` when the name is absent or defined more than once with different `(package, widthExpr)` pairs. `findInterface` returns `nullptr` on duplicate names.
- For `dllp_struct` (DWC `pex16_cx_pl_pkg`): `typeName="dllp_struct"`, `typePackage="pex16_cx_pl_pkg"`, `typeKind=Struct`, `widthExpr="32:0"`, `widthUnknown=false`, `typeText` stays `"dllp_struct"`.
- Port `widthExpr` still carries the resolved numeric range for inference, so existing net-graph width logic keeps working; lowering must skip printing the range for `isTyped` ports (Task 3).
- For interface ports: `PortDir::Interface`, `typeText` = interface name, `typeName` = interface name, `isTyped=false`, `arrayDimExpr` set when the port has an unpacked dimension.

- [ ] **Step 1: Add the metadata types and caches**

Add the structs/fields above to `module_db.hh`. Add `types_` and `interfaces_` maps to `ModuleDB` and merge them in `add()`:

```cpp
void ModuleDB::add(ModuleInterface iface) {
  for (auto& type : iface.types) {
    const std::string name = type.name;
    const std::string package = type.package;
    const std::string width = type.widthExpr;
    auto [it, inserted] = types_.try_emplace(name, std::move(type));
    if (!inserted && (it->second.package != package || it->second.widthExpr != width))
      ambiguousTypes_.insert(name);
  }
  for (auto& ifaceDef : iface.interfaces)
    interfaces_.try_emplace(ifaceDef.name, std::move(ifaceDef));
  interfacesByModule_.emplace(iface.name, std::move(iface));
}
```

`findType` checks `ambiguousTypes_` first.

- [ ] **Step 2: Write failing IB tests**

Fixture `typed_ip.sv` (one package, one enum, one struct, one alias, one module):

```systemverilog
package typed_pkg;
  typedef enum logic [7:0] { A = 8'h00, B = 8'h01 } kind_e;
  typedef struct packed {
    logic [23:0] pyld;
    kind_e       kind;
    logic        valid;
  } frame_s;
  typedef frame_s frame_alias_t;
endpackage

module typed_ip
  import typed_pkg::*;
  (
  input  logic  clk,
  input  frame_s req,
  output frame_s ack,
  output kind_e  kind
);
endmodule
```

`if_ip.sv` (scalar interface ports only; the arrayed case is added in Task 5):

```systemverilog
interface bus_if #(parameter int W = 8) ();
  logic [W-1:0] data;
  modport master_mp (output data);
  modport slave_mp  (input data);
endinterface

interface other_if ();
  logic data;
  modport slave_mp (input data);
endinterface

interface partial_if ();
  logic data;
  modport master_mp (output data);
endinterface

module if_ip (
  bus_if.slave_mp bus
);
endmodule

module bad_mp_ip (
  partial_if.slave_mp bus
);
endmodule
```

Add tests under `[ib-parser][types]`:

```cpp
TEST_CASE("resolves package struct, enum, and alias widths", "[ib-parser][types]") {
  auto typed = mhdlc::parseIbInterface(fixture("typed_ip.sv"), "typed_ip");
  REQUIRE(typed.ports[1].isTyped);
  REQUIRE(typed.ports[1].typeName == "frame_s");
  REQUIRE(typed.ports[1].typePackage == "typed_pkg");
  REQUIRE(typed.ports[1].typeKind == mhdlc::IbTypeKind::Struct);
  REQUIRE(typed.ports[1].widthExpr == "32:0");
  REQUIRE_FALSE(typed.ports[1].widthUnknown);
  REQUIRE(typed.ports[2].widthExpr == "32:0");
  REQUIRE(typed.ports[3].typeKind == mhdlc::IbTypeKind::Enum);
  REQUIRE(typed.ports[3].widthExpr == "7:0");

  auto* frame = typed.findType("frame_s");
  REQUIRE(frame);
  REQUIRE(frame->package == "typed_pkg");
  REQUIRE(frame->widthExpr == "32:0");
  REQUIRE(typed.findType("frame_alias_t")->widthExpr == "32:0");
}

TEST_CASE("collects interface definitions, modports, and scalar ports", "[ib-parser][types]") {
  auto iface = mhdlc::parseIbInterface(fixture("if_ip.sv"), "if_ip");
  REQUIRE(iface.ports[0].dir == mhdlc::PortDir::Interface);
  REQUIRE(iface.ports[0].typeName == "bus_if");
  REQUIRE(iface.ports[0].modport == "slave_mp");
  REQUIRE(iface.ports[0].arrayDimExpr.empty());

  auto* bus = iface.findInterface("bus_if");
  REQUIRE(bus);
  REQUIRE(bus->params.size() == 1);
  REQUIRE(bus->params[0].name == "W");
  REQUIRE(bus->modports.size() == 2);
  REQUIRE(bus->modports[0].name == "master_mp");
  REQUIRE(bus->modports[1].name == "slave_mp");

  auto partial = mhdlc::parseIbInterface(fixture("if_ip.sv"), "bad_mp_ip");
  REQUIRE(partial.ports[0].modport == "slave_mp");
  REQUIRE(partial.findInterface("partial_if")->modports.size() == 1);
}
```

- [ ] **Step 3: Run the new tests and confirm failure**

Run: `ctest --test-dir mhdlc/build -R '^ib-parser$' --output-on-failure`
Expected: compile failure on the new fields or assertion failure.

- [ ] **Step 4: Implement the type table**

In `ib_parser.cpp`, build a local `TypeTable` from the compilation unit before building module interfaces:

1. Walk every `PackageDeclarationSyntax` and collect its name. Walk package members and module members for `TypedefDeclarationSyntax`.
2. Resolve each typedef's `DataTypeSyntax` with a recursive helper:

```cpp
struct ResolvedWidth { std::string expr; bool unknown = true; IbTypeKind kind = IbTypeKind::Unknown; };
ResolvedWidth resolveDataType(const slang::syntax::DataTypeSyntax&, const TypeTable&, int depth);
```

- `IntegerTypeSyntax`: reuse the existing single-packed-dimension width logic (`dimensionWidth` semantics). No dimensions: keyword width (`byte` 8, `shortint` 16, `int`/`integer` 32, `longint`/`time` 64, default 1). Multi-dimensional or non-constant: unknown.
- `ImplicitTypeSyntax`: dimension width, else 1.
- `NamedTypeSyntax`: use the identifier text. Handle a scoped name by taking the final identifier and recording the explicit package prefix. Look up `TypeTable` recursively; missing or recursive cycle: unknown.
- `StructTypeSyntax`/`UnionTypeSyntax`: sum member widths. For each `StructUnionMemberSyntax`, get its `DataDeclarationSyntax`; multiply by the number of declarators (a missing declarator counts as 1). Any member unknown makes the sum unknown.
- `EnumTypeSyntax`: base type width; an omitted base type is 32 bits (`int`).
- Everything else: unknown.

Only emit numeric ranges as `"<width-1>:0"` after constant folding the endpoints. A range endpoint that is not a literal constant (identifier, macro, call) yields `unknown=true`; never guess. `typedef frame_s frame_alias_t;` follows the alias and keeps `kind=Struct`.

3. Build `IbTypeInfo` entries with the owning package name. Store them in `ModuleInterface::types` for every module parsed from that CU. Module-local typedefs get an empty package.
4. In `buildInterface`, for each port whose type is `NamedType`:
   - Set `typeText` exactly as today (the source type text, including `pkg::type` if written).
   - Set `typeName` to the final identifier.
   - Look up the type table by final identifier. If found: set `isTyped=true`, `typeKind`, `typePackage`, `widthExpr=info.widthExpr`, `widthUnknown=info.widthUnknown`.
   - If not found: `isTyped=true`, `typeKind=Unknown`, `widthUnknown=true`, `widthExpr` empty. Keep emitting the named type text.
   - For inline `StructType`/`UnionType`/`EnumType`: `isTyped=true`, `typeName` empty, `typeKind` set, resolve width with `resolveDataType`; `typeText` remains the inline source text.
   - For `logic`/integer/implicit: `isTyped=false`; behavior unchanged.
5. Packed dimensions are the type's packed range; do not put them in `widthExpr` twice. Unpacked dimensions after the declarator name go to `arrayDimExpr` (inner text, no brackets); if not a single simple range, set `arrayDimUnknown=true`.
6. Collect interface definitions from the CU: `InterfaceDeclarationSyntax` name, parameter declarations (reuse the parameter extraction used for modules), and every `ModportDeclarationSyntax` item name. Store in `ModuleInterface::interfaces` and set `sourcePath`.

- [ ] **Step 5: Run IB tests**

Run: `ctest --test-dir mhdlc/build -R '^(ib-parser|module-db)$' --output-on-failure`
Expected: PASS, including the existing `basic_ip`/`inherit_ip` cases.

- [ ] **Step 6: Commit**

```bash
git add mhdlc/include/mhdlc/module_db.hh mhdlc/src/ib_parser.cpp mhdlc/src/module_db.cpp
git commit -m "feat(mhdlc): resolve IB typedef widths and interface definitions"
```

---

### Task 2: Type-aware declarations, inference, and package dependencies

**Files:**
- Modify: `mhdlc/include/mhdlc/infer/ir.hh`
- Modify: `mhdlc/include/mhdlc/infer/width.hh`
- Modify: `mhdlc/include/mhdlc/infer/infer.hh`
- Modify: `mhdlc/src/infer/ir.cpp`
- Modify: `mhdlc/src/infer/width.cpp`
- Modify: `mhdlc/src/infer/infer.cpp`
- Modify: `mhdlc/src/infer/net_graph.cpp`
- Test: `../tests/slang-mhdlc/infer_width_test.cpp`
- Test: `../tests/slang-mhdlc/infer_direction_test.cpp`
- Test: `../tests/slang-mhdlc/infer_ir_test.cpp`
- Fixture: `../tests/slang-mhdlc/fixtures/typed_ip.sv`

**Interfaces:**
- `DeclIR` adds `bool isTyped`, `std::string typeName`, `std::string typePackage`, `IbTypeKind typeKind`.
- `InferredSignal` adds `bool isTyped`, `std::string typeName`, `std::string typePackage`, `std::string typeText`, `IbTypeKind typeKind`; `InferredPort` obtains the same data from its `PortInfo`.
- `InferredModule` adds `std::vector<std::string> packageImports` (sorted, deduplicated).
- Produces `mhdlc::infer::resolveTypedDecl(...)` only if a shared helper is needed; otherwise keep it file-local in `ir.cpp`.

- [ ] **Step 1: Write failing inference tests**

Add a fixture-based test that instantiates `typed_ip` from `typed_ip.sv`:

```systemverilog
// mhdl source under test
typed_ip u (
  .clk(clk),
  .req(req),
  .ack(ack),
  .kind(kind)
);
```

Assertions:
- `req`, `ack` are typed `frame_s` / `pex16_cx_pl_pkg` (in this fixture `typed_pkg`), `kind` is `kind_e`.
- `ack` (module output, no load) is a top output with `isTyped=true`, `typeName="frame_s"`, `typePackage="typed_pkg"`, width 33, and no `mhdl::infer.unknown-port-width`.
- `inferred.packageImports == {"typed_pkg"}`.
- A separate case with an explicit `logic [32:0] ack;` connected to `typed_ip.ack` produces `mhdl::infer.type-mismatch` on the connection location.
- A case connecting two different typed outputs to one net produces `mhdl::infer.type-mismatch`.
- A case declaring `typed_pkg::frame_s ack;` with a scoped type is accepted and records `typed_pkg`.

- [ ] **Step 2: Run and confirm failure**

Run: `ctest --test-dir mhdlc/build -R '^infer-(width|direction|ir)$' --output-on-failure`
Expected: typed declarations report `unsupported-decl-width`, inferred typed nets report `unknown-port-width`, or `packageImports` is empty.

- [ ] **Step 3: Recognize typed `.mhdl` declarations**

In `ir.cpp`:
- `addDeclarators` for `DataDeclaration`/`NetDeclaration`: detect `NamedTypeSyntax`, `StructTypeSyntax`, `UnionTypeSyntax`, `EnumTypeSyntax`.
- Resolve named types through `db.findType` (the existing `lookupModule` const-cast pattern). If found, fill `DeclIR::isTyped/typeName/typePackage/typeKind` and use the type's `widthExpr` as the declaration width. If not found, emit `mhdl::infer.unknown-type` at the type location and keep width unknown.
- Inline types: fill `isTyped`, `typeKind`, and a resolved width; leave `typeName`/`typePackage` empty. Keep the source type text for lowering.
- Do not treat a known type name as a module instance in `isInstanceDeclaration`: check `db.find(name)` first, then `db.findType(name)`; a name that is only a type is a declaration.
- In `width.cpp`, replace the blanket `isUnsupportedDeclType` rejection for named/struct/union/enum with the resolved width when known. Keep errors for multi-dimensional packed and unsupported keyword types. Do not emit `mhdl::infer.unsupported-decl-width` for a named type that resolved.

- [ ] **Step 4: Unify types in inference**

Extend the net-state aggregation in `net_graph.cpp` (the structure that currently tracks direction and `WidthExpr`):
- Add a `TypeState { bool isTyped; std::string typeName; std::string typePackage; std::string typeText; }`.
- When processing a module instance port connection:
  - Interface ports are skipped by the existing `PortDir::Interface` branch.
  - For a typed port, require the connection expression to be a simple identifier. A concatenation, part-select, or constant connected to a typed port is `mhdl::infer.type-mismatch` ("typed port requires a matching net"). Record the location of the connection expression.
  - If the net has an explicit declaration:
    - Declared plain logic/integer: `mhdl::infer.type-mismatch` even when widths match.
    - Declared typed: compatible iff `typeName` is equal and (`typePackage` is empty on either side or packages are equal). If `typeName` is empty (inline type), compare the normalized `typeText`. Otherwise mismatch.
  - If the net has no declaration: adopt the port's type name/package/text and width. Multiple typed drivers/loads must be compatible; a conflict is `mhdl::infer.type-mismatch`.
- Copy the type state onto `InferredSignal` and `InferredPort` (`InferredPort` also gets it via `PortInfo`). Set `widthUnknown=false` and the resolved width when the type width is known.
- Collect `packageImports` from every typed signal and port with a non-empty `typePackage`; sort and deduplicate. Do not import packages for plain vector signals.
- Do not relax the existing rule that an interface port is left unconnected in M1; Task 4 changes that.

- [ ] **Step 5: Preserve typed declarations in output metadata**

Ensure `inferred.iface` ports for inferred typed signals carry `isTyped`, `typeName`, `typePackage`, `typeKind`, `typeText` and `widthExpr` (the resolved numeric range). Existing direction sorting stays unchanged.

- [ ] **Step 6: Run tests**

Run: `ctest --test-dir mhdlc/build -R '^infer-(width|direction|ir|oracle|params)$' --output-on-failure`
Expected: PASS. Existing vector-only DWC/inference fixtures remain unchanged.

- [ ] **Step 7: Commit**

```bash
git add mhdlc/include/mhdlc/infer mhdlc/src/infer
git commit -m "feat(mhdlc): infer typed nets and package dependencies"
```

---

### Task 3: Typed lowering, synthesized imports, and Verilog rejection

**Files:**
- Modify: `mhdlc/src/lower/decl_emit.cpp`
- Modify: `mhdlc/src/lower/lower_verilog.cpp`
- Modify: `mhdlc/include/mhdlc/lower/lower_internal.hh` (only if a helper signature changes)
- Test: `../tests/slang-mhdlc/lower_skeleton_test.cpp`
- Test: `../tests/slang-mhdlc/lower_verilog_test.cpp`
- Golden: `../tests/slang-mhdlc/golden/mhdl/typed_ports.mhdl`
- Golden IP: `../tests/slang-mhdlc/golden/ip/typed_pkg.sv`
- Golden expected: `../tests/slang-mhdlc/golden/expected/typed_ports.sv`

**Interfaces:**
- `appendDeclarations` emits `import <pkg>::*;` for each entry in `inferred.packageImports`, before parameters and port declarations.
- Typed port declaration form (SystemVerilog): `input <typeText> <name>;`, `output <typeText> <name>;`, `inout <typeText> <name>;`; never append `[widthExpr]` when `isTyped`.
- Typed internal net form: `<typeText> <name>;`.
- Verilog mode: fatal `mhdl::verilog-unsupported` for any typed port/net or non-empty `packageImports`.

- [ ] **Step 1: Write failing lowering tests**

Unit test builds an inferred module from a fixture with a struct port, then asserts the generated SV contains, in order:

```systemverilog
import typed_pkg::*;
input logic clk;
input frame_s req;
output frame_s ack;
```

and does not contain `input frame_s [32:0]` or `output logic [32:0] ack`.

A second test sets `options.verilog = true` and asserts one fatal `mhdl::verilog-unsupported` diagnostic whose location is the typed port/net, and that no output file is produced.

Golden case `typed_ports.mhdl`:

```systemverilog
typed_ip u (
  .clk(clk),
  .req(req),
  .ack(ack),
  .kind(kind)
);
```

with `typed_pkg.sv` defining `package typed_pkg; typedef struct packed {...} frame_s; typedef enum logic [7:0] {...} kind_e; endpackage` and `module typed_ip(...)`. Add it to `cases.conf` with `-CL` and compile from the golden directory with `-mb mhdl`. Expected output contains the import and typed declarations; it must pass `golden_elaborate --parse-only`.

- [ ] **Step 2: Run and confirm failure**

Run: `ctest --test-dir mhdlc/build -R '^(lower-skeleton|lower-verilog)$' --output-on-failure`
Expected: no `import` line, typed ports print a packed range, or Verilog compiles the type.

- [ ] **Step 3: Emit imports and typed declarations**

In `decl_emit.cpp`:
- At the start of `appendDeclarations`, before parameters, emit each package import:

```cpp
bool anyImport = false;
for (const auto& package : inferred.packageImports) {
  appendLine(out, kBodyIndent, "import " + package + "::*;");
  anyImport = true;
}
if (anyImport)
  appendBlankLine(out);
```

- In `portDeclaration`, after the interface branch and before appending `widthExpr`:

```cpp
if (info.isTyped) {
  text += ' ';
  text += info.name;
  text += ';';
  return text;
}
```

with `typeText` already included after the direction (use `info.typeText.empty() ? "logic" : info.typeText`; for named types `typeText` is the type name). Do not use `info.widthExpr` in the typed branch, and do not let `forceWidthOutput` add `[0:0]`.
- In the internal signal loop, when `signal.isTyped`:

```cpp
text = signal.typeText.empty() ? "logic" : signal.typeText;
text += ' ';
text += signal.name;
text += ';';
entries.push_back(DeclEntry{signal.name, std::move(text)});
continue;
```

`InferredSignal` carries `typeText` from Task 2 for the internal declaration. Do not use `info.typeText` when it is empty for a typed port; that case is an inline type whose text is still set by the IB parser.

- [ ] **Step 4: Reject typed constructs in Verilog mode**

In `lower_verilog.cpp`, before rewriting any typed declaration:
- Scan `inferred.ports` and `inferred.signals` for `isTyped`; emit a fatal diagnostic at the port/signal location:

```
mhdl::verilog-unsupported: struct/union/enum/named type '<typeText>' is not supported in Verilog-2001; use SystemVerilog
```

- If `inferred.packageImports` is non-empty and no typed port/signal was reported, emit the same code at the first typed declaration location (never a location-less diagnostic).
- Make the failure prevent writing the output file, matching the existing fatal behavior for type parameters and interfaces. Add a unit test that checks the output path does not exist.

- [ ] **Step 5: Add and run the golden case**

Update `cases.conf` (the golden tree is local and git-ignored). Run:

```bash
cd ../tests/slang-mhdlc/golden
bash run_golden.sh ../../../../slang-mhdlc/mhdlc/build/slang-mhdlc
```

Expected: all cases pass, including `typed_ports`; the expected file contains `import typed_pkg::*;` and typed declarations; `golden_elaborate --parse-only` reports zero errors.

- [ ] **Step 6: Run the full unit suite**

Run: `ctest --test-dir mhdlc/build -R 'lower|e2e-compile' --output-on-failure`
Expected: PASS. Existing plain-vector fixtures are unchanged.

- [ ] **Step 7: Commit**

```bash
git add mhdlc/src/lower mhdlc/include/mhdlc/lower
git commit -m "feat(mhdlc): emit typed declarations and package imports"
```

---

### Task 4: Interface instance declarations, same-name connection, and modport validation (scalar)

**Files:**
- Modify: `mhdlc/include/mhdlc/infer/ir.hh`
- Modify: `mhdlc/include/mhdlc/infer/infer.hh`
- Modify: `mhdlc/src/infer/ir.cpp`
- Modify: `mhdlc/src/infer/infer.cpp`
- Modify: `mhdlc/src/infer/net_graph.cpp`
- Modify: `mhdlc/src/lower/lower_inst.cpp`
- Modify: `mhdlc/src/lower/lower.cpp`
- Modify: `mhdlc/src/lower/lower_verilog.cpp`
- Test: `../tests/slang-mhdlc/infer_direction_test.cpp`
- Test: `../tests/slang-mhdlc/lower_inst_test.cpp`
- Test: `../tests/slang-mhdlc/lower_verilog_test.cpp`
- Fixture: `../tests/slang-mhdlc/fixtures/if_ip.sv`

**Interfaces:**
- `InferredModule` adds:

```cpp
struct InferredInterfaceInstance {
  std::string interfaceName;
  std::string instanceName;
  const slang::syntax::ParameterValueAssignmentSyntax* parameters = nullptr;
  slang::SourceLocation location;
};
std::vector<InferredInterfaceInstance> interfaceInstances;
```

- `InstanceConnection` adds `bool isInterface = false;` (or an equivalent tag). An interface connection's `expressionText` is the interface instance name.
- Classification happens after `resolveInstances`: a `MetaHDLInstance` is an interface instance when `db.find(moduleName)` is null and `db.findInterface(moduleName)` is non-null. Store it separately and do not expand it as a module instance.

- [ ] **Step 1: Write failing interface tests**

Fixture `if_ip.sv` defines scalar `bus_if` with `master_mp`/`slave_mp`, `other_if`, and `partial_if` (only `master_mp`), plus `module if_ip (bus_if.slave_mp bus);` and `module bad_mp_ip (partial_if.slave_mp bus);`. The mhdl source:

```systemverilog
bus_if bus();
if_ip u ( .bus(bus) );
```

Assertions:
- Generated SV contains `bus_if bus();` before `if_ip u ( .bus(bus) );`.
- `u` has no inferred `bus` port and no `logic bus;` declaration.
- Auto-connect: the same test without `.bus(bus)` produces `.bus(bus)`.
- Missing instance: without `bus_if bus();`, inference emits `mhdl::infer.unresolved-interface` at the instance port.
- Wrong type: `other_if bus();` with `if_ip` produces `mhdl::infer.interface-type-mismatch`.
- Modport mismatch: `partial_if bus();` with `bad_mp_ip` produces `mhdl::infer.modport-mismatch` (the port asks for `slave_mp`, the definition only has `master_mp`).
- Verilog mode: the same source produces `mhdl::verilog-unsupported`.

- [ ] **Step 2: Run and confirm failure**

Run: `ctest --test-dir mhdlc/build -R '^(infer-direction|lower-inst|lower-verilog)$' --output-on-failure`
Expected: `bus_if` is treated as an unknown module, the interface port is left unconnected, or lowering drops the instance.

- [ ] **Step 3: Classify and validate interface instances**

In `infer.cpp`, after `resolveInstances`:
- Move any `InstanceIR` whose module name resolves to an interface definition into `inferred.interfaceInstances`.
- Build a map `instanceName -> interfaceName`; duplicate instance names are a fatal `mhdl::infer.unresolved-interface` ("duplicate interface instance").
- For each module instance connection whose port is `PortDir::Interface`:
  - Explicit `.port(expr)`: accept only a simple identifier; look it up in the interface instance map. A missing name, a non-identifier expression, or a name that is a net is `mhdl::infer.unresolved-interface`.
  - Default connection: look up an interface instance with the same name as the port. Missing is `mhdl::infer.unresolved-interface` with the message "declare `<interface> <port>();` in this .mhdl file".
  - Type check: `instance.interfaceName == port.typeName` (fall back to `port.typeText` when `typeName` is empty). Mismatch is `mhdl::infer.interface-type-mismatch`.
  - Modport check: if `port.modport` is non-empty, `db.findInterface(port.typeName)` must exist and contain that modport name. Missing definition or modport is `mhdl::infer.modport-mismatch`.
  - Scalar only in this task: if `port.arrayDimExpr` is non-empty, emit `mhdl::infer.interface-array-unresolved` ("arrayed interface ports are implemented in Task 5") and stop. Task 5 replaces this branch.
  - Set `connection.isInterface=true`, the connection text to the instance name, and remove the port from net-graph participants (the existing `Interface` branch already does this; do not add loads/sinks).
- Leave an unused interface instance declared; do not invent connections.

- [ ] **Step 4: Emit interface instances and connections**

In `lower.cpp` / `lower_inst.cpp`:
- Emit `inferred.interfaceInstances` before the first module instance, in source order:

```cpp
out += instance.interfaceName;
if (instance.parameters)
  out += syntaxText(*instance.parameters);  // includes #(...)
out += ' ';
out += instance.instanceName;
out += "();\n";
```

Use the existing indentation and chunk machinery; emit a `` `line `` anchor at the instance location when `-CL` is active, same as module instances.
- In module instance connection emission, when `connection.isInterface`, emit `.port(<interface instance name>)`. Never emit `.port()` for a validated interface connection.
- Do not emit interface ports in the synthesized module port list; unresolved ports are fatal errors before lowering.
- In Verilog mode, reject interface instances and interface connections with `mhdl::verilog-unsupported` at their locations, before emitting anything.

- [ ] **Step 5: Run the tests**

Run: `ctest --test-dir mhdlc/build -R '^(infer-direction|lower-inst|lower-verilog|e2e-compile)$' --output-on-failure`
Expected: PASS.

- [ ] **Step 6: Commit**

```bash
git add mhdlc/include/mhdlc/infer mhdlc/src/infer mhdlc/src/lower
git commit -m "feat(mhdlc): support interface instances with modport checks"
```

---

### Task 5: Interface arrays and parameter propagation (DWC Ordrb)

**Files:**
- Modify: `mhdlc/include/mhdlc/infer/ir.hh` / `infer.hh`
- Modify: `mhdlc/src/infer/infer.cpp`
- Modify: `mhdlc/src/infer/params.cpp` (reuse or extend the parameter substitution helper)
- Modify: `mhdlc/src/lower/lower_inst.cpp`
- Test: `../tests/slang-mhdlc/infer_params_test.cpp`
- Test: `../tests/slang-mhdlc/lower_inst_test.cpp`
- DWC: `../tests/slang-mhdlc/dwc/mhdl/top_ordrb_if.mhdl`
- DWC runner: `../tests/slang-mhdlc/dwc/run_dwc_test.sh`

**Interfaces:**
- An interface instance declaration may omit the array dimension. The compiler derives it from the module interface port it connects to, after applying the module instance's parameter overrides:

```systemverilog
bus_if bus();
if_ip #(.N(4)) u;   // port bus[N-1:0] -> generated: bus_if bus[3:0]();
```

- If the same interface instance is used by ports with different array dimensions, emit `mhdl::infer.interface-array-unresolved` at the interface instance location ("conflicting array dimensions").
- A non-constant dimension after substitution emits `mhdl::infer.interface-array-unresolved` and no output.

- [ ] **Step 1: Write failing array/parameter tests**

Extend the interface fixture with an arrayed module:

```systemverilog
module if_array_ip #(parameter int N = 4) (
  bus_if.slave_mp bus[N-1:0]
);
endmodule
```

mhdl:

```systemverilog
bus_if bus();
if_array_ip #(.N(8)) u;
```

Assertions:
- Generated SV: `bus_if bus[7:0]();`
- Instance connection: `.bus(bus)`
- The parameter override `#(.N(8))` is emitted on `u`.
- Changing the override to `N(2)` changes the interface dimension to `[1:0]`.
- If `N` is missing and the default is 4, the dimension is `[3:0]`.
- Two module instances using `bus` with `N(4)` and `N(8)` produce the conflicting-dimension error.
- A non-numeric override (`N(W)` where `W` is not a parent parameter) produces `mhdl::infer.interface-array-unresolved`.

- [ ] **Step 2: Run and confirm failure**

Run: `ctest --test-dir mhdlc/build -R '^(infer-params|lower-inst)$' --output-on-failure`
Expected: the scalar interface path rejects the array port with the Task 4 diagnostic.

- [ ] **Step 3: Implement parameter substitution and array propagation**

- Reuse the existing instance parameter resolution in `params.cpp` to build `name -> expression` overrides for each module instance; include defaults from `ModuleInterface::params` when not overridden.
- Add `std::string substituteParams(std::string_view expr, const ParamMap&);` that replaces whole identifier tokens with their values (no substring replacement) and then constant-folds `+ - * / ( )` and decimal/`'d` literals. If folding fails, return an empty string (unknown).
- In interface validation, when a port has `arrayDimExpr`:
  - Compute the substituted range from the owning module instance's parameter map.
  - Record `(instanceName, range)` on the interface instance. Empty result: `mhdl::infer.interface-array-unresolved`.
  - If the instance already has a different range, emit the conflict error.
  - There is no explicit array-dimension syntax in the MetaHDL instance grammar; the module port is the only source of the dimension.
- In lowering, emit `iface inst[range]();` when a range is recorded; otherwise `iface inst();`. Keep the `#(...)` parameter assignment on the interface instance if present.
- Ensure module parameter overrides are still emitted exactly as written (`syntaxText(*instance.parameters)`), independent of the substitution used for array sizing.

- [ ] **Step 4: Add the DWC Ordrb integration case**

`top_ordrb_if.mhdl`:

```systemverilog
// Interface-only DWC arbitration output. No manual vectors: every interface
// instance below is auto-connected by same name, and b_tlpi is arrayed by the
// module's P_TLPEL_COUNT_PER_Q parameter.
pex16_DWC_pcie_ordrb_clks_if b_clk();
pex16_DWC_pcie_ordrb_tlp_headerh_if b_tlpo();
pex16_DWC_pcie_ordrb_tlp_headerh_if b_tlpi();

pex16_DWC_pcie_ordrb_tlpel_arb_out #(.P_TLPEL_COUNT_PER_Q(8)) u_arb (
  // Module source: /Users/zh0019/works/h/naqu/src/naqu/design/pcie/x16/i_DWC_pcie_ctl_X16/src/Ordrb/pex16_DWC_pcie_ordrb_tlpel_arb_out.sv
);
```

The path comment is inside the instance's empty connection list, so it is source trivia and is not copied into generated SV; the determinism check forbids absolute paths.

Runner additions:
- Compile `top_ordrb_if.mhdl` with `-mb mhdl -ib "$DWC_SRC" -I "$DWC_SRC" -CL`.
- Require exit 0, no `error:` lines, generated SV with `b_clk`, `b_tlpo`, `b_tlpi[7:0]`, `.b_clk(b_clk)`, `.b_tlpo(b_tlpo)`, `.b_tlpi(b_tlpi)`, and `#(.P_TLPEL_COUNT_PER_Q(8))`.
- Require zero top ports for this top.
- Parse-only and full elaboration against `DWC_pcie_ctl.lst`. `dwc_slang_elaborate` is already generic: call it with `<sv> <lst> <root> top_ordrb_if pex16_DWC_pcie_ordrb_tlpel_arb_out`. It resolves the required definition and checks the top hierarchy for the instance edge; no helper change is needed.
- No absolute paths in generated SV.

- [ ] **Step 5: Run the DWC runner and unit tests**

Run: `ctest --test-dir mhdlc/build -R '^(infer-params|lower-inst|dwc)$' --output-on-failure`
Expected: PASS, including the new Ordrb case; full elaboration exit 0.

- [ ] **Step 6: Commit**

```bash
git add mhdlc/include/mhdlc/infer mhdlc/src/infer mhdlc/src/lower
git commit -m "feat(mhdlc): propagate interface array sizes and parameters"
```

---

### Task 6: DWC/golden negatives, documentation, and full regression

**Files:**
- Modify: `../tests/slang-mhdlc/dwc/mhdl/infer_struct_ports.mhdl`
- Modify: `../tests/slang-mhdlc/dwc/mhdl/infer_struct_in_out.mhdl`
- Rename/replace: `../tests/slang-mhdlc/dwc/mhdl/infer_struct_vectors.mhdl` → `neg_struct_vector.mhdl`
- Modify: `../tests/slang-mhdlc/dwc/mhdl/infer_if_ports.mhdl`
- Modify: `../tests/slang-mhdlc/dwc/mhdl/infer_if_explicit.mhdl`
- Modify: `../tests/slang-mhdlc/dwc/run_dwc_test.sh`
- Modify: `../tests/slang-mhdlc/dwc/README.md`
- Modify: `docs/workbook.org`
- Modify: `docs/specs/2026-12-11-slang-mhdlc-rewrite-design.md` only if a measured behavior differs from the spec.

- [ ] **Step 1: Update struct DWC expectations**

- `infer_struct_ports`: now the generated top has a typed `dllp_struct` output (33 bits implied by the type, no range) and `import pex16_cx_pl_pkg::*;`; no `unknown-port-width` warnings for `dllp_struct`/`dllp_type`; `dllp_type` enum input is typed `dllp_type_e`. Add exact-line checks for the import and typed declarations. Full elaboration is allowed and should be attempted; if the package is in scope in the library CU, it must pass.
- `infer_struct_in_out`: typed input and output declarations; import; no width warnings.
- Replace `infer_struct_vectors` with a negative case: connect the struct port to `logic [32:0]` and require a non-zero exit with `mhdl::infer.type-mismatch` and no output file. Exclude it from the success-case loop; add a `check_expect_error` helper.
- Keep the explicit path comments inside the instance port lists; verify no absolute path appears in generated SV.

- [ ] **Step 2: Update interface DWC expectations**

- `infer_if_ports` and `infer_if_explicit` declare `b_clk`, `b_tlpo`, and `b_tlpi` interface instances. Remove the M1 expectation that interface ports are left unconnected. For `infer_if_ports`, use auto-connect; for `infer_if_explicit`, explicitly connect `.b_clk(b_clk)` and `.b_tlpo(b_tlpo)` and let `b_tlpi` auto-connect.
- Add a negative case `neg_if_missing.mhdl`: instantiates the Ordrb module without declaring an interface instance; require `mhdl::infer.unresolved-interface`, non-zero exit, no output.
- Add a negative case for a wrong interface type if a second interface type is available in the Ordrb package (use `pex16_DWC_pcie_ordrb_clks_if` for `b_tlpo`); require `mhdl::infer.interface-type-mismatch`.
- Full elaboration for the interface success cases (scalar and Ordrb array); verify the generated top has no ports and no absolute paths.

- [ ] **Step 3: Add golden negative/positive coverage**

- Positive golden `interface_ports`: local `bus_if` + `if_ip`, interface instance + explicit connection; expected SV parse-only; verify interface instance and `.bus(bus)` lines.
- Positive golden `typed_ports` from Task 3 already covers package import.
- Add a unit-test negative for a typed expression (concatenation) connected to a struct port, and for a `-verilog` typed module (no output file).
- Ensure every golden case still passes `-CL` and relative `-mb mhdl`; no absolute paths in outputs.

- [ ] **Step 4: Update documentation**

- `dwc/README.md` item 8: document typed struct/enum inference, package imports, interface instances, modport validation, array/parameter propagation, and the negative cases. Update the measured-results table (warning counts, new tops, runner time).
- `docs/workbook.org`: add an M2 log section with the implemented semantics, decisions (same-type only, same-name interface auto-connect, constants-only array sizing), and measured results.
- If any behavior deviates from the spec text (e.g., array dimension derivation), update the spec's M2 bullet with the exact rule and rationale; otherwise leave it unchanged.

- [ ] **Step 5: Full verification**

```bash
cmake --build mhdlc/build
ctest --test-dir mhdlc/build --output-on-failure
cd ../tests/slang-mhdlc/golden && bash run_golden.sh ../../../../slang-mhdlc/mhdlc/build/slang-mhdlc
cd ../../.. && bash tests/slang-mhdlc/dwc/run_dwc_test.sh \
  slang-mhdlc/mhdlc/build/slang-mhdlc \
  slang-mhdlc/mhdlc/build/tests/slang-mhdlc/dwc_ib_summary \
  slang-mhdlc/mhdlc/build/tests/slang-mhdlc/golden_elaborate \
  slang-mhdlc/mhdlc/build/tests/slang-mhdlc/dwc_slang_elaborate \
  tests/slang-mhdlc/dwc
```

(Adjust the relative binary paths to the actual build tree; the DWC runner takes absolute or relative paths.)

Expected:
- ctest: all tests PASS (no warnings introduced).
- golden: all cases pass, including the new typed/interface cases.
- DWC: all positive cases exit 0; negatives fail with the specified diagnostic; determinism and no-absolute-path checks pass; Ordrb full elaboration exit 0.
- `git status` shows no generated SV or test outputs staged.

- [ ] **Step 6: Commit**

```bash
git add mhdlc docs
git commit -m "test(mhdlc): cover typed and interface connections end to end"
```

---

## Self-Review Notes

- **Spec coverage:** struct/union/enum typed connections, package imports, interface instances, modport validation, interface parameter/array propagation, `-verilog` rejection, and negative diagnostics each map to Tasks 1–6. `generate`, `local scopes`, `metahdl parse`, and IB body-skip remain M2-B per the spec and are not in this plan.
- **Consistency:** `PortInfo::isTyped/typeName/typePackage/typeKind/arrayDimExpr` are introduced in Task 1 and consumed unchanged in Tasks 2–5. `InferredSignal::typeText` is added in Task 3 and used by interface lowering only through `typeName`/ports; no conflicting field names.
- **No placeholders:** each task names files, exact diagnostics, and test inputs. The only deferred item is the precise DWC path comment placement in `top_ordrb_if.mhdl`, which must be verified against the parser's trivia handling (Task 5, Step 4).
- **Test tree:** all test paths are under the git-ignored `../tests/` tree; commits only add `mhdlc`/`docs`.
