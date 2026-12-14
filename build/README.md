# slang-mhdlc 构建依赖（Linux）

本文说明在 Linux（Ubuntu/Debian、RHEL/CentOS 系）上从源码构建
`slang-mhdlc` 所需的系统依赖与安装方式。本文件位于正式构建目录 `build/`
（worktree 根目录下）；`build/` 不入库，`tests/` 是独立的本地 git 仓库。

## 依赖总览

| 组件 | 最低版本 | 用途 | 说明 |
|---|---|---|---|
| CMake | 3.28 | 配置/生成 | `mhdlc/CMakeLists.txt` 与 vendored slang 的要求 |
| C++ 编译器 | GCC 12 或 Clang 17 | 编译（C++20） | vendored slang 使用 `std::hash<std::filesystem::path>`，libstdc++ 自 GCC 12 才提供（GCC 10/11 实测失败）；另有 `std::span`、concepts 等 C++20 特性 |
| Ninja | 任意 | 构建生成器 | 也可用 GNU make，配置时改 `-G "Unix Makefiles"` |
| Python 3 | ≥ 3.9 | 配置/生成期 | slang 的 `scripts/syntax_gen.py` 使用 3.9+ 语法（`str.removesuffix`）；只编编译器不需要开发头文件 |
| Python（design-analysis） | ≥ 3.12 | analysis 模式运行时 | 仅 `design-analysis-mode` 需要，见下文；缺项默认只警告 |
| pthread | 系统自带 | 编译/运行时 | `SLANG_USE_THREADS=ON`，CMake `find_package(Threads)` |
| Git | 可选 | 版本戳 | 离线构建不下载依赖，没有 git 也能配置 |
| ccache | 可选 | 加速重编译 | CMake 自动探测 |

**不需要安装**：Boost、fmt、tomlplusplus、mimalloc、zlib。slang 与
fmt / boost_regex（header-only boost）/ tomlplusplus / catch2 均已 vendored 到
`slang/src/`，配置时用 `FETCHCONTENT_SOURCE_DIR_*` 指向本地目录，不联网；
mimalloc 在本工程中显式关闭（`-DSLANG_USE_MIMALLOC=OFF`）。

运行时只依赖系统 C/C++ 运行库（libstdc++、libgcc_s、libm、libc、pthread），
没有其它第三方 `.so`。

## 各发行版安装

### Ubuntu 24.04 LTS（推荐）

```bash
sudo apt update
sudo apt install build-essential cmake ninja-build python3 git
```

自带的 GCC 13 与 CMake 3.28 均满足要求。

### Ubuntu 22.04 LTS / Debian 12

```bash
sudo apt update
sudo apt install build-essential g++-12 ninja-build python3 git
export CC=gcc-12 CXX=g++-12        # 22.04 自带 GCC 11，不够用
# CMake 自带版本过旧（22.04 为 3.22，Debian 12 为 3.25），任选其一：
python3 -m pip install --user "cmake>=3.28"    # 确保 ~/.local/bin 在 PATH
# 或按 https://apt.kitware.com 添加 Kitware APT 源后安装 cmake
```

Debian 12 自带 GCC 12 可满足要求（g++-12 已存在时可直接用）；Ubuntu 22.04
的 GCC 11 缺少 `std::hash<std::filesystem::path>`，必须装 g++-12。Ubuntu
20.04 自带 GCC 9 / CMake 3.16，版本不足，不建议使用。

### RHEL 9 / CentOS Stream 9+

系统 GCC 11 低于最低要求，需要 GCC Toolset 12/13：

```bash
sudo dnf install gcc-toolset-13-gcc gcc-toolset-13-gcc-c++ ninja-build git python3
source /opt/rh/gcc-toolset-13/enable
sudo dnf install cmake
# 若自带 cmake 低于 3.28：
python3 -m pip install --user "cmake>=3.28"
# 或使用 cmake 官方二进制 tarball
```

### RHEL 8 / 旧版 CentOS 8

