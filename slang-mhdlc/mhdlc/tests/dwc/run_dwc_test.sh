#!/usr/bin/env bash
# Complex-SystemVerilog integration test for the M1 compiler (Task 36).
#
# Usage: run_dwc_test.sh
#          [<slang-mhdlc> <dwc_ib_summary> <golden_elaborate> <dwc_slang_elaborate> [<dwc-dir>]]
#
# The binaries normally come from CMake's $<TARGET_FILE:...> generator
# expressions. For manual runs they can be omitted when SLANG_MHDLC_BIN,
# SLANG_MHDLC_DWC_IB_SUMMARY, SLANG_MHDLC_GOLDEN_ELAB and
# SLANG_MHDLC_DWC_ELAB are set; the dwc directory defaults to the directory
# containing this script.
#
# DWC_SRC selects the DWC PCIe controller source root. When it is not set the
# documented local default is tried; when neither exists the test prints SKIP
# and exits 0 so CI without the external IP stays green. An explicitly set but
# invalid DWC_SRC is a configuration error, not a skip.
#
# The test runs the real binary on top_pcie.mhdl (process level), compares the
# extracted pex16_DWC_pcie_ctl interface summary with expected/, checks the
# expanded instance connections and inferred port declarations, rejects
# absolute build/source paths in the generated file, and parses the output
# through slang with zero parse errors. A full-library elaboration through
# DWC_pcie_ctl.lst is attempted with a 5 minute guard; when it does not finish
# (alarm / memory) the test records parse-only instead of failing. Successful
# elaboration additionally requires pex16_DWC_pcie_ctl to be resolved and
# instantiated, pinned by negative self-checks.
set -euo pipefail

BIN="${1:-${SLANG_MHDLC_BIN:-}}"
SUMMARY="${2:-${SLANG_MHDLC_DWC_IB_SUMMARY:-}}"
ELAB="${3:-${SLANG_MHDLC_GOLDEN_ELAB:-}}"
DWC_ELAB="${4:-${SLANG_MHDLC_DWC_ELAB:-}}"
DWC_DIR="${5:-}"
if [[ -z "$DWC_DIR" ]]; then
  DWC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fi
DWC_DIR="$(cd "$DWC_DIR" && pwd)"

fail() {
  echo "dwc: $*" >&2
  exit 1
}

[[ -n "$BIN" && -x "$BIN" ]] ||
  fail "slang-mhdlc executable not found: '${BIN}'"
[[ -n "$SUMMARY" && -x "$SUMMARY" ]] ||
  fail "dwc_ib_summary executable not found: '${SUMMARY}'"
[[ -n "$ELAB" && -x "$ELAB" ]] ||
  fail "golden_elaborate executable not found: '${ELAB}'"
[[ -n "$DWC_ELAB" && -x "$DWC_ELAB" ]] ||
  fail "dwc_slang_elaborate executable not found: '${DWC_ELAB}'"
[[ -f "$DWC_DIR/top_pcie.mhdl" ]] ||
  fail "missing input '$DWC_DIR/top_pcie.mhdl'"
[[ -f "$DWC_DIR/expected/interface_summary.txt" ]] ||
  fail "missing snapshot '$DWC_DIR/expected/interface_summary.txt'"

DEFAULT_DWC_SRC="/Users/zh0019/works/h/naqu/src/naqu/design/pcie/x16/i_DWC_pcie_ctl_X16/src"
if [[ -n "${DWC_SRC:-}" ]]; then
  [[ -f "$DWC_SRC/pex16_DWC_pcie_ctl.sv" ]] ||
    fail "DWC_SRC='$DWC_SRC' does not contain pex16_DWC_pcie_ctl.sv"
elif [[ -f "$DEFAULT_DWC_SRC/pex16_DWC_pcie_ctl.sv" ]]; then
  DWC_SRC="$DEFAULT_DWC_SRC"
else
  echo "SKIP: DWC source root not found (set DWC_SRC to i_DWC_pcie_ctl_X16/src)"
  exit 0
fi
DWC_TOP="$DWC_SRC/pex16_DWC_pcie_ctl.sv"

TMP="$(mktemp -d "${TMPDIR:-/tmp}/mhdlc-dwc.XXXXXX")"
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

GENERATED="$TMP/out/top_pcie.sv"

