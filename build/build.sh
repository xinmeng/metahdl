#!/usr/bin/env bash
#
# build.sh -- 一键安装依赖并构建 slang-mhdlc（Linux）。
#
# 用法:
#   build/build.sh [--test] [--jobs N] [--build-dir DIR] [--yes]
#
#    --test          构建后运行 ctest 回归（需要本地 tests/ 目录）
#    --jobs N        并行编译任务数（默认按 CPU 与内存估算，避免 OOM）
#    --build-dir DIR 构建目录（默认本文件所在目录 build/）
#    --yes           安装依赖时不再询问（默认即非交互执行）
#
# 支持 Ubuntu/Debian（apt）与 RHEL/CentOS 系（dnf/yum）。
# CentOS Linux 8 已 EOL，脚本自动改用国内 vault 镜像（阿里云/清华/中科大/华为）。
# 需要 root 权限安装系统包（有 sudo 则自动使用）；基础工具链已齐全时跳过
# 系统包安装，普通用户即可构建。
#
# 环境变量:
#   MHDLC_CENTOS_VAULT_MIRROR  CentOS 8 vault 镜像前缀覆盖（默认自动探测）
#   MHDLC_ALMA_VAULT           AlmaLinux 8.9 vault 前缀覆盖（CentOS 8 的 GCC Toolset 来源）
#   MHDLC_CMAKE_URL            CMake 二进制 tarball 地址覆盖
#   MHDLC_CMAKE_VERSION        CMake tarball 版本（默认 3.28.6）
#
# 产物: <build-dir>/slang-mhdlc

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$ROOT/build"
DO_TEST=0
PYTHON=""

# 并行度默认同时受 CPU 与内存约束：slang 的大 TU（如 Driver.cpp）单进程
# 峰值约 1.5-2 GB，按 2 GB/任务 估算，避免在 8 GB 容器里 -j nproc 触发 OOM。
default_jobs() {
  local cpus mem_gb cap
  cpus="$(nproc 2>/dev/null || echo 4)"
  mem_gb=0
  if [ -r /proc/meminfo ]; then
    mem_gb="$(awk '/MemTotal/ { printf "%d", $2 / 1048576 }' /proc/meminfo)"
  elif command -v sysctl >/dev/null 2>&1; then
    mem_gb="$(( $(sysctl -n hw.memsize 2>/dev/null || echo 0) / 1073741824 ))"
  fi
  if [ "${mem_gb:-0}" -lt 1 ]; then
    printf '%s\n' "$cpus"
    return
  fi
  cap=$((mem_gb / 2))
  [ "$cap" -ge 1 ] || cap=1
  if [ "$cpus" -le "$cap" ]; then
    printf '%s\n' "$cpus"
  else
    printf '%s\n' "$cap"
  fi
}

JOBS="$(default_jobs)"

while [ $# -gt 0 ]; do
  case "$1" in
    --test) DO_TEST=1 ;;
    --jobs|-j)
      shift
      [ $# -ge 1 ] || { echo "--jobs 需要参数" >&2; exit 2; }
      JOBS="$1"
      ;;
    --build-dir)
      shift
      [ $# -ge 1 ] || { echo "--build-dir 需要参数" >&2; exit 2; }
      BUILD_DIR="$1"
      ;;
    --yes|-y) ;;
    -h|--help)
      sed -n '2,23p' "$0"
      exit 0
      ;;
    *)
      echo "未知参数: $1（-h 查看用法）" >&2
      exit 2
      ;;
  esac
  shift
done

log()  { printf '[build.sh] %s\n' "$*"; }
warn() { printf '[build.sh] 警告: %s\n' "$*" >&2; }
die()  { printf '[build.sh] 错误: %s\n' "$*" >&2; exit 1; }

# version_ge HAVE NEED: HAVE >= NEED 时返回 0。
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

have() { command -v "$1" >/dev/null 2>&1; }