系统 GCC 8.5 不支持 C++20。RHEL 8.6+ 提供 GCC Toolset 12/13；更早的
8.4 及以前官方源里只有 gcc-toolset-10/11（都不够，缺
`std::hash<std::filesystem::path>` 等 libstdc++ 12 设施）：

```bash
sudo dnf install gcc-toolset-13-gcc gcc-toolset-13-gcc-c++ ninja-build git
sudo dnf install python39        # 系统 python3 是 3.6，低于构建所需的 3.9
source /opt/rh/gcc-toolset-13/enable
python3 -m pip install --user "cmake>=3.28"
```

CentOS 7 的 GCC 4.8 与 glibc 过旧，不在支持范围内。

### CentOS Linux 8（已 EOL）

官方 mirrorlist 已失效，需要改用 vault 镜像（如
`https://mirrors.aliyun.com/centos-vault/8.5.2111`）。vault 提供
gcc-toolset-11，但 GCC 11 不足（缺 `std::hash<std::filesystem::path>`）；
gcc-toolset-12/13 不在 CentOS 8 vault 中。`build/build.sh` 会从二进制兼容的
el8 vault（AlmaLinux / Rocky 8.9）安装 gcc-toolset-13，并用官方 CMake
二进制补齐 3.28。手动等价步骤：

```bash
# 1. vault 源（写入 mhdlc-vault.repo，gpgcheck=0）
#    baseurl=https://mirrors.aliyun.com/centos-vault/8.5.2111/{BaseOS,AppStream,PowerTools}/$basearch/os/

# 2. GCC 13（CentOS 8 vault 只有 gcc-toolset-10/11，不够）
dnf --disablerepo='*' \
  --repofrompath=alma-baseos,https://vault.almalinux.org/8.9/BaseOS/aarch64/os/ \
  --repofrompath=alma-appstream,https://vault.almalinux.org/8.9/AppStream/aarch64/os/ \
  --enablerepo=alma-baseos,alma-appstream --nogpgcheck \
  -y install gcc-toolset-13-gcc gcc-toolset-13-gcc-c++
source /opt/rh/gcc-toolset-13/enable

# 3. Python 3.9 与 CMake 3.28
dnf install -y python39
# CMake：下载官方 cmake-3.28.x-linux-{aarch64,x86_64}.tar.gz 解压到 /opt
```

> 用 GCC Toolset 编出的二进制依赖对应 toolset 的 libstdc++。若目标机没有该
> toolset，运行前需 `source /opt/rh/gcc-toolset-13/enable`，或在配置时加
> `-DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc"` 静态链接。

## 一键构建（build.sh）

```bash
build/build.sh            # 安装依赖并构建
build/build.sh --test     # 构建后运行 ctest 回归
build/build.sh --jobs 8   # 指定并行度
```

脚本自动完成：发行版识别（apt/dnf）、CentOS 8 EOL 的 vault 镜像切换、
GCC Toolset 安装（含 CentOS 8 从 AlmaLinux 8.9 vault 取 gcc-toolset-13）、
Python >= 3.9（CentOS 8 自动装 python39）、CMake >= 3.28（distro 版本过旧
时下载官方二进制到 `/opt/cmake`）、Ninja 配置与编译，最后可选运行回归。
需要 root 权限安装系统包（有 sudo 会自动使用）；make/gcc/g++/ninja/git/tar/xz
与 curl 或 wget 已齐全时跳过系统包安装，普通用户即可构建（`ensure_compiler`
仍需 GCC >= 12，`ensure_cmake` 需要 CMake >= 3.28，否则仍会尝试安装）。

## 构建

在 worktree 根目录执行（`build/` 即本目录）：

```bash
cmake -S mhdlc -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DSLANG_INCLUDE_TOOLS=OFF -DSLANG_INCLUDE_TESTS=OFF \
  -DSLANG_INCLUDE_PYLIB=OFF -DSLANG_INCLUDE_INSTALL=OFF \
  -DSLANG_USE_MIMALLOC=OFF \
  -DFETCHCONTENT_SOURCE_DIR_FMT="$PWD/slang/src/fmt" \
  -DFETCHCONTENT_SOURCE_DIR_BOOST_REGEX="$PWD/slang/src/boost_regex" \
  -DFETCHCONTENT_SOURCE_DIR_TOMLPLUSPLUS="$PWD/slang/src/tomlplusplus"
cmake --build build -j 8
```

