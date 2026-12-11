#!/usr/bin/env bash
# Golden regression runner for the M1 compiler.
#
# Usage: run_golden.sh [<slang-mhdlc> <golden_elaborate> [<golden-dir>]]
#
# The binary paths normally come from CMake's $<TARGET_FILE:...> generator
# expressions. For manual runs they can be omitted when SLANG_MHDLC_BIN and
# SLANG_MHDLC_GOLDEN_ELAB are set, and the golden directory defaults to the
# directory containing this script.
#
# Each manifest case runs the real binary (process-level), byte-compares every
# generated file with expected/<case>/, rejects missing/extra outputs and
# absolute temp/source paths, then parses and elaborates the generated files
# together with their real fixture dependencies through golden_elaborate.
set -euo pipefail

BIN="${1:-${SLANG_MHDLC_BIN:-}}"
ELAB="${2:-${SLANG_MHDLC_GOLDEN_ELAB:-}}"
GOLDEN_DIR="${3:-}"
if [[ -z "$GOLDEN_DIR" ]]; then
  GOLDEN_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fi
if [[ ! -d "$GOLDEN_DIR" ]]; then
  echo "run_golden.sh: golden directory not found: '$GOLDEN_DIR'" >&2
  exit 2
fi
GOLDEN_DIR="$(cd "$GOLDEN_DIR" && pwd)"

if [[ -z "$BIN" || ! -x "$BIN" ]]; then
  echo "run_golden.sh: slang-mhdlc executable not found: '${BIN}'" >&2
  exit 2
fi
if [[ -z "$ELAB" || ! -x "$ELAB" ]]; then
  echo "run_golden.sh: golden_elaborate executable not found: '${ELAB}'" >&2
  exit 2
fi
if [[ ! -f "$GOLDEN_DIR/cases.conf" ]]; then
  echo "run_golden.sh: missing manifest '$GOLDEN_DIR/cases.conf'" >&2
  exit 2
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/mhdlc-golden.XXXXXX")"
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