fetch_ok() {
  if have curl; then
    curl -fs -m 10 -o /dev/null "$1"
  elif have wget; then
    wget -q -T 10 -O /dev/null "$1"
  else
    return 1
  fi
}

download() { # download URL FILE
  if have curl; then
    curl -fL --retry 2 -o "$2" "$1"
  else
    wget -O "$2" "$1"
  fi
}

# ---------------------------------------------------------------- 发行版识别
PM=""
SUDO=""
DNF=""
DNF_REPO_FLAGS=""

if [ "$(id -u)" -ne 0 ]; then
  if have sudo; then
    SUDO="sudo"
  else
    die "安装系统包需要 root 权限，但未找到 sudo；请以 root 运行"
  fi
fi

if [ -r /etc/os-release ]; then
  # shellcheck disable=SC1091
  . /etc/os-release
fi

case "${ID:-} ${ID_LIKE:-}" in
  *ubuntu*|*debian*) PM=apt ;;
  *rhel*|*centos*|*fedora*|*rocky*|*almalinux*) PM=dnf ;;
esac
if [ -z "$PM" ]; then
  if have apt-get; then PM=apt; elif have dnf || have yum; then PM=dnf; fi
fi
[ -n "$PM" ] || die "无法识别的发行版（既没有 apt 也没有 dnf/yum）"

if [ "$PM" = "dnf" ]; then
  if have dnf; then DNF=dnf; else DNF=yum; fi
fi

need_cmd() {
  have curl || have wget || {
    # 先安装下载工具，后续 vault 探测与 cmake 下载都依赖它。
    case "$PM" in
      apt) $SUDO apt-get update -y >/dev/null 2>&1 &&
           $SUDO apt-get install -y curl ca-certificates >/dev/null 2>&1 ;;
      dnf) have curl || $SUDO $DNF -y install curl ca-certificates >/dev/null 2>&1 ;;
    esac
  }
  have curl || have wget || die "需要 curl 或 wget 来探测镜像/下载 CMake"
}

# ------------------------------------------------------- CentOS 8 EOL 源处理
setup_centos8_vault() {
  [ "$PM" = "dnf" ] || return 0
  [ "${VERSION_ID:-}" = "8" ] || return 0
  echo "${ID:-} ${NAME:-}" | grep -qi centos || return 0
  [ -f /etc/yum.repos.d/CentOS-Linux-BaseOS.repo ] || return 0

  local arch mirrors m chosen=""
  arch="$(uname -m)"
  mirrors="${MHDLC_CENTOS_VAULT_MIRROR:-}"
  if [ -z "$mirrors" ]; then
    mirrors="https://mirrors.aliyun.com/centos-vault/8.5.2111"
    mirrors="$mirrors https://mirrors.tuna.tsinghua.edu.cn/centos-vault/8.5.2111"
    mirrors="$mirrors https://mirrors.ustc.edu.cn/centos-vault/8.5.2111"
    mirrors="$mirrors https://mirrors.huaweicloud.com/centos-vault/8.5.2111"
  fi
  for m in $mirrors; do
    if fetch_ok "$m/BaseOS/$arch/os/repodata/repomd.xml"; then
      chosen="$m"
      break
    fi
  done
  [ -n "$chosen" ] || die "CentOS 8 官方源已 EOL，且找不到可用的 vault 镜像
（可用 MHDLC_CENTOS_VAULT_MIRROR 指定，例如 https://mirrors.aliyun.com/centos-vault/8.5.2111）"

  log "CentOS 8 EOL：使用 vault 镜像 $chosen"
  $SUDO tee /etc/yum.repos.d/mhdlc-vault.repo >/dev/null <<EOF
[mhdlc-baseos]
name=CentOS Linux 8 vault BaseOS
baseurl=$chosen/BaseOS/\$basearch/os/
gpgcheck=0
enabled=0

[mhdlc-appstream]
name=CentOS Linux 8 vault AppStream
baseurl=$chosen/AppStream/\$basearch/os/
gpgcheck=0
enabled=0

[mhdlc-powertools]
name=CentOS Linux 8 vault PowerTools
baseurl=$chosen/PowerTools/\$basearch/os/
gpgcheck=0
enabled=0
EOF
  DNF_REPO_FLAGS="--disablerepo=* --enablerepo=mhdlc-baseos,mhdlc-appstream,mhdlc-powertools"
}