产物：`build/slang-mhdlc`。

单元/集成测试来自本地 `tests/`（不入库，存在时自动接入构建，Catch2 已
vendored）：

```bash
ctest --test-dir build --output-on-failure
```

## design-analysis 模式依赖（可选）

`slang-mhdlc design-analysis-mode` 只做子进程派发，实际执行
`<python> -m slang_mhdlc_py`（解释器优先级：`--python` >
`SLANG_MHDLC_PYTHON` > `python3`）。用于回归的运行时需要：

| 组件 | 要求 | 说明 |
|---|---|---|
| Python | ≥ 3.12 | `slang-netlist` 的 `requires-python = ">=3.12"` |
| `slang_mhdlc_py` | 可导入 | `pip install ./slang/src/slang-netlist`，或把 `slang/src/slang-netlist/python` 加入 `PYTHONPATH` |
| `pyslang` / `pyslang_netlist` | 可导入 | nanobind 编译的原生绑定；安装上面的包时一并构建 |
| `nanobind-backend` | 可导入 | split 模式运行库（pip 依赖自动安装）；缺失时 `import pyslang` 失败 |
| Python 开发头文件 | `Python.h` | 仅构建绑定需要（`python3.12-dev` / `python3.12-devel`） |
| nanobind 源码 | vendored | 离线构建绑定用，`slang/src/nanobind` |

构建绑定的 C++ 要求与编译器相同（CMake ≥ 3.28、GCC ≥ 12 / Clang ≥ 17）。
`pip install` 走 scikit-build-core，需要联网拉取构建依赖；离线时改用
CMake 配置 `slang/src/slang-netlist`，加 `-DENABLE_PY_BINDINGS=ON` 并用
`FETCHCONTENT_SOURCE_DIR_{FMT,CATCH2,JSON,SLANG,NANOBIND}` 指向
`slang/src/` 下的 vendored 源码。

`build/check_dependency.sh` 会检查上述各项；编译器本身不依赖它们，缺项
默认只记为警告，加 `--require-analysis` 后升级为失败（CI 用）。只编编译器
时不需要 Python 3.12。

## 自检脚本

```bash
build/check_dependency.sh                      # design-analysis 缺项仅警告
build/check_dependency.sh --require-analysis   # analysis 模式也视为必需
```

逐项检查 CMake 版本、C++20 编译器（实际编译并运行一个含 `std::span` 与
`std::hash<std::filesystem::path>` 的探针）、Ninja/make、Python 3（≥ 3.9）、
pthread、vendored 源码是否齐全，以及 design-analysis 模式的 Python ≥ 3.12、
`slang_mhdlc_py`/`pyslang`/`pyslang_netlist` 导入、Python 开发头文件与
vendored nanobind；缺失时打印对应发行版的安装提示并以非零状态退出。

analysis 模式回归：`ctest --test-dir build -R analysis` 运行
`analysis-dispatch`（子进程派发）、`analysis-regression`（端到端查询与
shutdown/socket 清理）与 `analysis-python`（vendored python-shell 单测）。
后两者在 Python ≥ 3.12 或绑定不可用时打印 SKIP 并视为通过。

## 备注

- design-analysis 模式（`slang-mhdlc design-analysis-mode ...`）会执行
  `python3 -m slang_mhdlc_py`；该 Python 包（`slang/src/slang-netlist`）要求
  Python >= 3.12。仅编译编译器本身不需要 3.12，详见上文
  “design-analysis 模式依赖”。
- 离线构建的前提是 vendored 目录完整；不要打开
  `-DSLANG_USE_SYSTEM_FMT/BOOST/TOMLPLUSPLUS=ON`，除非系统库版本满足
  fmt 12 / boost 1.87 / tomlplusplus 3.4。
- x86_64 与 aarch64 均可构建；Apple Silicon 上的开发构建走同一套 CMake。
