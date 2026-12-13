# Bison Parser Upgrade to 3.8

## TL;DR

> **Quick Summary**: Upgrade 4 Bison grammar files from target version 2.5 (or no version) to Bison 3.8. Update deprecated directives (`%error-verbose`, `%define` syntax), add `%require "3.8"`, and create a test suite to verify parser correctness. vpp.y also needs `%require` added to its legacy C API grammar.
> 
> **Deliverables**:
> - Updated mparser.y, svparser.y, mpp.y, vpp.y grammar files with Bison 3.8 compatible syntax
> - Test input files for each parser (MetaHDL, SystemVerilog, VPP, MPP)
> - Build verification: all 4 parsers compile cleanly with bison 3.8 and flex 2.6.4
> - Parser output verification: golden-file comparison of generated .output files
> 
> **Estimated Effort**: Medium
> **Parallel Execution**: YES - 3 waves
> **Critical Path**: T1 (deprecated directive fixes) → T5 (build verification) → T6 (test execution)

---

## Context

### Original Request
Upgrade the Bison/Flex based parser project to the latest Bison version (3.8, system has 3.8.2 installed).

### Interview Summary
**Key Discussions**:
- **Target version**: Bison 3.8 (latest stable, matches installed 3.8.2)
- **Build system**: Use installed bison binary, no custom installation
- **Testing**: Create custom test suite — reference other bison/flex projects for test case patterns
- **Flex**: No changes needed, flex 2.6.4 confirmed compatible

**Research Findings**:
- Project has 4 grammar files in `mhdlc/src/`: mparser.y, svparser.y, mpp.y (all targeting 2.5), vpp.y (no version, legacy C yacc)
- 3 files use C++ skeleton (`lalr1.cc`) with GLR parser, 1 uses traditional C API
- Two deprecated patterns identified: `%error-verbose` and old `%define` syntax for `parser_class_name`

### Metis Review
Not yet consulted — auto-proceeding to plan generation.

---

## Work Objectives

### Core Objective
Upgrade all 4 Bison grammar files to be fully compatible with Bison 3.8, replacing deprecated directives while preserving exact grammar behavior.

### Concrete Deliverables
- Updated grammar files: mparser.y, svparser.y, mpp.y, vpp.y
- Test input files: 1 per parser (minimal valid input that exercises core grammar paths)
- Build succeeds: `make` in mhdlc/src/ produces .bison.cc and .bison.hh from all 4 parsers
- Parser behavior preserved: existing expect counts match (2 shift/reduce conflicts in mparser.y)

### Definition of Done
- [ ] `cd mhdlc/src && make clean && make` succeeds with zero warnings from bison 3.8
- [ ] bison generates location.hh, stack.hh files without error
- [ ] All 4 .bison.cc and .bison.hh files are generated
- [ ] Test inputs produce valid parse trees (no syntax errors on known-valid inputs)

### Must Have
- All deprecated bison directives replaced with 3.8 equivalents
- `%require "3.8"` added to all grammar files
- Grammar rules MUST NOT change — only directive updates
- Expected conflict counts preserved (mparser.y: `%expect 2`)

### Must NOT Have (Guardrails)
- NO grammar rule changes — only `%define`, `%require`, and deprecation fixes
- NO flex lexer changes (user confirmed flex is fine)
- NO C++ wrapper file changes unless absolutely required by bison 3.8 output API changes
- NO new features, bug fixes, or refactoring — pure version upgrade

---

## Verification Strategy (MANDATORY)

### Test Decision
- **Infrastructure exists**: YES (Makefile with build targets, test/ directory exists)
- **Automated tests**: None (no unit test framework in this project)
- **Framework**: None — verification via build compilation + parser test inputs
- **Agent-Executed QA**: ALWAYS (mandatory for all tasks)

### QA Policy
Every task MUST include agent-executed QA scenarios:
- **Build verification**: Run `make`, check exit code, scan stderr for bison warnings
- **Parser test inputs**: Run `mhdlc` on crafted input files, verify parse success
- **Golden output comparison**: Compare `.output` files for conflict counts and state tables