# -------------------------------------------------------------- 安装系统包
base_packages_ok() {
  have make && have gcc && have g++ && have ninja && have git &&
    have tar && have xz && { have curl || have wget; }
}

install_base_packages() {
  if base_packages_ok; then
    log "基础工具链已齐全，跳过系统包安装（无需 root）"
    return 0
  fi
  case "$PM" in
    apt)
      log "apt: 安装基础工具链"
      $SUDO apt-get update -y || warn "apt-get update 失败，继续尝试"
      $SUDO apt-get install -y build-essential ninja-build python3 git \
        curl ca-certificates tar xz-utils ||
        die "apt 安装基础工具链失败"
      ;;
    dnf)
      log "$DNF: 安装基础工具链"
      $SUDO $DNF $DNF_REPO_FLAGS -y install make gcc gcc-c++ ninja-build git \
        curl ca-certificates tar xz ||
        die "$DNF 安装基础工具链失败"
      ;;
  esac
}

# ------------------------------------------------------------------ Python
# slang 的语法生成脚本（syntax_gen.py）使用 str.removesuffix，需要 >= 3.9。
ensure_python() {
  local c ver
  for c in python3 python3.13 python3.12 python3.11 python3.10 python3.9; do
    have "$c" || continue
    ver="$("$c" -c 'import sys; print("%d.%d.%d" % sys.version_info[:3])' 2>/dev/null)"
    if [ -n "$ver" ] && version_ge "$ver" 3.9; then
      PYTHON="$(command -v "$c")"
      log "python $ver（$PYTHON）"
      return 0
    fi
  done
  case "$PM" in
    apt)
      $SUDO apt-get install -y python3 >/dev/null 2>&1 || true
      ;;
    dnf)
      # CentOS 8 的 python3 是 3.6，需要 python39。
      $SUDO $DNF $DNF_REPO_FLAGS -y install python39 >/dev/null 2>&1 ||
        $SUDO $DNF $DNF_REPO_FLAGS -y install python3 >/dev/null 2>&1 || true
      ;;
  esac
  for c in python3.12 python3.11 python3.10 python3.9 python3; do
    have "$c" || continue
    ver="$("$c" -c 'import sys; print("%d.%d.%d" % sys.version_info[:3])' 2>/dev/null)"
    if [ -n "$ver" ] && version_ge "$ver" 3.9; then
      PYTHON="$(command -v "$c")"
      log "python $ver（$PYTHON）"
      return 0
    fi
  done
  die "需要 Python >= 3.9（slang 的 syntax_gen.py 依赖）；可安装 python39 / python3.9"
}

# ------------------------------------------------------------ C++20 编译器
# GCC 需 >= 12：vendored slang 使用 std::hash<std::filesystem::path>，
# libstdc++ 自 GCC 12 才提供该特化；GCC 10/11 实测编译失败。
# CentOS 8 vault 里只有 gcc-toolset-10/11（都不够），改从二进制兼容的
# el8 vault（AlmaLinux/Rocky 8.9）安装 gcc-toolset-13。
install_alma_toolset() {
  local arch="$1" base found=""
  local mirrors="${MHDLC_ALMA_VAULT:-}"
  if [ -z "$mirrors" ]; then
    mirrors="https://vault.almalinux.org/8.9"
    mirrors="$mirrors https://dl.rockylinux.org/vault/rocky/8.9"
  fi
  for base in $mirrors; do
    if fetch_ok "$base/AppStream/$arch/os/repodata/repomd.xml" &&
       fetch_ok "$base/BaseOS/$arch/os/repodata/repomd.xml"; then
      found="$base"
      break
    fi
  done
  [ -n "$found" ] || return 1

  log "从 el8 vault（AlmaLinux/Rocky 8.9）安装 gcc-toolset-13: $found"
  $SUDO $DNF --disablerepo='*' \
    --repofrompath=alma-baseos,"$found/BaseOS/$arch/os/" \
    --repofrompath=alma-appstream,"$found/AppStream/$arch/os/" \
    --enablerepo=alma-baseos,alma-appstream --nogpgcheck \
    --setopt=install_weak_deps=False \
    -y install gcc-toolset-13-gcc gcc-toolset-13-gcc-c++ || return 1
  # toolset 的 enable 脚本在 nounset 下会引用未定义变量，临时关闭 set -u。
  set +u
  # shellcheck disable=SC1091
  source /opt/rh/gcc-toolset-13/enable
  set -u
  return 0
}