# --- interface extraction snapshot -----------------------------------------
# Sampled ports cover the explicit connections and a macro-sized bus; the full
# 900+ port list is deliberately not checked in.
"$SUMMARY" -I "$DWC_SRC" "$DWC_TOP" pex16_DWC_pcie_ctl \
  core_clk sticky_rst_n pwr_rst_n core_rst_n perst_n device_type \
  app_xfer_pending app_init_rst app_req_entr_l1 radm_idle training_rst_n \
  en_aux_clk_g tdata_dti_up mac_phy_messagebus \
  > "$TMP/interface_summary.txt"
if ! diff -u "$DWC_DIR/expected/interface_summary.txt" "$TMP/interface_summary.txt"; then
  fail "pex16_DWC_pcie_ctl interface summary differs from expected/"
fi

# --- compile ---------------------------------------------------------------
# -L keeps the .mhdl source path out of the generated file; -I lets the IB
# parser resolve the DWC root-relative `include chain.
if ! "$BIN" -mb "$DWC_DIR" -ib "$DWC_SRC" -I "$DWC_SRC" -o "$TMP/out" -L \
     top_pcie.mhdl >"$TMP/stdout.log" 2>"$TMP/stderr.log"; then
  cat "$TMP/stderr.log" >&2
  fail "slang-mhdlc failed"
fi
[[ -f "$GENERATED" ]] || fail "missing generated output '$GENERATED'"

# Warnings are expected (unused DWC outputs); errors are not.
if grep -q 'error:' "$TMP/stderr.log"; then
  cat "$TMP/stderr.log" >&2
  fail "slang-mhdlc reported errors"
fi

# Nothing may depend on the DWC root or the checkout location.
if grep -qF "$DWC_SRC" "$GENERATED" ||
   grep -qF "$DWC_DIR" "$GENERATED" ||
   grep -qF "$TMP" "$GENERATED" ||
   grep -qF '`line' "$GENERATED"; then
  grep -nF -e "$DWC_SRC" -e "$DWC_DIR" -e "$TMP" -e '`line' "$GENERATED" >&2 || true
  fail "generated file contains a location-dependent path or a \`line directive"
fi

check_line() {
  if ! grep -qxF "$1" "$GENERATED"; then
    echo "dwc: missing generated line: $1" >&2
    return 1
  fi
}

# --- expanded DWC instance and inferred declarations ------------------------
check_line "   pex16_DWC_pcie_ctl u_dwc ("
check_line "      .core_clk(core_clk),"
check_line "      .tdata_dti_up(tdata_dti_up),"
check_line "      .device_type(device_type),"
check_line "      .training_rst_n(training_rst_n),"
check_line "      .app_init_rst(app_init_rst),"

# Directions follow the DWC header: inputs stay inputs, unused outputs stay
# outputs, and nets driven by assign/ff/fsm on one side and the instance on the
# other become internal declarations.
check_line "   input logic core_clk;"
check_line "   input logic sticky_rst_n;"
check_line "   input logic pwr_rst_n;"
check_line "   input logic core_rst_n;"
check_line "   input logic app_xfer_pending;"
check_line "   input logic [159:0] tdata_dti_up;"
check_line "   output logic training_rst_n;"
check_line "   output logic en_aux_clk_g;"
check_line "   output logic radm_idle_seen;"
check_line "   logic app_init_rst;"
check_line "   logic app_req_entr_l1;"
check_line "   logic radm_idle;"
check_line "   logic [3:0] device_type;"
check_line "   logic perst_n;"

# The mhdl logic itself is expanded: ff uses the metahdl controls, fsm drives
# app_req_entr_l1 from app_xfer_pending/radm_idle.
grep -qF 'always_ff @(posedge core_clk or negedge sticky_rst_n)' "$GENERATED" ||
  fail "missing always_ff from the ff block"
grep -qF 'app_init_rst <= app_xfer_pending;' "$GENERATED" ||
  fail "missing ff assignment to the DWC input"
grep -qF "unique case (1'b1)" "$GENERATED" ||
  fail "missing FSM case statement"
grep -qF 'if ( radm_idle ) begin' "$GENERATED" ||
  fail "missing FSM read of the DWC output"
grep -qF "app_req_entr_l1 = 1'b0;" "$GENERATED" ||
  fail "missing FSM default drive of the DWC input"

# Every DWC port is connected by the default same-name rule, so the expanded
# .port(net) count equals the extracted interface port count.
EXPECTED_PORTS="$(awk '$1 == "ports" {print $2}' \
  "$DWC_DIR/expected/interface_summary.txt")"
[[ -n "$EXPECTED_PORTS" && "$EXPECTED_PORTS" -gt 0 ]] ||
  fail "interface summary has no positive port count"
