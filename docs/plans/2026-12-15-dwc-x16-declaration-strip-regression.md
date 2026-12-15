# DWC x16 Declaration-Strip Regression Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Project override:** do not create git commits. The worktree has existing uncommitted user work. Development execution is delegated to `@dev-executor` per `AGENTS.md`.

**Goal:** Generate one declaration-stripped `.mhdl` file for every module in the DWC x16 source tree, compile each one, compare the compiled SystemVerilog against the original module, and classify every difference as a compiler bug, generator over-deletion, or compile failure.

**Architecture:** Add a syntax-aware C++ helper that both generates stripped `.mhdl` bodies and normalizes module items for comparison, then a Python classifier and shell runner that process the DWC x16 file list end to end. The suite is registered in `ctest` and skips cleanly when the external DWC source root is absent.

**Tech Stack:** C++20 with vendored slang syntax tree, CMake/Ninja, Python 3 classifier, bash runner, Catch2/shell regression conventions.

**Spec:** `docs/workbook.org`, item `编译器：全面 Review 发现的问题（2026-12-15） #10`.

## Global Constraints

- Do not commit. Leave all changes uncommitted.
- External DWC source root default: `/Users/zh0019/works/h/naqu/src/naqu/design/pcie/x16/i_DWC_pcie_ctl_X16/src`; override with `DWC_SRC`.
- Canonical compile order/file list: `tests/x16/DWC_pcie_ctl.local.f` (673 entries). Re-root absolute paths to the local source root exactly as `tests/slang-mhdlc/realproj/dwc/dwc_slang_elaborate.cpp` does.
- Strip only top-level module-body `PortDeclarationSyntax`, `DataDeclarationSyntax`, and `NetDeclarationSyntax` items. Keep:
  - header/body package imports,
  - header/body parameter and localparam declarations,
  - typedefs,
  - module/interface instances,
  - generate constructs and their nested declarations,
  - functions/tasks,
  - continuous/procedural logic and every other non-declaration member.
- Do not strip declarations nested inside generate blocks, functions, tasks, or procedural blocks.
- One `.mhdl` file per module, named `<module-name>.mhdl`.
- Compile each generated `.mhdl` with the existing `mhdlc` binary.
- Compare compiled output against the original module using syntax-aware normalized text, not raw bytes.
- The suite must cover every module in the DWC file list that parses as a module. If a file has multiple modules, generate one output per module.
- `ctest` target must skip cleanly when `DWC_SRC` or the file list is absent.
- Existing full regression must remain 44/44 passing.

---

### Task 1: Syntax-aware generator and normalizer

**Files:**
- Create: `tests/slang-mhdlc/realproj/dwc/x16_strip/strip_module.cpp`
- Modify: `tests/slang-mhdlc/CMakeLists.txt` (build `dwc_strip_module`, link `mhdlc_core`).

**Interfaces:**
- `dwc_strip_module generate <input.sv> <output-dir>`
  - Writes `<output-dir>/<module-name>.mhdl` for every module in `<input.sv>`.
- `dwc_strip_module normalize <input.sv> <module-name>`
  - Prints normalized module items as:
    - `MODULE <name>`
    - `PARAM <name> <normalized-text>`
    - `PORT <name> <normalized-text>`
    - `BODY <normalized-text>`
- Uses slang `SyntaxTree` and `SyntaxPrinter` with trivia/comments disabled for normalized text.

- [ ] **Step 1: Add a failing shell/unit check for the representative module**

Create a temporary test under `tests/slang-mhdlc/realproj/dwc/x16_strip/` (or use a Catch2 case in an existing test file) that runs:

```bash
build/tests/slang-mhdlc/dwc_strip_module generate \
  "$DWC_SRC/Plh/pex16_xplh_dllp_decoder.sv" "$OUT"
```

and asserts:
- output file `<module>.mhdl` exists,
- it contains `parameter NW`, `parameter DW`, `import pex16_cx_pl_pkg::dllp_struct`, and the `pex16_xplh_detect_dllp` instance,
- it does not contain top-level `input`, `output`, `wire`, or `logic` declaration text for module ports/variables.

