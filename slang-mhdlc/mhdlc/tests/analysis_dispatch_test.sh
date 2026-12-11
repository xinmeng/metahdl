#!/usr/bin/env bash
set -euo pipefail
BIN="$1"; TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
cat > "$TMP/python3" <<'EOF'
#!/usr/bin/env bash
printf '%s\n' "$@" > "${FAKE_LOG}"
exit 7
EOF
chmod +x "$TMP/python3"
export PATH="$TMP:$PATH"
export FAKE_LOG="$TMP/log"
set +e
"$BIN" design-analysis-mode --interactive --plain >/dev/null 2>&1
rc=$?
set -e
test "$rc" -eq 7
grep -q '^-m$' "$TMP/log"
grep -q 'slang_mhdlc_py' "$TMP/log"
grep -q -- '--interactive' "$TMP/log"
