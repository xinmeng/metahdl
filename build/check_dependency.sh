#!/usr/bin/env bash
#
# check_dependency.sh -- 检查编译 slang-mhdlc 所需的系统依赖。
#
# 用法: build/check_dependency.sh [--require-analysis]
#    --require-analysis  把 design-analysis 模式的缺项从警告升级为失败
# 退出码: 0 = 必需依赖满足; 1 = 有缺失或版本不足。
#
# 检查项: CMake >= 3.28、C++20 编译器 (GCC >= 12 / Clang >= 17，实际编译并
# 运行一个含 std::span 与 std::hash<std::filesystem::path> 的探针)、Ninja 或
# make、Python 3 (>= 3.9)、pthread、vendored 源码目录；以及 design-analysis
# 模式（默认仅警告）：Python >= 3.12、slang_mhdlc_py / pyslang /
# pyslang_netlist 可导入、Python 开发头文件与 vendored nanobind。

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FAIL=0
WARNED=0
REQUIRE_ANALYSIS=0

while [ $# -gt 0 ]; do
  case "$1" in
    --require-analysis) REQUIRE_ANALYSIS=1 ;;
    -h|--help) sed -n '2,11p' "$0"; exit 0 ;;
    *) printf '未知参数: %s（-h 查看用法）\n' "$1" >&2; exit 2 ;;
  esac
  shift
done

ok()   { printf '  [ok]   %s\n' "$*"; }
info() { printf '         %s\n' "$*"; }
bad()  { printf '  [FAIL] %s\n' "$*"; FAIL=1; }
warn() { printf '  [warn] %s\n' "$*"; WARNED=1; }
section() { printf '\n-- %s\n' "$*"; }

# version_ge HAVE NEED: HAVE >= NEED 时返回 0（点分数字版本，如 3.28.3）。
version_ge() {
  awk -v have="$1" -v need="$2" 'BEGIN {
    n = split(have, a, "."); m = split(need, b, ".")
    for (i = 1; i <= 3; i++) {
      x = (i <= n) ? a[i] + 0 : 0
      y = (i <= m) ? b[i] + 0 : 0
      if (x > y) exit 0
      if (x < y) exit 1
    }
    exit 0
  }'
}

# compiler_version CXX: 输出版本号数字（GCC/Clang/Apple Clang）。
compiler_version() {
  local v
  v="$("$1" -dumpfullversion 2>/dev/null | head -n 1)"
  [ -n "$v" ] || v="$("$1" -dumpversion 2>/dev/null | head -n 1)"
  [ -n "$v" ] || v="$("$1" --version 2>/dev/null |
    sed -n 's/.*[Vv]ersion \([0-9][0-9.]*\).*/\1/p' | head -n 1)"
  printf '%s\n' "$v"
}

# ---------------------------------------------------------------- 系统信息
section "系统"
printf '  %s %s\n' "$(uname -s)" "$(uname -r)"
if [ -r /etc/os-release ]; then
  # shellcheck disable=SC1091
  . /etc/os-release
  info "${PRETTY_NAME:-unknown Linux}"
elif [ "$(uname -s)" = "Darwin" ]; then
  info "macOS $(sw_vers -productVersion 2>/dev/null)（本脚本面向 Linux，仅供参考）"
fi

# ------------------------------------------------------------------- CMake
section "CMake（需要 >= 3.28）"
if ! command -v cmake >/dev/null 2>&1 && [ -x /opt/cmake/bin/cmake ]; then
  export PATH="/opt/cmake/bin:$PATH"
  info "使用 /opt/cmake/bin/cmake（build.sh 的安装位置）"
fi
if ! command -v cmake >/dev/null 2>&1; then
  bad "未找到 cmake"
else
  CMAKE_VER="$(cmake --version 2>/dev/null | awk 'NR == 1 { print $3 }')"
  if version_ge "$CMAKE_VER" 3.28; then
    ok "cmake $CMAKE_VER"
  else
    bad "cmake $CMAKE_VER 版本过低（需要 >= 3.28）"
  fi
fi

# --------------------------------------------------------------- 构建生成器
section "构建生成器"
if command -v ninja >/dev/null 2>&1; then
  ok "ninja $(ninja --version 2>/dev/null)"
elif command -v make >/dev/null 2>&1; then
  warn "未找到 ninja；可用 GNU make（配置时改用 -G \"Unix Makefiles\"）"