trim() {
  local text="$1"
  text="${text#"${text%%[![:space:]]*}"}"
  text="${text%"${text##*[![:space:]]}"}"
  printf '%s' "$text"
}

failures=0
total=0
failed_cases=""

# Reads whitespace-separated words into the global WORDS array. An empty value
# leaves the array empty. (bash 3.2 has no namerefs.)
split_words() {
  WORDS=()
  if [[ -n "$1" ]]; then
    read -r -a WORDS <<< "$1"
  fi
}

while IFS='|' read -r raw_name raw_inputs raw_options raw_outputs raw_deps || [[ -n "$raw_name" ]]; do
  name="$(trim "$raw_name")"
  [[ -z "$name" || "$name" == \#* ]] && continue

  inputs="$(trim "$raw_inputs")"
  options="$(trim "$raw_options")"
  outputs="$(trim "$raw_outputs")"
  deps="$(trim "$raw_deps")"

  total=$((total + 1))
  case_failed=0
  outdir="$TMP/$name"
  mkdir -p "$outdir"

  # @IP@ is a placeholder so a checkout path containing spaces stays one token.
  expanded_options="${options//@IP@/__GOLDEN_IP__}"
  option_array=()
  if [[ -n "$expanded_options" ]]; then
    read -r -a option_array <<< "$expanded_options"
    for index in "${!option_array[@]}"; do
      if [[ "${option_array[$index]}" == "__GOLDEN_IP__" ]]; then
        option_array[$index]="$GOLDEN_DIR/ip"
      fi
    done
  fi

  input_array=()
  split_words "$inputs"
  input_array=("${WORDS[@]}")
  if [[ ${#input_array[@]} -eq 0 ]]; then
    echo "golden: $name: no inputs declared" >&2
    case_failed=1
  fi

  if [[ "$case_failed" -eq 0 ]]; then
    if ! "$BIN" -mb "$GOLDEN_DIR/inputs" -o "$outdir" \
         "${option_array[@]}" "${input_array[@]}" >"$outdir/stdout.log" 2>"$outdir/stderr.log"; then
      echo "golden: $name: slang-mhdlc failed" >&2
      cat "$outdir/stderr.log" >&2
      case_failed=1
    fi
  fi

  output_array=()
  split_words "$outputs"
  output_array=("${WORDS[@]}")
  if [[ ${#output_array[@]} -eq 0 ]]; then
    echo "golden: $name: no expected outputs declared" >&2
    case_failed=1
  fi

  if [[ "$case_failed" -eq 0 ]]; then
    for rel in "${output_array[@]}"; do
      generated="$outdir/$rel"
      expected="$GOLDEN_DIR/expected/$name/$rel"
      if [[ ! -f "$generated" ]]; then
        echo "golden: $name: missing generated output '$rel'" >&2
        case_failed=1
        continue
      fi
      if [[ ! -f "$expected" ]]; then
        echo "golden: $name: missing checked-in golden '$expected'" >&2
        case_failed=1
        continue
      fi
      if ! cmp -s "$expected" "$generated"; then
        echo "golden: $name: '$rel' differs from expected/$name/$rel" >&2
        diff -u "$expected" "$generated" >&2 || true
        case_failed=1
      fi
    done
  fi

  if [[ "$case_failed" -eq 0 ]]; then
    # The generated tree must contain exactly the declared outputs. stderr.log,
    # stdout.log and elab.log are runner artifacts, not compiler output.
    actual_list="$TMP/$name.actual"
    expected_list="$TMP/$name.expected"
    : > "$actual_list"
    while IFS= read -r -d '' generated_file; do
      printf '%s\n' "${generated_file#"$outdir"/}" >> "$actual_list"
    done < <(find "$outdir" -type f \
               ! -name stderr.log ! -name stdout.log ! -name elab.log -print0)
    LC_ALL=C sort -o "$actual_list" "$actual_list"
    for rel in "${output_array[@]}"; do
      printf '%s\n' "$rel"
    done | LC_ALL=C sort > "$expected_list"
    if ! diff -u "$expected_list" "$actual_list" >&2; then
      echo "golden: $name: generated output set does not match the manifest" >&2
      case_failed=1
    fi
  fi

  if [[ "$case_failed" -eq 0 ]]; then
    # No case may depend on the checkout path or temp directory. -L is
    # required in every manifest entry so `line directives cannot leak it.
    leak=0
    while IFS= read -r -d '' generated_file; do
      if grep -qF "$outdir" "$generated_file"; then
        echo "golden: $name: '$generated_file' contains the output directory path" >&2
        leak=1
      fi
      if grep -qF "$GOLDEN_DIR" "$generated_file"; then
        echo "golden: $name: '$generated_file' contains the checkout path" >&2
        leak=1
      fi
      if grep -qF '`line' "$generated_file"; then
        echo "golden: $name: '$generated_file' contains a \`line directive; use -L" >&2
        leak=1
      fi
    done < <(find "$outdir" -type f \
               ! -name stderr.log ! -name stdout.log ! -name elab.log -print0)
    if [[ "$leak" -ne 0 ]]; then
      case_failed=1
    fi
  fi

  if [[ "$case_failed" -eq 0 ]]; then
    elab_files=()
    for rel in "${output_array[@]}"; do
      elab_files+=("$outdir/$rel")
    done
    for dep in $deps; do
      elab_files+=("$GOLDEN_DIR/ip/$dep")
    done
    if ! "$ELAB" "${elab_files[@]}" >"$outdir/elab.log" 2>&1; then
      echo "golden: $name: slang parse/elaboration failed" >&2
      cat "$outdir/elab.log" >&2
      case_failed=1
    fi
  fi

  if [[ "$case_failed" -ne 0 ]]; then
    failures=$((failures + 1))
    failed_cases="${failed_cases}${failed_cases:+ }$name"
  else
    echo "golden: $name: ok"
  fi
done < "$GOLDEN_DIR/cases.conf"

if [[ "$total" -eq 0 ]]; then
  echo "run_golden.sh: manifest has no cases" >&2
  exit 2
fi

if [[ "$failures" -ne 0 ]]; then
  echo "golden: $failures of $total case(s) failed: $failed_cases" >&2
  exit 1
fi

echo "golden: $total case(s) passed"