---

## Execution Strategy

### Parallel Execution Waves

```
Wave 1 (Directive fixes — 3 independent files, MAX PARALLEL):
├── Task 1: mparser.y — Update deprecated directives [quick]
├── Task 2: svparser.y — Update deprecated directives [quick]
└── Task 3: mpp.y — Update deprecated directives [quick]

Wave 2 (Legacy C parser + tests — 3 independent tasks):
├── Task 4: vpp.y — Add %require, verify C API compat [quick]
├── Task 5: Create test input files for all 4 parsers [unspecified-high]
└── Task 6: Update Makefile bison version requirements [quick]

Wave 3 (Build + validate):
├── Task 7: Build verification — make clean && make [quick]
├── Task 8: Parser test execution — run mhdlc on test inputs [unspecified-high]
└── Task 9: Final verification — check expect counts, output files [deep]

Critical Path: T1/T2/T3 → T5 → T7 → T8 → T9
Parallel Speedup: ~60% faster than sequential
Max Concurrent: 3 (Waves 1 & 2)
```

### Agent Dispatch Summary
- **Wave 1**: 3 tasks — T1-T3 → `quick`
- **Wave 2**: 3 tasks — T4 → `quick`, T5 → `unspecified-high`, T6 → `quick`
- **Wave 3**: 3 tasks — T7 → `quick`, T8 → `unspecified-high`, T9 → `deep`

---

## TODOs

- [ ] 1. **mparser.y — Update deprecated Bison directives**

  **What to do**:
  1. Replace `%error-verbose` with `%define parse.error verbose` (line 5)
  2. Replace `%define "parser_class_name" "mParser"` with `%define api.parser.class {mParser}` (line 15)
  3. Update `%require "2.5"` to `%require "3.8"` (line 1)
  4. Verify no other deprecated patterns exist in the file

  **Must NOT do**:
  - Change any grammar rules, tokens, or type declarations
  - Modify `%glr-parser`, `%verbose`, `%debug`, `%locations` directives
  - Touch any C++ action code in semantic actions (%% onwards)

  **Recommended Agent Profile**:
  - **Category**: `quick`
    - Reason: Simple find-and-replace of deprecated bison directives
  - **Skills**: `[]`
  
  **Parallelization**:
  - **Can Run In Parallel**: YES
  - **Parallel Group**: Wave 1 (with Tasks 2, 3)
  - **Blocks**: Task 7 (build verification)
  - **Blocked By**: None

  **References**:
  - **Source file**: `mhdlc/src/mparser.y` — file to modify
  - **Pattern reference**: `mhdlc/src/svparser.y:1-20` — identical directive pattern, will apply same fixes
  - **Pattern reference**: `mhdlc/src/mpp.y:1-20` — identical directive pattern, will apply same fixes
  - **Makefile**: `mhdlc/src/Makefile:89-90` — bison invocation for this file

  **Acceptance Criteria**:
  - [ ] Line 1: `%require "3.8"`
  - [ ] Line 5: `%define parse.error verbose` (replaces `%error-verbose`)
  - [ ] Line 15: `%define api.parser.class {mParser}` (replaces old syntax)
  - [ ] All other lines unchanged

  **QA Scenarios**:

  ```
  Scenario: Verify directive replacements are syntactically valid
    Tool: Bash
    Steps:
      1. Run: cd mhdlc/src && bison --output=/dev/null mparser.y 2>&1
      2. Assert: exit code is 0
      3. Assert: stderr does not contain "deprecated" or "warning"
    Expected Result: bison 3.8 processes mparser.y cleanly
    Failure Indicators: bison syntax error, deprecated directive warning
    Evidence: .sisyphus/evidence/task-1-directive-valid.txt

  Scenario: Verify grammar rules unchanged
    Tool: Bash
    Steps:
      1. Run: git diff mparser.y | grep -c '^[-+]' (count changed lines)
      2. Assert: Exactly 6 lines changed (3 removals, 3 additions for 3 directives)
    Expected Result: Only directive lines changed, grammar untouched
    Evidence: .sisyphus/evidence/task-1-diff-check.txt
  ```