else
  bad "未找到 ninja 或 make"
fi

# ------------------------------------------------------------ C++20 编译器
section "C++20 编译器（GCC >= 12 / Clang >= 17）"

PROBE_DIR="$(mktemp -d "${TMPDIR:-/tmp}/mhdlc-depcheck.XXXXXX")"
cleanup() { rm -rf "$PROBE_DIR"; }
trap cleanup EXIT

# 探针同时覆盖 std::span/concepts 与 std::hash<std::filesystem::path>：
# 后者自 libstdc++ 12 起才提供，是 vendored slang 的真实下限（GCC 11 会失败）。
cat > "$PROBE_DIR/probe.cpp" <<'EOF'
#include <concepts>
#include <cstddef>
#include <filesystem>
#include <span>

template <std::integral T>
constexpr std::size_t count(std::span<const T> values) { return values.size(); }

int main() {
  int data[2] = {0, 0};
  const std::size_t h =
      std::hash<std::filesystem::path>{}(std::filesystem::path{"depcheck"});
  (void)h;
  return static_cast<int>(count<int>(data)) - 2;
}
EOF

CXX_CANDIDATES=""
if [ -n "${CXX:-}" ]; then
  CXX_CANDIDATES="$CXX"
fi
CXX_CANDIDATES="$CXX_CANDIDATES c++ g++ g++-14 g++-13 g++-12 g++-11 \
clang++ clang++-19 clang++-18 clang++-17"

CXX_FOUND=""
for candidate in $CXX_CANDIDATES; do
  command -v "$candidate" >/dev/null 2>&1 || continue
  if "$candidate" -std=c++20 -pthread "$PROBE_DIR/probe.cpp" \
      -o "$PROBE_DIR/probe" >"$PROBE_DIR/log" 2>&1 &&
     "$PROBE_DIR/probe" >>"$PROBE_DIR/log" 2>&1; then
    CXX_FOUND="$candidate"
    break
  fi
  info "跳过 ${candidate}（C++20 探针编译或运行失败）"
done

if [ -z "$CXX_FOUND" ]; then
  bad "没有找到能编译 C++20 的 C++ 编译器"
else
  CXX_BANNER="$("$CXX_FOUND" --version 2>/dev/null | head -n 1)"
  CXX_VER="$(compiler_version "$CXX_FOUND")"
  CXX_MACROS="$(echo | "$CXX_FOUND" -dM -E -x c++ - 2>/dev/null)"
  case "$CXX_MACROS" in
    *"#define __clang__"*) CXX_FAMILY="clang"; CXX_MIN="17" ;;
    *"#define __GNUC__"*)  CXX_FAMILY="gcc";   CXX_MIN="12" ;;
    *)                    CXX_FAMILY="unknown"; CXX_MIN="0" ;;
  esac
  if [ "$CXX_FAMILY" = "unknown" ] || [ -z "$CXX_VER" ]; then
    ok "${CXX_FOUND}（${CXX_BANNER}；探针通过）"
  elif version_ge "$CXX_VER" "$CXX_MIN"; then
    ok "${CXX_FOUND} ${CXX_VER}（${CXX_BANNER}）"
  else
    bad "$CXX_FOUND $CXX_VER 低于 ${CXX_FAMILY} 最低版本 $CXX_MIN"
  fi
  # cmake 默认使用 c++；若命中的不是它，提示如何指定。
  if [ -z "${CXX:-}" ] && [ "$CXX_FOUND" != "c++" ]; then
    warn "CMake 默认使用 c++；请 export CXX=$CXX_FOUND 或传 -DCMAKE_CXX_COMPILER=$(command -v "$CXX_FOUND")"
  fi
  # pthread 由探针的 -pthread 链接验证。
  ok "pthread（-pthread 链接探针通过）"
fi

# ------------------------------------------------------------------ Python
section "Python 3（构建期需要 >= 3.9）"
PY_CMD=""
PY_BEST=""
for c in python3 python3.13 python3.12 python3.11 python3.10 python3.9; do
  command -v "$c" >/dev/null 2>&1 || continue
  ver="$("$c" -c 'import sys; print("%d.%d.%d" % sys.version_info[:3])' 2>/dev/null)" || continue
  [ -n "$ver" ] || continue
  if [ -z "$PY_BEST" ] || version_ge "$ver" "$PY_BEST"; then
    PY_BEST="$ver"
    PY_CMD="$c"
  fi
