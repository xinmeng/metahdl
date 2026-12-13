# M2-B: Unpacked/Declarator Dimensions (MDA) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Preserve and emit unpacked/declarator dimensions on module signals and ports, and stop treating an unpacked dimension as an unresolved scalar width.

**Architecture:** The IR records each declarator's unpacked dimension text alongside the existing packed-width/type metadata. Width inference derives the signal's packed width from the type/packed range only; the unpacked dimensions are storage/array shape, not the scalar width. Lowering appends the preserved dimension text to synthesized declarations. Ports carry the same dimension text through `PortInfo` and print it after the port name. Multi-dimensional and symbolic dimensions are preserved verbatim; no array-size folding is required for this increment.

**Tech Stack:** C++17, slang v11 (vendored MetaHDL parser), CMake/CTest, local golden/DWC tests under the git-ignored `tests/` tree.

**Spec:** `docs/specs/2026-12-11-slang-mhdlc-rewrite-design.md` §11 M2 ("struct/MDA/interface 推断") and the real-corpus baseline in `.superpowers/sdd/2026-12-12-real-mhdl-corpus/import-report.md`.

## Global Constraints

- Existing plain-vector, typed-port/package, interface, and `-CL` behavior stays byte-compatible.
- MDA support is syntax-preserving first: do not guess array sizes, flatten arrays, or fold symbolic dimensions. The packed width remains the signal width used for direction/width inference.
- Every user-visible diagnostic keeps a source location and stable code; remove the blanket `mhdl::infer.m2-unsupported` only for declarator/unpacked dimensions that are preserved.
- Untyped/normal declarations without unpacked dimensions must emit exactly as before.
- `-verilog` mode: an unpacked dimension is legal Verilog-2001 only in the declaration form; do not reject it merely for being unpacked. Typed/package/interface constructs keep their existing rejections.
- Tests live under the git-ignored `tests/` tree; commit product code/docs only.
- No new dependencies.

---

### Task 1: Record unpacked dimensions in IR and preserve them in internal declarations

**Files:**
- Modify: `mhdlc/include/mhdlc/infer/ir.hh`
- Modify: `mhdlc/include/mhdlc/infer/infer.hh`
- Modify: `mhdlc/src/infer/ir.cpp`
- Modify: `mhdlc/src/infer/width.cpp`
- Modify: `mhdlc/src/infer/infer.cpp`
- Modify: `mhdlc/src/lower/decl_emit.cpp`
- Test: `../tests/slang-mhdlc/infer_width_test.cpp`
- Test: `../tests/slang-mhdlc/lower_skeleton_test.cpp`

**Interfaces:**
- `DeclIR` adds `std::string unpackedDimsText;` (bracket-inclusive text such as `[STAGE:0]`, or a concatenation for multiple dimensions; empty when none).
- `InferredSignal` adds `std::string unpackedDimsText;` copied from its `DeclIR`.
- No `PortInfo` change in this task; ports are Task 2.
- `declarationWidth` no longer returns `WidthExpr::unknown()` solely because `declarator->dimensions` is non-empty. The packed/type width resolution proceeds normally; the `mhdl::infer.m2-unsupported` warning for declarator dimensions is removed. A type/packed range that is itself unsupported still reports as before.

- [ ] **Step 1: Write failing tests**

Add an inference case:

```systemverilog
parameter W = 8;
parameter N = 4;
input [W-1:0] din;
output [W-1:0] dout;
reg [W-1:0] stage [N:0];
assign stage[0] = din;
assign dout = stage[N];
```

Assert:
- `stage` is an internal signal with width `W` (resolved via the parameter environment or left symbolic without a width-conflict error) and `unpackedDimsText == "[N:0]"`.
- No `mhdl::infer.m2-unsupported` for `stage`.
- A generated declaration contains `logic [W-1:0] stage [N:0];` (or the equivalent preserved packed range) exactly once.
- A multi-dimensional declaration `reg [7:0] mem [3:0][7:0];` preserves `[3:0][7:0]` and does not crash.
- A declaration without unpacked dimensions emits the identical pre-M2 bytes.

Add a lowering test using the real-shaped input:

```systemverilog
parameter DATA_WIDTH = 3072;
parameter STAGE = 1;
input clk;
input [DATA_WIDTH-1:0] data_in;
output [DATA_WIDTH-1:0] data_out;
reg [DATA_WIDTH-1:0] data_sync [STAGE:0];
assign data_sync[0] = data_in;
assign data_out = data_sync[STAGE];
```

The generated SV must contain `logic [DATA_WIDTH - 1:0] data_sync [STAGE:0];` and must not contain a scalar-only `data_sync;` declaration.

- [ ] **Step 2: Run and confirm failure**

Run: `ctest --test-dir mhdlc/build -R '^(infer-width|lower-skeleton)$' --output-on-failure`
Expected: no `unpackedDimsText` field / warning present / unpacked dims missing from output.

- [ ] **Step 3: Record the dimension text**

In `ir.cpp` `addDeclarators`, for each declarator, build the unpacked dimension text from `declarator->dimensions`:

```cpp
std::string unpackedDims;
for (const auto* dim : declarator->dimensions)
  unpackedDims += syntaxText(*dim); // includes brackets
```

Use the existing syntax-text helper used by lowering; do not strip comments or reorder dimensions. Store it in `DeclIR`.

In `infer.cpp`, copy `decl.unpackedDimsText` onto the matching `InferredSignal` (the code that builds signals from decls).

- [ ] **Step 4: Fix width inference**

In `width.cpp` `declarationWidth`, delete the early return and warning for `declarator->dimensions`. Continue to resolve the packed/type width from the declaration. Do not multiply by unpacked dimensions and do not treat them as packed bits. Keep existing diagnostics for multi-dimensional **packed** arrays and unsupported keyword types.

- [ ] **Step 5: Emit the dimensions**

In `decl_emit.cpp` internal-signal emission, append `signal.unpackedDimsText` after the signal name and before `;` for both untyped and typed branches. Keep the packed-range handling unchanged. Examples:

```text
logic [DATA_WIDTH - 1:0] data_sync [STAGE:0];
frame_s frame_buf [N:0];
```

Do not append dimensions to interface declarations (Task 4 path) or to unmodified/initialized members that are printed verbatim.

- [ ] **Step 6: Run tests**

Run: `ctest --test-dir mhdlc/build -R '^(infer-width|infer-direction|lower-skeleton|lower-inst)$' --output-on-failure`
Expected: PASS, with the new MDA assertions and unchanged vector output.

- [ ] **Step 7: Commit**

```bash
git add mhdlc/include/mhdlc/infer mhdlc/src/infer mhdlc/src/lower
git commit -m "feat(mhdlc): preserve unpacked declaration dimensions"
```

---

### Task 2: Preserve unpacked dimensions on data ports

**Files:**
- Modify: `mhdlc/include/mhdlc/module_db.hh` (only if the IB parser does not already fill `arrayDimExpr` for data ports)
- Modify: `mhdlc/src/ib_parser.cpp`
- Modify: `mhdlc/src/lower/decl_emit.cpp`
- Modify: `mhdlc/src/lower/lower_verilog.cpp` if a Verilog-specific port form needs the dimensions
- Test: `../tests/slang-mhdlc/ib_parser_test.cpp`
- Test: `../tests/slang-mhdlc/lower_skeleton_test.cpp`
- Test: `../tests/slang-mhdlc/lower_verilog_test.cpp`

**Interfaces:**
- `PortInfo.arrayDimExpr`/`arrayDimUnknown` are reused for data ports. `arrayDimExpr` contains the dimension text without surrounding brackets only if that is the existing interface convention; otherwise store the bracket-inclusive text and document it. Pick one convention and keep `PortInfo` consistent for interfaces and data ports.
- Data ports with unpacked dimensions keep their packed `widthExpr` as the scalar width; the array shape is not folded into the width.

- [ ] **Step 1: Write failing port tests**

Fixture:

```systemverilog
module mda_ip (
  input  logic [7:0] a [3:0],
  output logic [7:0] y [3:0]
);
endmodule
```

mhdl:

```systemverilog
input [7:0] a [3:0];
output [7:0] y [3:0];
mda_ip u ( .a(a), .y(y) );
```

