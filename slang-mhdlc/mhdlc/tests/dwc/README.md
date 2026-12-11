# DWC PCIe complex-SystemVerilog integration test (M1 Task 36)

Integration test for the M1 compiler against the real Synopsys DWC PCIe
controller. It exercises the parts that synthetic fixtures cannot:

- interface extraction from the 254 KB, 4383-line `pex16_DWC_pcie_ctl.sv`
  header, including its macro-sized ANSI port list (942 ports, 1 parameter),
- MetaHDL port inference driven by the extracted interface (every connected
  net gets the DWC port's direction and width),
- code generation with 942 expanded `.port(net)` connections plus `assign`,
  `ff-endff` and `fsm-endfsm` blocks,
- a slang parse of the generated file, and a best-effort elaboration of the
  generated top against the complete DWC library.

## External dependency

| item | value |
|---|---|
| source root | `DWC_SRC`, else `/Users/zh0019/works/h/naqu/src/naqu/design/pcie/x16/i_DWC_pcie_ctl_X16/src` |
| top file | `<root>/pex16_DWC_pcie_ctl.sv` (module `pex16_DWC_pcie_ctl`) |
| file list | `<root>/DWC_pcie_ctl.lst` (673 files, used only for elaboration) |

If `DWC_SRC` is unset and the default root does not exist, the test prints
`SKIP: DWC source root not found (set DWC_SRC to i_DWC_pcie_ctl_X16/src)` and
exits 0. An explicitly set but invalid `DWC_SRC` is a configuration error
(exit 1), not a skip. Everything the test needs is inside `DWC_SRC`; nothing is
vendored.

## Input: `top_pcie.mhdl`

The input uses the module header as the source of truth for the instance. The
DWC ports below are connected explicitly; every other DWC port keeps the
MetaHDL default same-name connection, so the generated instance has all 942
connections:

```systemverilog
pex16_DWC_pcie_ctl u_dwc ( .core_clk(core_clk), ... .tdata_dti_up(tdata_dti_up) );
```

| DWC port | DWC dir | used by | inferred in generated top |
|---|---|---|---|
| `core_clk` | input | `metahdl clock`, ff/fsm clock | top input |
| `sticky_rst_n` | input | `metahdl reset`, ff/fsm reset | top input |
| `pwr_rst_n` | input | `assign perst_n = pwr_rst_n & core_rst_n` | top input |
| `core_rst_n` | input | same assign | top input |
| `perst_n` | input | assign target | internal `logic` |
| `device_type` | input `[3:0]` | `assign device_type = 4'b0001` | internal `logic [3:0]` |
| `app_xfer_pending` | input | ff data input, fsm condition | top input |
| `app_init_rst` | input | ff output | internal `logic` |
| `app_req_entr_l1` | input | fsm output | internal `logic` |
| `radm_idle` | output | ff data input, fsm condition | internal `logic` |
| `training_rst_n` | output | observation only | top output |
| `en_aux_clk_g` | output | observation only | top output |
| `tdata_dti_up` | input `` [`pex16_CC_DTIM_DATA_WD-1:0] `` | macro-width sample | top input `logic [159:0]` |
| all other 929 DWC ports | header | default `.port(port)` | top input/output |

`radm_idle_seen` is an ff register fed by the DWC output and has no load, so it
becomes an additional inferred top output.

The `ff` block is a bare `ff;` that takes `core_clk`/`sticky_rst_n` from the
`metahdl clock`/`metahdl reset` controls; the `fsm l1_req;` block uses the same
controls. Comments and blank lines are kept to exercise CST fidelity.

## What `run_dwc_test.sh` asserts

1. **Interface snapshot.** `dwc_ib_summary` extracts `pex16_DWC_pcie_ctl` and
   prints counts plus 14 sampled ports. The text is compared byte-for-byte with
   [`expected/interface_summary.txt`](expected/interface_summary.txt). The full
   942-port list is intentionally not checked in.
2. **Compilation.** The real binary runs
   `slang-mhdlc -mb tests/dwc -ib "$DWC_SRC" -I "$DWC_SRC" -o <tmp> -L top_pcie.mhdl`.
   `-I` is required because the DWC headers include siblings by root-relative
   paths (`include/...`, `Axi/...`, bare `pex16_..._constants.svh`). No `-D`
   is needed: all macros come from the delivered `.svh` headers. `-L` keeps the
   `.mhdl` path out of the output.
3. **Generated code.** Exact lines check the expanded instance marker, sampled
   `.port(net)` connections, and inferred declarations/directions (top inputs,
   unused top outputs, internal nets driven by `assign`/`ff`/`fsm`, the 4-bit
   `device_type`, the 160-bit macro-sized bus). The number of expanded
   connections must equal the extracted port count. The `always_ff` sensitivity
   list, ff assignment, FSM case statement and FSM drives are checked too.
4. **Determinism.** The generated file must not contain `DWC_SRC`, the dwc test
   directory, the temporary output directory, or a `` `line `` directive.
5. **Parse.** `golden_elaborate --parse-only` loads the generated file through
   slang; zero parse/preprocessor errors are required. Unknown modules are not
   resolved at parse level.
6. **Full elaboration with resolution guard (best effort).** When
   `<root>/DWC_pcie_ctl.lst` exists, `dwc_slang_elaborate` parses the generated
   top plus the whole DWC library as one shared-preprocessor compilation unit
   and elaborates with `--ignore-unknown-modules`,
   `--allow-hierarchical-const` and `--allow-use-before-declare` equivalents
   (plus top-module selection and a default timescale). Because
   `IgnoreUnknownModules` silently drops unresolved instances, success alone
   does not prove the generated top used the real IP: the helper additionally
   requires the definition `pex16_DWC_pcie_ctl` to exist in the compilation and
   the elaborated `top_pcie` body to instantiate it. That checks parse,
   structure and instantiation, not the inferred port directions and widths
   (slang reports width mismatches as warnings, and a flipped input/output may
   still elaborate cleanly); those are pinned by the interface snapshot and the
   exact generated-line checks above. Two negative self-checks run against
   temp copies with the instance renamed and with an absent required definition,
   and must fail. A 300 s alarm keeps a slow machine from hanging; alarm (142)
   and OOM-kill (137) fall back to parse-only and the test still passes. Any
   other elaboration error fails the test.

The generated top currently produces 693 expected `mhdl::infer.unused-output`
warnings (one per unused DWC output). The runner requires exit 0 and no
`error:` lines, not empty stderr, matching the golden suite policy.

## Running

```bash
# ctest (skips when DWC_SRC is absent)
ctest --test-dir mhdlc/build -R '^dwc$' --output-on-failure

# manual run from slang-mhdlc/
bash mhdlc/tests/dwc/run_dwc_test.sh \
  mhdlc/build/slang-mhdlc \
  mhdlc/build/tests/dwc_ib_summary \
  mhdlc/build/tests/golden_elaborate \
  mhdlc/build/tests/dwc_slang_elaborate \
  mhdlc/tests/dwc

# force a different tree
DWC_SRC=/path/to/i_DWC_pcie_ctl_X16/src bash mhdlc/tests/dwc/run_dwc_test.sh ...
```

The binaries can also be supplied through `SLANG_MHDLC_BIN`,
`SLANG_MHDLC_DWC_IB_SUMMARY`, `SLANG_MHDLC_GOLDEN_ELAB` and
`SLANG_MHDLC_DWC_ELAB`.

## Files

| file | purpose |
|---|---|
| `top_pcie.mhdl` | test input (DWC instance, assign/ff/fsm, controls) |
| `expected/interface_summary.txt` | frozen extraction counts and samples |
| `run_dwc_test.sh` | process-level runner and assertions |
| `dwc_ib_summary.cpp` | prints the stable interface summary |
| `dwc_slang_elaborate.cpp` | best-effort full-library elaboration with a definition/instance resolution guard |

`mhdlc/tests/CMakeLists.txt` builds both helpers and registers the `dwc` ctest.
`golden_elaborate` gained the `--parse-only` switch used by the runner.

## Measured results (DWC 6.10a-lu03, this machine)

| stage | result |
|---|---|
| interface summary (parse + extract) | ~0.10 s |
| generation (`slang-mhdlc`) | ~0.23 s, 2891 lines / 101854 bytes, exit 0 |
| generated `top_pcie.sv` content | 942 ports, 942 expanded connections, 693 warnings |
| slang parse | 0 errors |
| full DWC elaboration | 0 errors, 4800 diagnostics, ~0.93 s, ~743 MiB peak RSS |
| whole runner / ctest `dwc` | ~1.8 s / ~1.5 s |

No hard thresholds are asserted; numbers are recorded for regression watching.

## DWC constructs found and M1 boundaries

- The top port list is ANSI and entirely scalar or packed vectors: 249 inputs,
  693 outputs, 0 inouts, no interface/modport ports, no struct/union/enum type
  names, no unpacked/MDA ports, no non-ANSI declarations. Nothing had to be
  dropped from the interface. Complex SV appears in the includes and module
  body instead: package imports in the header (`import pex16_cx_pl_pkg::dllp_struct;`
  and friends), package-scope structs/typedefs/enums, and internal
  `dllp_struct` wires. The M1 IB parser only builds `ModuleInterface` from the
  module header and ignores package scope and body declarations; it parses all
  of them without diagnostics.
- Port widths are macro expressions. A dimension whose range endpoint lies in a
  macro expansion has no single source substring, so `widthExpr` contains the
  expanded text (`160-1:0`, `16*8-1:0`) rather than the macro usage
  (`pex16_CC_DTIM_DATA_WD-1:0`). The expanded text still folds correctly, which
  is what gives the generated wrapper its real bus widths. Dimensions written
  entirely in file text keep their verbatim source substring.
- **Prerequisite fix:** the M1 IB parser previously created its `SyntaxTree`
  with an empty options bag, so `-I`/`-D` were ignored and the DWC root-relative
  include chain could not resolve (all ports came from a failed parse). IB
  parsing now receives `includePaths`/`defines` from `ModuleDB` and explicit SV
  inputs; existing single-file fixtures are unaffected.
- DWC is delivered for a shared-preprocessor (MFU) flow: package headers rely
  on macros defined by files earlier in `DWC_pcie_ctl.lst`, and `..._pkg.svh`
  files reference macros without including the defs header themselves. Loading
  each file as its own compilation unit fails with unknown macros; the full
  elaboration stage therefore parses the whole list as one syntax tree
  (`SyntaxTree::fromFiles`). The list stores build-machine absolute paths; the
  helper re-roots each entry at the last `src/` segment so the check is
  independent of where the IP tree is mounted.
- The DWC library declares a timescale, the generated top does not; the
  elaboration helper sets a default timescale to keep `MissingTimeScale` from
  failing an otherwise clean elaboration.
- Parameter table: `INST = 0` is the only parameter. It is reported by the
  summary but not overridden by the test.