done
if [ -z "$PY_CMD" ]; then
  bad "未找到 python3（slang 的 CMake 要求 find_package(Python REQUIRED COMPONENTS Interpreter)）"
elif version_ge "$PY_BEST" 3.9; then
  ok "$PY_CMD $PY_BEST"
  if [ "$PY_CMD" != "python3" ]; then
    info "CMake FindPython 会自动选择最新版本；python3 本身是 $(
      python3 -c 'import sys; print(".".join(map(str, sys.version_info[:3])))' 2>/dev/null || echo '未知'
    )"
  fi
  if ! version_ge "$PY_BEST" 3.12; then
    info "design-analysis 模式随附的 slang_mhdlc_py 要求 Python >= 3.12（不影响编译器构建）"
  fi
else
  bad "python3 ${PY_BEST} 版本过低（syntax_gen.py 需要 Python >= 3.9）"
fi

# ------------------------------------------- design-analysis 模式（默认仅警告）
# design-analysis 模式把命令行交给 `python -m slang_mhdlc_py`，运行时需要
# Python >= 3.12（pyproject 的 requires-python）、可在该解释器中导入的
# slang_mhdlc_py 及其原生绑定 pyslang / pyslang_netlist；构建绑定还需要
# Python 开发头文件与 nanobind（已 vendored，可离线）。
# 编译器本身不依赖这些；缺项默认只警告，--require-analysis 时记失败。
section "design-analysis 模式（Python >= 3.12 + 绑定模块）"

an_missing() {
  if [ "$REQUIRE_ANALYSIS" -eq 1 ]; then bad "$*"; else warn "$*"; fi
}

AN_PY=""
AN_VER=""
AN_PKG_SRC="$ROOT/slang/src/slang-netlist/python"
for c in ${SLANG_MHDLC_PYTHON:-} python3.14 python3.13 python3.12 python3; do
  command -v "$c" >/dev/null 2>&1 || continue
  ver="$("$c" -c 'import sys; print("%d.%d.%d" % sys.version_info[:3])' 2>/dev/null)" || continue
  [ -n "$ver" ] || continue
  if ! version_ge "$ver" 3.12; then
    info "跳过 ${c} ${ver}（design-analysis 需要 >= 3.12）"
    continue
  fi
  if [ -z "$AN_PY" ] || version_ge "$ver" "$AN_VER"; then
    AN_PY="$c"
    AN_VER="$ver"
  fi
done

if [ -z "$AN_PY" ]; then
  an_missing "未找到 Python >= 3.12（可用 SLANG_MHDLC_PYTHON 指定解释器）"
else
  ok "$AN_PY $AN_VER"
  if "$AN_PY" -c 'import slang_mhdlc_py' >/dev/null 2>&1; then
    ok "slang_mhdlc_py 可导入（${AN_PY}）"
  elif PYTHONPATH="$AN_PKG_SRC${PYTHONPATH:+:$PYTHONPATH}" \
       "$AN_PY" -c 'import slang_mhdlc_py' >/dev/null 2>&1; then
    an_missing "slang_mhdlc_py 仅能从源码目录导入；运行前需 PYTHONPATH=$AN_PKG_SRC 或 pip install ./slang/src/slang-netlist"
  else
    an_missing "slang_mhdlc_py 不可导入（需 pip install ./slang/src/slang-netlist）"
  fi
  for mod in pyslang pyslang_netlist; do
    if "$AN_PY" -c "import $mod" >/dev/null 2>&1; then
      ok "$mod 可导入（${AN_PY}）"
    else
      an_missing "$mod 不可导入（需按 build/README.md 构建/安装 slang Python 绑定）"
    fi
  done
  AN_INC="$("$AN_PY" -c 'import sysconfig; print(sysconfig.get_paths()["include"])' 2>/dev/null)"
  if [ -n "$AN_INC" ] && [ -f "$AN_INC/Python.h" ]; then
    ok "Python 开发头文件（$AN_INC/Python.h）"
  else
    an_missing "缺少 Python 开发头文件（构建绑定需要 python3-dev / python3-devel）"
  fi