- [ ] **Step 2: Run it and verify the failure**

Expected before implementation: the executable does not exist.

- [ ] **Step 3: Implement the generator/normalizer**

Implementation outline:

```cpp
// Parse the input file with SyntaxTree::fromFile and include paths from DWC_SRC.
// For each ModuleDeclarationSyntax:
//   1. Write "<module-name>.mhdl".
//   2. Print header imports.
//   3. Print header parameter declarations as body parameter statements.
//   4. Iterate module.members:
//        - Skip SyntaxKind::PortDeclaration, DataDeclaration, NetDeclaration.
//        - Print every other member with SyntaxPrinter::printExcludingLeadingComments.
```

Normalize mode must collect parameters and ports from both the module header and body, then print normalized text using:

```cpp
slang::syntax::SyntaxPrinter printer;
printer.setIncludeTrivia(false);
printer.setIncludeComments(false);
printer.print(node);
```

- [ ] **Step 4: Run the representative check and CMake build**

```bash
cmake --build build -j8
bash tests/slang-mhdlc/realproj/dwc/x16_strip/run_probe.sh
```

Expected: representative generation and normalization pass.

---

### Task 2: Difference classifier

**Files:**
- Create: `tests/slang-mhdlc/realproj/dwc/x16_strip/classify.py`

**Interfaces:**
- `python3 classify.py <original-normalized> <generated-normalized> <module-name>`
- Output one line:
  - `MATCH`
  - `MISSING_DECL_UNUSED`
  - `MISSING_DECL_USED`
  - `EXTRA_DECL`
  - `BODY_DIFF`
  - `MODULE_MISMATCH`
  - `COMPILE_FAIL` (when no generated normalized file exists)

- [ ] **Step 1: Add failing classifier test fixtures**

Use tiny normalized text fixtures where:
- one declaration is missing and unused -> `MISSING_DECL_UNUSED`,
- one declaration is missing but its identifier appears in generated body -> `MISSING_DECL_USED`,
- generated has an extra declaration -> `EXTRA_DECL`,
- a body item differs -> `BODY_DIFF`,
- identical files -> `MATCH`.

- [ ] **Step 2: Run and verify the failures**

Expected before implementation: `classify.py` does not exist.

- [ ] **Step 3: Implement the classifier**

Algorithm:
1. Parse `MODULE`, `PARAM`, `PORT`, `BODY` lines; if the `MODULE` names differ, classify `MODULE_MISMATCH`.
2. Compare parameter/port/body multisets.
3. For each missing declaration:
   - Extract its name.
   - Search generated `BODY` text with a word-boundary regex.
   - If found, classify `MISSING_DECL_USED`; otherwise `MISSING_DECL_UNUSED`.
4. Extra declarations -> `EXTRA_DECL`.
5. Body mismatch -> `BODY_DIFF`.
6. No differences -> `MATCH`.

- [ ] **Step 4: Run classifier tests**

```bash
python3 tests/slang-mhdlc/realproj/dwc/x16_strip/classify_test.py
```

Expected: all fixture classifications pass.

---

### Task 3: Runner and ctest target

**Files:**
- Create: `tests/slang-mhdlc/realproj/dwc/x16_strip/run_test.sh`
- Modify: `tests/slang-mhdlc/CMakeLists.txt` (add `dwc-x16-strip` ctest target).

**Interfaces:**
- Runner inputs:
  - `DWC_SRC` (or default source root)
  - `tests/x16/DWC_pcie_ctl.local.f`
  - `build/mhdlc`
  - `build/tests/slang-mhdlc/dwc_strip_module`
- Outputs under `tests/slang-mhdlc/realproj/dwc/x16_strip/`:
  - `mhdl/<module>.mhdl`
  - `sv/<module>.sv`
  - `log/<module>.log`
  - `report.tsv` and `report.md`

- [ ] **Step 1: Add a failing ctest target**

Add:

```cmake
add_test(
  NAME dwc-x16-strip
  COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/realproj/dwc/x16_strip/run_test.sh --build
)
set_tests_properties(dwc-x16-strip PROPERTIES TIMEOUT 1200 SKIP_RETURN_CODE 4)
```