gcc_major() { gcc -dumpversion 2>/dev/null | cut -d. -f1; }

ensure_compiler() {
  case "$PM" in
    apt)
      if have g++ && [ "$(g++ -dumpversion 2>/dev/null | cut -d. -f1)" -ge 12 ] 2>/dev/null; then
        return 0
      fi
      log "apt: 尝试安装 g++-12"
      if $SUDO apt-get install -y g++-12 >/dev/null 2>&1; then
        export CC=gcc-12 CXX=g++-12
        log "使用 g++-12"
      else
        die "系统 GCC < 12，且无法安装 g++-12；请升级编译器（Ubuntu 22.04+ 并装 g++-12）"
      fi
      ;;
    dnf)
      if have g++ && [ "$(g++ -dumpversion 2>/dev/null | cut -d. -f1)" -ge 12 ] 2>/dev/null; then
        return 0
      fi
      local v
      for v in 13 12; do
        # 已安装的 toolset 直接启用（dnf list available 不会列出已装版本）。
        if [ -x "/opt/rh/gcc-toolset-${v}/enable" ]; then
          set +u
          # shellcheck disable=SC1090
          source "/opt/rh/gcc-toolset-${v}/enable"
          set -u
          log "已启用已安装的 gcc-toolset-${v}（$(g++ --version | head -n 1)）"
          return 0
        fi
        if $DNF $DNF_REPO_FLAGS -q list available "gcc-toolset-${v}-gcc-c++" 2>/dev/null |
            grep -q "gcc-toolset-${v}-gcc-c++"; then
          log "dnf: 安装 gcc-toolset-${v}"
          $SUDO $DNF $DNF_REPO_FLAGS -y install "gcc-toolset-${v}-gcc" \
            "gcc-toolset-${v}-gcc-c++" || die "安装 gcc-toolset-${v} 失败"
          # toolset 的 enable 脚本在 nounset 下会引用未定义变量，临时关闭 set -u。
          set +u
          # shellcheck disable=SC1090
          source "/opt/rh/gcc-toolset-${v}/enable"
          set -u
          log "已启用 gcc-toolset-${v}（$(g++ --version | head -n 1)）"
          return 0
        fi
      done
      if install_alma_toolset "$(uname -m)"; then
        log "已启用 gcc-toolset-13（$(g++ --version | head -n 1)）"
        return 0
      fi
      die "系统 GCC < 12，且无法安装 gcc-toolset-12/13；
请升级到 RHEL/CentOS Stream 9+，或手动提供 GCC >= 12 / Clang >= 17"
      ;;
  esac
}