- [ ] 2. **svparser.y — Update deprecated Bison directives**

  **What to do**:
  1. Replace `%error-verbose` with `%define parse.error verbose` (line 5)
  2. Replace `%define "parser_class_name" "svParser"` with `%define api.parser.class {svParser}` (line 14)
  3. Update `%require "2.5"` to `%require "3.8"` (line 1)

  **Must NOT do**:
  - Change any grammar rules or action code
  - Modify lexer or wrapper files

  **Recommended Agent Profile**:
  - **Category**: `quick`
    - Reason: Identical pattern to Task 1, simple directive replacements
  - **Skills**: `[]`

  **Parallelization**:
  - **Can Run In Parallel**: YES
  - **Parallel Group**: Wave 1 (with Tasks 1, 3)
  - **Blocks**: Task 7 (build verification)
  - **Blocked By**: None

  **References**:
  - **Source file**: `mhdlc/src/svparser.y` — file to modify
  - **Pattern reference**: `mhdlc/src/mparser.y:1-20` — same directive pattern, reference for verification
  - **Makefile**: `mhdlc/src/Makefile:96-97` — bison invocation for this file

  **Acceptance Criteria**:
  - [ ] Line 1: `%require "3.8"`
  - [ ] Line 5: `%define parse.error verbose`
  - [ ] Line 14: `%define api.parser.class {svParser}`

  **QA Scenarios**:

  ```
  Scenario: Verify directive replacements are syntactically valid
    Tool: Bash
    Steps:
      1. Run: cd mhdlc/src && bison --output=/dev/null svparser.y 2>&1
      2. Assert: exit code is 0
      3. Assert: stderr does not contain "deprecated" or "warning"
    Expected Result: bison 3.8 processes svparser.y cleanly
    Evidence: .sisyphus/evidence/task-2-directive-valid.txt

  Scenario: Verify grammar rules unchanged
    Tool: Bash
    Steps:
      1. Run: git diff svparser.y | grep -c '^[-+]'
      2. Assert: Exactly 6 lines changed (3 directives × 2 lines each)
    Expected Result: Only directive lines changed
    Evidence: .sisyphus/evidence/task-2-diff-check.txt
  ```

- [ ] 3. **mpp.y — Update deprecated Bison directives**

  **What to do**:
  1. Replace `%error-verbose` with `%define parse.error verbose` (line 5)
  2. Replace `%define "parser_class_name" "mppParser"` with `%define api.parser.class {mppParser}` (line 14)
  3. Update `%require "2.5"` to `%require "3.8"` (line 1)

  **Must NOT do**:
  - Change any grammar rules or action code

  **Recommended Agent Profile**:
  - **Category**: `quick`
    - Reason: Identical pattern to Tasks 1 and 2
  - **Skills**: `[]`

  **Parallelization**:
  - **Can Run In Parallel**: YES
  - **Parallel Group**: Wave 1 (with Tasks 1, 2)
  - **Blocks**: Task 7 (build verification)
  - **Blocked By**: None

  **References**:
  - **Source file**: `mhdlc/src/mpp.y` — file to modify
  - **Pattern reference**: `mhdlc/src/mparser.y:1-20` — same directive pattern
  - **Makefile reference**: Not built separately in Makefile (mpp.l is stub), but still needs upgrade

  **Acceptance Criteria**:
  - [ ] Line 1: `%require "3.8"`
  - [ ] Line 5: `%define parse.error verbose`
  - [ ] Line 14: `%define api.parser.class {mppParser}`

  **QA Scenarios**:

  ```
  Scenario: Verify directive replacements are syntactically valid
    Tool: Bash
    Steps:
      1. Run: cd mhdlc/src && bison --output=/dev/null mpp.y 2>&1
      2. Assert: exit code is 0
      3. Assert: stderr does not contain "deprecated" or "warning"
    Expected Result: bison 3.8 processes mpp.y cleanly
    Evidence: .sisyphus/evidence/task-3-directive-valid.txt
  ```