Expected before implementation: the runner does not exist and ctest fails.

- [ ] **Step 2: Implement the runner**

Runner steps:
1. Resolve `DWC_SRC`; if absent, print `SKIP` and exit 4.
2. Read and re-root `tests/x16/DWC_pcie_ctl.local.f`.
3. For each `.sv` entry in order:
   - run `dwc_strip_module generate <file> mhdl/`
4. For every generated `<module>.mhdl`:
   - compile with `mhdlc -mb mhdl -ib "$DWC_SRC" -o sv <module>.mhdl`
   - record exit code and stderr
5. For every module that compiled:
   - normalize the original module and generated module
   - run `classify.py`
6. Write `report.tsv` with columns:
   `module, classification, compile_rc, details`
7. Write `report.md` with counts per classification and the first difference details for every non-MATCH module.
8. Exit 0 when the report is produced; do not fail the suite on individual classification differences.

- [ ] **Step 3: Run the new suite**

```bash
bash tests/slang-mhdlc/realproj/dwc/x16_strip/run_test.sh --build
ctest --test-dir build -R '^dwc-x16-strip$' --output-on-failure
```

Expected: suite processes every module and produces the report.

---

### Task 4: Full run, analysis, classifier refinement, and workbook record

**Files:**
- Modify: `tests/slang-mhdlc/realproj/dwc/x16_strip/classify.py`
- Modify: `tests/slang-mhdlc/realproj/dwc/x16_strip/classify_test.py`
- Modify: `tests/slang-mhdlc/realproj/dwc/x16_strip/run_test.sh` (only if needed for refined report fields)
- Modify: `docs/workbook.org` item 10.
- Optional: update `tests/slang-mhdlc/realproj/dwc/README.md` with the new suite.

- [ ] **Step 1: Refine declaration comparison**

Update the classifier so declaration differences are separated into:
- name absent in generated (`MISSING_DECL_USED` / `MISSING_DECL_UNUSED`),
- name present but normalized declaration text differs (`DECL_TYPE_DIFF`),
- extra name in generated (`EXTRA_DECL`).

Keep body mismatch as `BODY_DIFF`, module name mismatch as `MODULE_MISMATCH`, and compile failure as `COMPILE_FAIL`.

- [ ] **Step 2: Run the full DWC x16 suite**

```bash
bash tests/slang-mhdlc/realproj/dwc/x16_strip/run_test.sh --build
```

- [ ] **Step 3: Inspect `report.md` and `report.tsv`**

For every non-`MATCH` module, record:
- classification,
- missing/extra/type-different declaration or body diff,
- compile error if `COMPILE_FAIL`.

- [ ] **Step 4: Detect and record compiler defects**

The Task 3 review found:
- four generated `.sv` files contain NUL/non-ASCII garbage in `localparam` text, causing unstable `MISSING_DECL_UNUSED` classification;
- 59 modules crash `mhdlc` with SIGSEGV;
- many `MISSING_DECL_USED` rows actually contain the declaration name but differ in inferred type text.

Record these as distinct compiler-defect TODO items in the workbook, not as over-deletion.

- [ ] **Step 5: Classify root causes**

Use the refined report to determine:
- `MISSING_DECL_USED`, `DECL_TYPE_DIFF`, `EXTRA_DECL`, `BODY_DIFF`, or `COMPILE_FAIL` with a used identifier -> compiler bug;
- `MISSING_DECL_UNUSED` where the identifier is genuinely absent from the remaining body -> over-deletion;
- `COMPILE_FAIL` caused by an absent dependency/module -> corpus/generator limitation;
- `MODULE_MISMATCH` -> generator/compiler naming defect.

- [ ] **Step 6: Update workbook**

Mark item 10 `[X]` only after:
- every module in the file list has a report row,
- the suite is registered in ctest,
- root causes and distinct compiler defects are recorded.

- [ ] **Step 7: Run full existing regression**

```bash
ctest --test-dir build --output-on-failure
```

Required: 44/44 plus the new `dwc-x16-strip` target pass (or skip cleanly when the external source root is absent).