# ------------------------------------------------------------------- CMake
ensure_cmake() {
  if [ -x /opt/cmake/bin/cmake ]; then
    local staged_ver
    staged_ver="$(/opt/cmake/bin/cmake --version 2>/dev/null | awk 'NR == 1 { print $3 }')"
    if version_ge "$staged_ver" 3.28; then
      export PATH="/opt/cmake/bin:$PATH"
      log "cmake $staged_ver（/opt/cmake）"
      return 0
    fi
  fi
  if have cmake; then
    local cur
    cur="$(cmake --version 2>/dev/null | awk 'NR == 1 { print $3 }')"
    if version_ge "$cur" 3.28; then
      log "cmake $cur"
      return 0
    fi
    warn "cmake $cur 低于 3.28，改用官方二进制"
  fi

  local ver="${MHDLC_CMAKE_VERSION:-3.28.6}"
  local arch url tmp
  case "$(uname -m)" in
    x86_64|amd64) arch=x86_64 ;;
    aarch64|arm64) arch=aarch64 ;;
    *) die "没有适配 $(uname -m) 的 CMake 二进制，请手动安装 CMake >= 3.28" ;;
  esac
  url="${MHDLC_CMAKE_URL:-https://github.com/Kitware/CMake/releases/download/v$ver/cmake-$ver-linux-$arch.tar.gz}"

  log "下载 CMake $ver（$arch）"
  tmp="$(mktemp)"
  if ! download "$url" "$tmp"; then
    rm -f "$tmp"
    die "下载 CMake 失败：$url
可设置 MHDLC_CMAKE_URL 指向内网镜像，或手动安装 CMake >= 3.28"
  fi
  if $SUDO mkdir -p /opt &&
     $SUDO tar -C /opt -xzf "$tmp" &&
     $SUDO ln -sfn "/opt/cmake-$ver-linux-$arch" /opt/cmake; then
    rm -f "$tmp"
  else
    rm -f "$tmp"
    die "解压/安装 CMake 失败"
  fi
  export PATH="/opt/cmake/bin:$PATH"
  log "cmake $(cmake --version | awk 'NR == 1 { print $3 }')（/opt/cmake）"
}

# ------------------------------------------------------------------ 构建
build() {
  local cmake_bin
  cmake_bin="$(command -v cmake)" || die "找不到 cmake"
  [ -n "${CXX:-}" ] || CXX="$(command -v c++)"

  local -a extra=()
  [ -n "${CXX:-}" ] && extra+=("-DCMAKE_CXX_COMPILER=$CXX")
  [ -n "$PYTHON" ] && extra+=("-DPython_EXECUTABLE=$PYTHON")

  log "配置: CXX=$CXX  PYTHON=${PYTHON:-auto}  BUILD_DIR=$BUILD_DIR"
  "$cmake_bin" -S "$ROOT/mhdlc" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    ${extra[@]+"${extra[@]}"} \
    -DSLANG_INCLUDE_TOOLS=OFF -DSLANG_INCLUDE_TESTS=OFF \
    -DSLANG_INCLUDE_PYLIB=OFF -DSLANG_INCLUDE_INSTALL=OFF \
    -DSLANG_USE_MIMALLOC=OFF \
    -DFETCHCONTENT_SOURCE_DIR_FMT="$ROOT/slang/src/fmt" \
    -DFETCHCONTENT_SOURCE_DIR_BOOST_REGEX="$ROOT/slang/src/boost_regex" \
    -DFETCHCONTENT_SOURCE_DIR_TOMLPLUSPLUS="$ROOT/slang/src/tomlplusplus" ||
    die "CMake 配置失败"

  log "编译（-j $JOBS）"
  "$cmake_bin" --build "$BUILD_DIR" -j "$JOBS" || die "编译失败"

  [ -x "$BUILD_DIR/slang-mhdlc" ] || die "未生成 $BUILD_DIR/slang-mhdlc"
  log "构建完成: $BUILD_DIR/slang-mhdlc"
}

run_tests() {
  [ "$DO_TEST" -eq 1 ] || return 0
  if [ ! -d "$ROOT/tests" ]; then
    warn "未找到 $ROOT/tests，跳过回归测试（tests/ 为本地目录，不入库）"
    return 0
  fi
  log "运行 ctest 回归"
  ctest --test-dir "$BUILD_DIR" --output-on-failure || die "回归测试失败"
  log "回归测试通过"
}

# ------------------------------------------------------------------ 主流程
need_cmd
setup_centos8_vault
install_base_packages
ensure_python
ensure_compiler
ensure_cmake
build
run_tests

log "全部完成"