Assert:
- The inferred ports are arrays with 8-bit element width, not 32-bit scalars.
- Generated port declarations contain `input logic [7:0] a [3:0];` and `output logic [7:0] y [3:0];`.
- The generated instance connections remain `.a(a)` / `.y(y)`.
- A port with a multi-dimensional unpacked dimension preserves all dimensions.
- `-verilog` emits the same unpacked dimensions (Verilog-2001 supports unpacked arrays) and does not report a typed/interface rejection solely for the array shape.

- [ ] **Step 2: Run and confirm failure**

Run: `ctest --test-dir mhdlc/build -R '^(ib-parser|lower-skeleton|lower-verilog)$' --output-on-failure`
Expected: the dimensions are missing or the width is treated as the total array width.

- [ ] **Step 3: Parse and emit data-port dimensions**

If the IB parser already fills `arrayDimExpr` for data ports, only add the lowering branch. Otherwise extend `buildInterface`/the ANSI/non-ANSI port builders to record the declarator's unpacked dimensions for every port, not only interface ports. Preserve the existing `arrayDimUnknown` behavior for unsupported forms.

In `decl_emit.cpp` `portDeclaration`, after the port name and before `;`, append the stored dimension text for non-interface ports. Do not append it twice if `typeText`/`widthExpr` already contains it. For typed ports, append after the type name and before `;` (e.g. `input frame_s req [N:0];`).

In `lower_verilog.cpp`, if the Verilog port declaration path reconstructs the declaration, append the same dimension text; do not reject arrays that Verilog-2001 supports.

- [ ] **Step 4: Run tests**

Run: `ctest --test-dir mhdlc/build -R '^(ib-parser|lower-skeleton|lower-verilog|e2e-compile)$' --output-on-failure`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add mhdlc/include/mhdlc/module_db.hh mhdlc/src/ib_parser.cpp mhdlc/src/lower
git commit -m "feat(mhdlc): emit unpacked data-port dimensions"
```

---

### Task 3: Real-corpus acceptance and golden coverage

**Files:**
- Add: `../tests/slang-mhdlc/golden/mhdl/mda_slice.mhdl`
- Add: `../tests/slang-mhdlc/golden/expected/mda_slice/mda_slice.sv`
- Modify: `../tests/slang-mhdlc/dwc/real/` baseline (refresh after the feature)
- Modify: `docs/workbook.org` (M2-B log)

- [ ] **Step 1: Add a golden MDA case**

Use the real-shaped `pcie_reg_slice` content from Task 1. Include a raw/verbatim parameterized array and at least one generated assignment. Run the golden runner with `-CL` and relative `-mb mhdl`; the expected file must contain the unpacked dimension and pass `golden_elaborate` (parse and full elaboration if the fixture is self-contained).

- [ ] **Step 2: Re-run the real corpus baseline**

Run `tests/slang-mhdlc/dwc/real/run_real_mhdl_test.sh --update` only after reviewing the diff. The `pcie_reg_slice.mhdl` case must no longer emit a scalar-only `data_sync` declaration; record its new status in the manifest. Do not silently accept new failures in previously `ok` files.

- [ ] **Step 3: Full verification**

```bash
ctest --test-dir mhdlc/build --output-on-failure
cd ../tests/slang-mhdlc/golden && bash run_golden.sh ../../../slang-mhdlc/mhdlc/build/slang-mhdlc ../../../slang-mhdlc/mhdlc/build/tests/slang-mhdlc/golden_elaborate .
```

Expected: all ctest entries and golden cases pass; the real-corpus baseline matches or improves.

- [ ] **Step 4: Document and commit**

Update `docs/workbook.org` with the MDA semantics and measured results. Commit product code and docs only; tests are git-ignored.

```bash
git add mhdlc docs
git commit -m "test(mhdlc): cover unpacked dimensions with real-shaped arrays"
```

---

## Self-Review Notes

- **Spec coverage:** MDA/unpacked dimensions are part of the M2 "struct/MDA/interface" bullet. This plan preserves dimension syntax and the packed scalar width; full array-shape type checking/connection matching is a later increment.
- **Consistency:** `DeclIR.unpackedDimsText` (bracket-inclusive) is used by `InferredSignal` and lowering. `PortInfo.arrayDimExpr` follows its existing interface convention; Task 2 must pick and document one representation before editing data ports.
- **Boundary:** Symbolic dimensions are preserved, not folded; array indexing and whole-array connection width checks remain permissive. Do not claim array-shape compatibility checks in this increment.