fi
if [ -d "$ROOT/slang/src/nanobind" ]; then
  ok "slang/src/nanobind（离线构建绑定用）"
else
  an_missing "缺少 slang/src/nanobind（离线构建 Python 绑定需要）"
fi

# ---------------------------------------------------------- vendored 源码
section "vendored 源码（slang/src/）"
for rel in slang/src/slang slang/src/fmt slang/src/boost_regex \
           slang/src/tomlplusplus; do
  if [ -d "$ROOT/$rel" ]; then
    ok "$rel"
  else
    bad "缺少 ${rel}（仓库不完整？）"
  fi
done
if [ -d "$ROOT/tests" ] && [ ! -d "$ROOT/slang/src/catch2" ]; then
  warn "存在 tests/ 但缺少 slang/src/catch2（测试目标无法构建）"
fi

# ------------------------------------------------------------- 可选工具
section "可选工具"
for tool in git ccache; do
  if command -v "$tool" >/dev/null 2>&1; then
    ok "$tool"
  else
    info "$tool 未安装（可选）"
  fi
done

# ------------------------------------------------------------------ 结论
printf '\n'
if [ "$FAIL" -ne 0 ]; then
  printf '结论: 存在缺失或版本不足的必需依赖。安装提示:\n'
  cat <<'HINTS'

  Ubuntu / Debian:
    sudo apt install build-essential ninja-build python3 git
    # Ubuntu 24.04 自带 GCC 13 / cmake >= 3.28，可直接用；
    # Ubuntu 22.04 自带 GCC 11（不够，缺 std::hash<std::filesystem::path>）:
    #   sudo apt install g++-12 && export CC=gcc-12 CXX=g++-12
    # Ubuntu 22.04 / Debian 12 需要另行获取 cmake:
    #   python3 -m pip install --user "cmake>=3.28"   (确保 ~/.local/bin 在 PATH)
    #   或按 https://apt.kitware.com 添加 Kitware APT 源

  RHEL 9 / CentOS Stream 9+:
    # 系统 gcc 11 不够，需要 GCC Toolset 12/13:
    sudo dnf install gcc-toolset-13-gcc gcc-toolset-13-gcc-c++ ninja-build git
    source /opt/rh/gcc-toolset-13/enable
    sudo dnf install python3 cmake
    # 若 cmake < 3.28: python3 -m pip install --user "cmake>=3.28"
    #                  或使用 cmake 官方二进制 tarball

  RHEL 8（系统 gcc 8.5 过旧）:
    sudo dnf install gcc-toolset-13-gcc gcc-toolset-13-gcc-c++ ninja-build git
    sudo dnf install python39
    source /opt/rh/gcc-toolset-13/enable
    python3 -m pip install --user "cmake>=3.28"

  CentOS Linux 8（EOL，官方源失效）:
    # vault 提供 gcc-toolset-11，但 GCC 11 不够（缺 std::hash<filesystem::path>）
    # build/build.sh 会自动处理：
    #   - CentOS 8 vault 镜像（aliyun/tuna/ustc/huawei）
    #   - 从 el8 vault（AlmaLinux/Rocky 8.9）安装 gcc-toolset-13
    #   - 安装 python39、下载 CMake 3.28 官方二进制
    build/build.sh --test

  design-analysis 模式（缺项仅在 --require-analysis 时致失败）:
    # 解释器 >= 3.12 + 开发头文件；CentOS 8 官方源无 3.12，需自建或用 conda
    sudo apt install python3.12 python3.12-dev        # Debian/Ubuntu
    sudo dnf install python3.12 python3.12-devel      # RHEL 9+
    # slang_mhdlc_py 与 pyslang / pyslang_netlist 绑定（联网拉取构建依赖）
    python3.12 -m pip install ./slang/src/slang-netlist
    # 离线构建绑定：CMake 配置 slang-netlist 加 -DENABLE_PY_BINDINGS=ON，
    # 并用 FETCHCONTENT_SOURCE_DIR_*（FMT/CATCH2/JSON/SLANG/NANOBIND）
    # 指向 slang/src 下的 vendored 源码

HINTS
  exit 1
fi

if [ "$WARNED" -ne 0 ]; then
  printf '结论: 必需依赖已满足（存在上述警告，请按提示处理）。\n'
else
  printf '结论: 必需依赖已满足。构建命令见 build/README.md。\n'
fi
exit 0