CONNECTIONS="$(grep -cE '^[[:space:]]+\.[A-Za-z_][A-Za-z0-9_]*\(' "$GENERATED" || true)"
[[ "$CONNECTIONS" == "$EXPECTED_PORTS" ]] ||
  fail "generated $CONNECTIONS DWC connections, expected $EXPECTED_PORTS"

# --- slang parse check -----------------------------------------------------
if ! "$ELAB" --parse-only "$GENERATED" >"$TMP/parse.log" 2>&1; then
  cat "$TMP/parse.log" >&2
  fail "slang parse of generated top_pcie.sv failed"
fi

# --- optional full-library elaboration -------------------------------------
# DWC ships a 673-file list for a shared-preprocessor (MFU) flow. Elaborating
# the generated top against it checks that the generated file parses as a whole
# design, that pex16_DWC_pcie_ctl is resolved from the DWC library, and that the
# selected top instantiates it. It does not validate the inferred directions and
# widths: slang reports width mismatches as warnings and a flipped input/output
# may still elaborate cleanly. Those are pinned by the interface snapshot and
# the exact generated-line checks above. A 5 minute guard keeps a slow /
# memory-tight machine from failing the test: timeout and OOM kills fall back to
# the parse-only result above.
DWC_FILELIST="$DWC_SRC/DWC_pcie_ctl.lst"
REQUIRED_DEF="pex16_DWC_pcie_ctl"
ELAB_MODE="parse-only"

elaborate() { # <generated.sv> <required-definition>
  if command -v perl >/dev/null 2>&1; then
    perl -e 'alarm 300; exec @ARGV' "$DWC_ELAB" "$1" "$DWC_FILELIST" \
      "$DWC_SRC" top_pcie "$2"
  else
    "$DWC_ELAB" "$1" "$DWC_FILELIST" "$DWC_SRC" top_pcie "$2"
  fi
}

# assert_guard_fails <label> <generated.sv> <required-definition> <expected text>
# Pins the resolution guard: an unresolved instance or an absent definition must
# make the helper exit nonzero with the corresponding diagnostic.
assert_guard_fails() {
  local status
  set +e
  elaborate "$2" "$3" >"$TMP/guard.log" 2>&1
  status=$?
  set -e
  case "$status" in
    0)
      cat "$TMP/guard.log" >&2
      fail "elaboration guard self-check '$1' was accepted"
      ;;
    137 | 142)
      echo "dwc: guard self-check '$1' did not finish (status $status); skipped" >&2
      return 0
      ;;
  esac
  if ! grep -qF "$4" "$TMP/guard.log"; then
    cat "$TMP/guard.log" >&2
    fail "guard self-check '$1' failed without the expected diagnostic"
  fi
}

if [[ -f "$DWC_FILELIST" ]]; then
  set +e
  elaborate "$GENERATED" "$REQUIRED_DEF" >"$TMP/elaborate.log" 2>&1
  elab_status=$?
  set -e
  case "$elab_status" in
    0)
      ELAB_MODE="full elaboration, definition resolved"
      # IgnoreUnknownModules would drop an unresolved DWC instance without an
      # error, so exercise both guard branches against deliberately broken
      # inputs before trusting the positive result.
      sed 's/pex16_DWC_pcie_ctl u_dwc/pex16_DWC_pcie_missing u_dwc/' \
        "$GENERATED" >"$TMP/top_renamed.sv"
      grep -qF "pex16_DWC_pcie_missing u_dwc (" "$TMP/top_renamed.sv" ||
        fail "could not rename the DWC instance for the guard self-check"
      assert_guard_fails "an unresolved DWC instance" "$TMP/top_renamed.sv" \
        "$REQUIRED_DEF" \
        "top 'top_pcie' does not contain an instance of '$REQUIRED_DEF'"
      assert_guard_fails "an absent required definition" "$GENERATED" \
        "pex16_DWC_pcie_absent" \
        "required definition 'pex16_DWC_pcie_absent' not found in the compilation"
      rm -f "$TMP/top_renamed.sv"
      ;;
    137 | 142)
      echo "dwc: full DWC elaboration did not finish (status $elab_status); parse-only" >&2
      ;;
    *)
      cat "$TMP/elaborate.log" >&2
      fail "full DWC elaboration failed (status $elab_status)"
      ;;
  esac
else
  echo "dwc: no DWC_pcie_ctl.lst in DWC_SRC; parse-only" >&2
fi

echo "dwc: ok ($EXPECTED_PORTS DWC ports, ${CONNECTIONS} expanded connections, $ELAB_MODE)"