- [ ] 4. **vpp.y — Add %require and verify C API compatibility**

  **What to do**:
  1. Add `%require "3.8"` at the top of the file (before `%output = "vpp.bison.cc"`)
  2. Keep existing C API patterns: `yyerror(char *s)` signature, `%union`, `%token` — all still valid in 3.8
  3. Verify that `yyclearin` and `yyerrok` macros (used in error recovery at line 178-179) are still supported
  4. No `%error-verbose` or `%define` to fix — this file doesn't use them

  **Must NOT do**:
  - Change to C++ skeleton (`lalr1.cc`) — this is intentionally a C API parser
  - Change the `yyerror(char *s)` function signature — it's still valid in Bison 3.8
  - Modify any grammar rules or action code

  **Recommended Agent Profile**:
  - **Category**: `quick`
    - Reason: Adding one directive line and verifying compatibility
  - **Skills**: `[]`

  **Parallelization**:
  - **Can Run In Parallel**: YES
  - **Parallel Group**: Wave 2 (with Tasks 5, 6)
  - **Blocks**: Task 7 (build verification)
  - **Blocked By**: None

  **References**:
  - **Source file**: `mhdlc/src/vpp.y` — file to modify
  - **Pattern reference**: `mhdlc/src/Makefile:105-106` — bison invocation for this file
  - **Lexer**: `mhdlc/src/vpp.l:10` — uses `vpp.bison.hh` header, validates C API still works

  **Acceptance Criteria**:
  - [ ] Line 1: `%require "3.8"` (new line added)
  - [ ] All existing patterns preserved: C-style `%output = "..."`, `%union`, `%token`, `yyerror(char *s)`
  - [ ] Error recovery macros `yyclearin` and `yyerrok` still work

  **QA Scenarios**:

  ```
  Scenario: Verify vpp.y compiles with Bison 3.8
    Tool: Bash
    Steps:
      1. Run: cd mhdlc/src && bison --output=/dev/null vpp.y 2>&1
      2. Assert: exit code is 0
      3. Assert: no warnings or errors
    Expected Result: bison 3.8 processes vpp.y cleanly
    Evidence: .sisyphus/evidence/task-4-vpp-compile.txt

  Scenario: Verify C API error recovery works
    Tool: Bash
    Steps:
      1. Create test input with syntax error: echo '`if {BAD TOKEN}' > /tmp/vpp_err_test.mh
      2. Run: cd mhdlc/src && make vpp.bison.cc vpp.flex.cc && ./vpp.bison.cc < /tmp/vpp_err_test.mh 2>&1
      3. Assert: parser doesn't crash, reports error gracefully
    Expected Result: Error recovery handles bad input without segfault
    Evidence: .sisyphus/evidence/task-4-error-recovery.txt
  ```

- [ ] 5. **Create test input files for all 4 parsers**

  **What to do**:
  Create a `mhdlc/test/inputs/` directory with minimal valid input files that exercise each parser's core grammar:

  1. **mparser test** (`test_mh_basic.mh`): Exercise MetaHDL parser with:
     - Module declaration with input/output ports
     - Parameter declaration and assignment
     - Variable declaration (wire, reg, logic types)
     - Expression with operators
     - Assign block
     - Combinational block with if/case statements
     - FSM block (MetaHDL-specific construct)

  2. **svparser test** (`test_sv_module.v`): Exercise SystemVerilog parser with:
     - Module with ANSI port declarations
     - Parameter port list
     - Port declarations (input, output, inout)
     - Body with basic declarations

  3. **vpp test** (`test_vpp.vh`): Exercise VPP preprocessor with:
     - `define` macro
     - `ifdef`/`endif` conditional
     - `let` assignment
     - Basic arithmetic expressions

  4. **mpp test** (`test_mpp.mh`): Exercise MPP preprocessor with:
     - `define` macro with parameters
     - `ifdef`/`else`/`endif` conditional
     - `for` loop
     - Arithmetic function calls (`log2`, `max`, etc.)

  **Must NOT do**:
  - Test edge cases (that's for later expansion)
  - Include invalid inputs (those are negative tests, separate task)

  **Recommended Agent Profile**:
  - **Category**: `unspecified-high`
    - Reason: Requires understanding each parser's grammar to create valid inputs that exercise meaningful code paths
  - **Skills**: `[]`

  **Parallelization**:
  - **Can Run In Parallel**: YES
  - **Parallel Group**: Wave 2 (with Tasks 4, 6)
  - **Blocks**: Task 8 (parser test execution)
  - **Blocked By**: None

  **References**:
  - **Grammar**: `mhdlc/src/mparser.y` — MetaHDL grammar for test input creation
  - **Grammar**: `mhdlc/src/svparser.y` — SystemVerilog grammar for test input creation
  - **Grammar**: `mhdlc/src/vpp.y` — VPP grammar for test input creation
  - **Grammar**: `mhdlc/src/mpp.y` — MPP grammar for test input creation
  - **Existing tests**: `mhdlc/test/` — reference for expected test structure

  **Acceptance Criteria**:
  - [ ] `mhdlc/test/inputs/` directory exists
  - [ ] 4 test files created, one per parser
  - [ ] Each file is syntactically valid per its parser's grammar
  - [ ] Each file includes comments explaining what grammar features it tests

  **QA Scenarios**:

  ```
  Scenario: Verify test input files exist and are non-empty
    Tool: Bash
    Steps:
      1. Run: ls -la mhdlc/test/inputs/
      2. Assert: 4 files present
      3. Assert: each file has at least 5 lines
    Expected Result: All test input files present with meaningful content
    Evidence: .sisyphus/evidence/task-5-test-files-exist.txt

  Scenario: Verify test input files reference valid grammar constructs
    Tool: Bash
    Steps:
      1. For each input file, grep constructs against source grammar
      2. Example: grep -f test_mh_basic.mh mhdlc/src/mparser.y (check token references)
      3. Assert: at least 5 distinct grammar constructs per parser
    Expected Result: Each test file exercises significant grammar coverage
    Evidence: .sisyphus/evidence/task-5-grammar-coverage.txt
  ```

- [ ] 6. **Update Makefile bison version requirements**

  **What to do**:
  1. Update `mhdlc/src/Makefile` to add version check or documentation for required bison 3.8
  2. Update `.depend` generation to include bison output files correctly
  3. Ensure bison invocation (`$(BISON) $^`) works with all 4 grammar files (it already uses generic bison binary, no changes needed to the invocation itself)
  4. Add a comment documenting the required bison version

  **Must NOT do**:
  - Change the build structure or parallelism
  - Add new build targets (unless needed for testing)
  - Change flex invocation

  **Recommended Agent Profile**:
  - **Category**: `quick`
    - Reason: Simple comment addition, no functional build changes needed
  - **Skills**: `[]`

  **Parallelization**:
  - **Can Run In Parallel**: YES
  - **Parallel Group**: Wave 2 (with Tasks 4, 5)
  - **Blocks**: Task 7 (build verification)
  - **Blocked By**: None

  **References**:
  - **Source file**: `mhdlc/src/Makefile` — file to modify (lines 74-106 are bison rules)
  - **Bison rules**: Lines 89-90, 96-97, 105-106 — already generic, no changes needed

  **Acceptance Criteria**:
  - [ ] Makefile includes comment documenting bison 3.8 requirement
  - [ ] Makefile clean target still removes all generated files including version.hh
  - [ ] `make clean` removes: location.hh position.hh stack.hh variant.hh

  **QA Scenarios**:

  ```
  Scenario: Verify Makefile still works after changes
    Tool: Bash
    Steps:
      1. Run: cd mhdlc/src && make clean 2>&1
      2. Assert: exit code is 0
      3. Assert: generated files (*.bison.cc, *.bison.hh, location.hh, etc.) are removed
    Expected Result: Makefile clean target works correctly
    Evidence: .sisyphus/evidence/task-6-makefile-clean.txt
  ```

- [ ] 7. **Build verification — make clean && make**

  **What to do**:
  1. Run `make clean && make` in mhdlc/src/
  2. Capture bison output — verify no warnings or errors
  3. Verify all generated files exist: location.hh, position.hh, stack.hh, *.bison.cc, *.bison.hh
  4. Verify C++ compilation succeeds (no type errors from new bison headers)
  5. Check that `%expect 2` in mparser.y still matches (2 shift/reduce conflicts expected)

  **Must NOT do**:
  - Fix any grammar errors (if they exist, report and rollback)
  - Change any source files

  **Recommended Agent Profile**:
  - **Category**: `quick`
    - Reason: Running build commands and checking output
  - **Skills**: `[]`

  **Parallelization**:
  - **Can Run In Parallel**: YES
  - **Parallel Group**: Wave 3 (with Tasks 8, 9)
  - **Blocks**: None (final verification wave)
  - **Blocked By**: Tasks 1, 2, 3, 4, 5, 6

  **References**:
  - **Build dir**: `mhdlc/src/` — working directory for build
  - **Expected outputs**: location.hh, position.hh, stack.hh, mparser.bison.cc, svparser.bison.cc, vpp.bison.cc, mppParser.bison.cc, plus corresponding .hh files
  - **Makefile**: `mhdlc/src/Makefile:18` — BISON_AUX_INC lists expected auxiliary files

  **Acceptance Criteria**:
  - [ ] `make clean && make` exits with code 0
  - [ ] bison produces no warnings (including no deprecated directive warnings)
  - [ ] C++ compilation produces no errors
  - [ ] Expected bison auxiliary files generated (location.hh, position.hh, stack.hh)
  - [ ] mparser.y: expect count matches (2 conflicts)

  **QA Scenarios**:

  ```
  Scenario: Full build succeeds with no warnings
    Tool: Bash
    Steps:
      1. Run: cd mhdlc/src && make clean && make 2>&1 | tee /tmp/build-output.log
      2. Assert: exit code is 0
      3. Assert: no "deprecated" or "warning" in build output (except expected shift/reduce conflicts)
      4. Assert: all expected .bison.cc and .bison.hh files exist
    Expected Result: Clean build with zero warnings
    Failure Indicators: build failure, deprecated directive warnings, missing files
    Evidence: .sisyphus/evidence/task-7-full-build.log

  Scenario: Verify bion auxiliary files generated correctly
    Tool: Bash
    Steps:
      1. Run: ls -la location.hh position.hh stack.hh mppParser.bison.hh
      2. Assert: all files exist and are non-empty
      3. Run: grep "BISON" location.hh (verify it says 3.8 in the header)
      4. Assert: generated file headers reference Bison 3.8
    Expected Result: Auxiliary files are generated by Bison 3.8
    Evidence: .sisyphus/evidence/task-7-auxiliary-files.txt
  ```

- [ ] 8. **Parser test execution — run test inputs against parsers**

  **What to do**:
  1. Build the mhdlc executable if not already built
  2. Run each test input file through the mhdlc parser
  3. For vpp: run the vpp preprocessor on test inputs
  4. Capture parse results and verify no unexpected errors
  5. For MetaHDL: verify the parser produces expected AST output (no crash, no syntax errors)

  **Must NOT do**:
  - Modify parser behavior to make tests pass
  - Change test inputs to hide real issues

  **Recommended Agent Profile**:
  - **Category**: `unspecified-high`
    - Reason: Requires running the mhdlc executable, understanding output, and diagnosing any failures
  - **Skills**: `[]`

  **Parallelization**:
  - **Can Run In Parallel**: YES
  - **Parallel Group**: Wave 3 (with Tasks 7, 9)
  - **Blocks**: None (final verification wave)
  - **Blocked By**: Tasks 5, 7

  **References**:
  - **Executable**: `mhdlc/src/mhdlc` — built executable
  - **Test inputs**: `mhdlc/test/inputs/` — created in Task 5
  - **Existing tests**: `mhdlc/test/Makefile` — reference for test execution patterns

  **Acceptance Criteria**:
  - [ ] test_mh_basic.mh parses without syntax errors
  - [ ] test_sv_module.v parses without syntax errors
  - [ ] test_vpp.vh processes through VPP without errors
  - [ ] test_mpp.mh processes through MPP without errors

  **QA Scenarios**:

  ```
  Scenario: MetaHDL parser handles test input
    Tool: Bash (or interactive_bash if interactive)
    Steps:
      1. Run: cd mhdlc/src && ./mhdlc ../../test/inputs/test_mh_basic.mh 2>&1
      2. Assert: exit code is 0
      3. Assert: stderr does not contain "syntax error"
    Expected Result: MetaHDL parser processes test file successfully
    Failure Indicators: syntax error, parse failure, segfault
    Evidence: .sisyphus/evidence/task-8-mh-parse.txt

  Scenario: VPP preprocessor handles test input
    Tool: Bash
    Steps:
      1. Run: cd mhdlc/src && ./mhdlc --vpp ../../test/inputs/test_vpp.vh 2>&1 || true
      2. Assert: no crashes or segfaults
      3. Assert: macro expansion produces output (check output files)
    Expected Result: VPP preprocessor runs without crashes
    Evidence: .sisyphus/evidence/task-8-vpp-process.txt

  Scenario: Invalid input is rejected gracefully
    Tool: Bash
    Steps:
      1. Create input with deliberate syntax error: echo 'syntax {error here} bad' > /tmp/bad_test.mh
      2. Run: cd mhdlc/src && ./mhdlc /tmp/bad_test.mh 2>&1
      3. Assert: exit code is non-zero
      4. Assert: stderr contains error message
    Expected Result: Parser reports error gracefully for invalid input
    Evidence: .sisyphus/evidence/task-8-bad-input.txt
  ```

- [ ] 9. **Final verification — comprehensive upgrade check**

  **What to do**:
  1. Verify ALL 4 grammar files have `%require "3.8"` at the top
  2. Verify NO instances of `%error-verbose` exist in any file
  3. Verify NO instances of old `%define "parser_class_name"` syntax exist
  4. Check that bison-generated output files reference version 3.8 in header comments
  5. Run a final `make clean && make` to confirm reproducibility
  6. Compare conflict counts: mparser.y should still report 2 shift/reduce conflicts
  7. Verify stack.hh, location.hh, position.hh headers are generated with 3.8-compatible content

  **Must NOT do**:
  - Make any code changes at this point
  - Fix any remaining issues (report them, don't fix)

  **Recommended Agent Profile**:
  - **Category**: `deep`
    - Reason: Comprehensive verification across all files, requires thorough checking
  - **Skills**: `[]`

  **Parallelization**:
  - **Can Run In Parallel**: YES
  - **Parallel Group**: Wave 3 (with Tasks 7, 8)
  - **Blocks**: None (final verification)
  - **Blocked By**: All previous tasks

  **References**:
  - **All grammar files**: mhdlc/src/{mparser.y, svparser.y, mpp.y, vpp.y}
  - **Generated files**: All *.bison.cc, *.bison.hh, location.hh, position.hh, stack.hh files

  **Acceptance Criteria**:
  - [ ] Zero instances of deprecated bison directives remain
  - [ ] All 4 grammar files have `%require "3.8"`
  - [ ] bison version in generated headers reads 3.8
  - [ ] Final build succeeds cleanly
  - [ ] Conflict counts unchanged from baseline

  **QA Scenarios**:

  ```
  Scenario: Grep for all deprecated patterns
    Tool: Bash
    Steps:
      1. Run: grep -rn '%error-verbose' mhdlc/src/*.y
      2. Assert: zero matches
      3. Run: grep -rn 'parser_class_name' mhdlc/src/*.y
      4. Assert: zero matches
      5. Run: grep -rn '%require' mhdlc/src/*.y
      6. Assert: exactly 4 matches (one per file), all containing "3.8"
    Expected Result: No deprecated directives, all files require 3.8
    Evidence: .sisyphus/evidence/task-9-deprecated-check.txt

  Scenario: Verify generated file headers reference Bison 3.8
    Tool: Bash
    Steps:
      1. Run: head -5 mhdlc/src/mparser.bison.cc | grep "3.8"
      2. Run: head -5 mhdlc/src/svparser.bison.hh | grep "3.8"
      3. Run: head -5 mhdlc/src/vpp.bison.cc | grep "3.8"
      4. Assert: all 3 checks return matches (3 parser main files + mpp)
    Expected Result: All generated files show Bison 3.8 in header
    Evidence: .sisyphus/evidence/task-9-version-headers.txt

  Scenario: Full clean build reproducibility check
    Tool: Bash
    Steps:
      1. Run: cd mhdlc/src && make clean && make 2>&1
      2. Assert: exit code 0
      3. Run: make clean && make 2>&1
      4. Assert: identical output (reproducible)
    Expected Result: Two consecutive clean builds produce identical results
    Evidence: .sisyphus/evidence/task-9-reproducibility.log
  ```

---

## Final Verification Wave (MANDATORY — after ALL implementation tasks)

- [ ] F1. **Plan Compliance Audit** — `oracle`
  Read the plan end-to-end. For each "Must Have": verify directive replacements exist in .y files (grep for `parse.error verbose`, `api.parser.class`, `%require "3.8"`). For each "Must NOT Have": search codebase for forbidden patterns (%error-verbose, parser_class_name) — reject with file:line if found. Check all evidence files exist in .sisyphus/evidence/. Compare deliverables against plan.
  Output: `Must Have [N/N] | Must NOT Have [N/N] | Tasks [N/N] | VERDICT: APPROVE/REJECT`

- [ ] F2. **Code Quality Review** — `unspecified-high`
  Run `make clean && make` from mhdlc/src/. Review all changed .y files for: accidental grammar rule changes, formatting changes beyond directives. Check that no flex (.l) files were modified. Verify bison output has no warnings.
  Output: `Build [PASS/FAIL] | Lint [PASS/FAIL] | Files [N clean/N issues] | VERDICT: APPROVE/REJECT`

- [ ] F3. **Real Manual QA** — `unspecified-high`
  Execute ALL QA scenarios from ALL tasks — run build, test inputs, verify error handling. Test with invalid inputs to confirm error messages are still descriptive. Save to `.sisyphus/evidence/final-qa/`.
  Output: `Scenarios [N/N pass] | Integration [N/N] | Edge Cases [N tested] | VERDICT: APPROVE/REJECT`

- [ ] F4. **Scope Fidelity Check** — `deep`
  For each task: read "What to do", read actual diff (git log/diff). Verify 1:1 — only directive changes, no grammar modifications. Detect cross-task contamination. Flag any unaccounted changes to .l or .cc files.
  Output: `Tasks [N/N compliant] | Contamination [CLEAN/N issues] | Unaccounted [CLEAN/N files] | VERDICT: APPROVE/REJECT`

---

## Commit Strategy

- **1**: `chore(parser): upgrade bison directives to 3.8 - mparser.y, svparser.y, mpp.y, vpp.y`
  - Files: mparser.y, svparser.y, mpp.y, vpp.y
- **2**: `test(parser): add minimal test input files for all 4 parsers`
  - Files: test/inputs/test_mh_basic.mh, test/inputs/test_sv_module.v, test/inputs/test_vpp.vh, test/inputs/test_mpp.mh
- **3**: `chore(build): document bison 3.8 requirement in Makefile`
  - Files: Makefile

---

## Success Criteria

### Verification Commands
```bash
cd mhdlc/src && bison --version                    # Expected: "bison (GNU Bison) 3.8.x"
cd mhdlc/src && make clean && make                 # Expected: exit 0, no warnings
grep '%require "3.8"' mparser.y svparser.y mpp.y vpp.y  # Expected: 4 matches
grep '%error-verbose' mparser.y svparser.y mpp.y vpp.y    # Expected: 0 matches
```

### Final Checklist
- [ ] All "Must Have" requirements met (deprecated directives replaced, %require added)
- [ ] All "Must NOT Have" absent (no grammar changes, no flex changes)
- [ ] Build succeeds cleanly with zero warnings
- [ ] All test input files parse without errors
- [ ] Generated bison output files reference version 3.8
