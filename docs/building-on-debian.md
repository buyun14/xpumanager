# 在非官方平台构建 XPUM 的实践记录

本文记录在 **Debian 13 (trixie) + Intel Arc B580** 上从源码构建 `xpu-smi` 的完整过程，
并说明遇到的真实障碍及其根因。

> **背景**：上游 [README](../README.md) 明确将 XPU-SMI 的支持范围限定为
> **Ubuntu 24.04.3 / 26.04** 与 **Intel Arc Pro 系列** GPU。
> 本次实践是在 **Debian 13** + **消费级 Arc B580（非 Pro）** 上完成的，
> 属于官方支持范围之外，因此遇到了一些文档未覆盖的问题。
>
> 本文记录的是**实测结果**，不是对任何环境的通用建议。

---

## 目录

- [最终结果](#最终结果)
- [环境概览](#环境概览)
- [快速构建步骤](#快速构建步骤)
- [踩坑记录](#踩坑记录)
  - [1. conan.lock 已过期](#1-conanlock-已过期)
  - [2. ConanCenter 网络延迟](#2-conancenter-网络延迟)
  - [3. Python 被 EXTERNALLY-MANAGED 锁定](#3-python-被-externally-managed-锁定)
  - [4. 编译器版本与 -Werror](#4-编译器版本与--werror)
  - [5. meson install 剥离 RPATH](#5-meson-install-剥离-rpath)
  - [6. 核心问题：loader 与驱动版本必须匹配](#6-核心问题loader-与驱动版本必须匹配)
- [根本矛盾：README 与 conanfile.py 的版本要求不一致](#根本矛盾readme-与-conanfilepy-的版本要求不一致)
- [Level Zero loader 升级（1.24.1 → 1.36.0）](#level-zero-loader-升级loader-1241--1360)
- [SYSMAN 兼容垫片](#sysman-兼容垫片)
- [xpumd Go 绑定的 Level Zero 头文件版本](#xpumd-go-绑定的-level-zero-头文件版本)
- [已知限制](#已知限制)
- [环境清理](#环境清理)

---

## 最终结果

构建成功，`xpu-smi` 可正常枚举并查询本机 GPU：

```
$ xpu-smi discovery
  Device ID     Device Information
  0             Device Name: Intel(R) Arc(TM) B580 Graphics
                Device State: normal
                Vendor Name: Intel(R) Corporation
                SOC UUID: 00000000-0000-0004-0000-0000e20b8086
                PCI BDF Address: 0000:04:00.0
                DRM Device: /dev/dri/card0
                Function Type: physical
```

| 指标 | 结果 |
|---|---|
| 编译 | 115/115 目标完成，`-Werror` 下零警告 |
| 运行 | `discovery` / `--query-gpu` / `--display` / `--loop` 均正常 |
| Level Zero | loader **1.36.0**（GitHub release 安装），导出 923 个符号 |
| SYSMAN 垫片 | **已废弃**（loader 1.36.0 原生导出那 3 个符号） |
| xpumd | `make build`（非 stub）**成功**，真实硬件采集 34 条指标 |
| 降级项 | 3 个 SYSMAN 诊断接口在**驱动侧**不支持（见[已知限制](#已知限制)） |

---

## 环境概览

```
操作系统    Debian GNU/Linux 13 (trixie)
内核        6.12.113+deb13-amd64
架构        x86_64
CPU         20 核 / 125 GiB 内存
GPU         Intel Battlemage G21 [Arc B580]  @ 0000:04:00.0
内核驱动    xe (CONFIG_DRM_XE=m)
用户态驱动  libze-intel-gpu1 25.31.34666.3-1
Level Zero  libze1 1.36.0（由 GitHub release 手工安装，非 apt）
编译器      gcc-13 / g++-13 13.3.0
```

> **2026-11-24 更新**：系统 Level Zero loader 已从 1.24.1 升级到 **1.36.0**。
> 这一步改变了本文档中多处结论 —— SYSMAN 兼容垫片**不再需要**，
> `xpumd` 的 `make build`（非 stub）**也能通过**。
> 详见 [Level Zero loader 升级](#level-zero-loader-升级loader-1241--1360)。

### 与上游 CI 的差异

上游 CI 基线为 `ubuntu:24.04`（见 `.github/docker/Dockerfile.coverage`）。
本机与它的关键差异：

| 项 | 上游 CI | 本机 |
|---|---|---|
| 发行版 | Ubuntu 24.04 | Debian 13 |
| Level Zero loader | Conan 1.33.1 | 系统 1.36.0 |
| Python 管理 | `--break-system-packages` | `EXTERNALLY-MANAGED` |
| GPU | Arc Pro（官方支持） | Arc B580（非 Pro） |

### 依赖满足情况

| 类别 | 依赖 | 状态 |
|---|---|---|
| 构建工具 | gcc-13 / g++-13 | 已就位（与 CI pin 一致） |
| | cmake 3.31.6、ninja 1.13.2、pkg-config 1.8.1 | 已就位 |
| 系统库 | libhwloc-dev 2.14.0、libpciaccess-dev 0.17 | 已就位 |
| | libcurl4-openssl-dev 8.14.1、libudev-dev 259 | 已就位 |
| 运行工具 | dmidecode、lspci、clinfo、lsusb、vainfo、dpkg | 已就位 |
| Python 工具 | **meson ≥ 1.10** | 缺失，apt 无候选版本 |
| | **conan ≥ 2.0** | 缺失，且受系统 Python 锁定 |
| Conan 托管 | level-zero、igsc、metee、nlohmann_json、cli11 | 由 Conan 拉取 |
| 检查工具 | codespell、shellcheck、doxygen | 仅 `lint`/`docs` 目标需要 |

> **关键前提**：`libcurl.a` 与 `libhwloc.a` 必须存在，Conan 以静态方式链接它们。
> 本机的 `-dev` 包提供了这些静态库，因此可复用系统版本。

---

## 快速构建步骤

```bash
cd /public/vllm/xpumanager

# 1) Python 工具链 —— 必须用 venv 绕开 EXTERNALLY-MANAGED
python3 -m venv .venv
source .venv/bin/activate
pip install "conan>=2.0" "meson>=1.10"

# 2) Conan profile：cppstd 必须为 20，需同时提供 default 与 build
conan profile detect --force
# 手工修正 ~/.conan2/profiles/default 与 build：
#   compiler.version=13   (不要用默认探测出的 15)
#   compiler.cppstd=20    (不要用 gnu17)
#   [buildenv] CC=gcc-13  CXX=g++-13

# 3) 删除过期 lockfile，否则依赖解析失败
rm -f .conan/conan.lock

# 4) 首次构建本地 recipe（下载并编译上游源码）
conan create recipes/level-zero
conan create recipes/metee
conan create recipes/igsc

# 5) 拉取依赖。复用系统库以跳过 openssl/zlib/libcurl 源码编译
conan install . --output-folder=.conan/ --build=missing -s build_type=Release \
  -o '&:use_system_curl=True' -o '&:use_system_hwloc=True'

# 6) 配置与编译（loader 1.36.0 下**无需** SYSMAN 垫片）
meson setup builddir --native-file .conan/conan_meson_native.ini \
  -Dprefix=/usr
meson compile -C builddir
meson install -C builddir
```

> **注意**：若系统 loader 仍是 1.24.1，必须加 `-Dlevel_zero_sysman_compat=true`，
> 详见 [SYSMAN 兼容垫片](#sysman-兼容垫片)。
> meson 版本必须与原 builddir 一致（1.12.1），否则 `meson configure` 会报
> `build.dat references functions or classes that don't exist`，
> 需用 `meson setup --reconfigure` 重新配置。

### 选项说明

| 选项 | 是否建议 | 原因 |
|---|---|---|
| `-o use_system_curl=True` | **建议** | 系统 curl 8.14.1 > 要求 8.5.0，跳过源码编译 |
| `-o use_system_hwloc=True` | **建议** | 系统 hwloc 2.14.0 > 要求 2.9.3，同上 |
| `-Dlevel_zero_sysman_compat=true` | loader < 1.36 时必需 | 见 [SYSMAN 兼容垫片](#sysman-兼容垫片) |
| `-o use_system_levelzero=True` | **不要使用** | 会让 cgo 用系统头文件，API 版本断言失败 |
| `-Db_lto=false` | 可选 | 缩短编译时间 |
| `-D werror=false` | GCC ≥ 14 时需要 | 见[编译器版本](#4-编译器版本与--werror) |

---

## 踩坑记录

### 1. conan.lock 已过期

**现象**：`conan install` 依赖解析失败。

**根因**：`.conan/conan.lock` 锁定 `level-zero/1.27.0`，而 `conanfile.py` 要求 `1.33.1`。
该 lockfile 还包含 `boost-ext-ut` / `doctest` 等仅在 `with_tests=True` 时才出现的依赖。

**解决**：删除 lockfile。

```bash
rm -f .conan/conan.lock
```

> 另外，仓库内两个 Dockerfile 的依赖版本互相矛盾：
> `Dockerfile.coverage` 用 level-zero 1.33.1（**与 conanfile 一致**），
> 而 `Dockerfile` 用 `--name/--version` 硬覆盖成 1.23.1 / igsc 0.9.6（**已过时**）。
> 以 `Dockerfile.coverage` 为准。

---

### 2. ConanCenter 网络延迟

**现象**：首次 `conan install` 长时间无进展 —— 4 分钟内缓存包数量零增长，
进程状态 `S (sleeping)` 阻塞在 `do_sys_poll`，CPU 仅 2.6%，无任何编译进程。

**实测数据**：

| 指标 | 直连 | 经 `127.0.0.1:12080` 代理 |
|---|---|---|
| ConanCenter 响应 | 2.67 s | 0.37 s（快 7 倍） |
| GitHub 大文件带宽 | 1.09 MB/s | 2.59 MB/s |

**诊断要点**：进程无 `cc1plus`/`ninja`/`cmake` 子进程且 CPU 近空闲，
说明是**网络等待**而非编译开销。`/proc/<pid>/fd` 可直接看到卡在
下载 `curl-8.5.0.tar.xz`。

**两个叠加原因**：

1. ConanCenter 直连延迟过高；
2. `--build=missing` 遇到 `cppstd=20` + `gcc-13` 这类非常规组合，
   ConanCenter 通常**没有预编译包**，会退化为源码编译 openssl / zlib / libcurl，
   其中 OpenSSL 源码编译通常需要数分钟。

**解决**：走代理 + 复用系统库，彻底跳过这批重型依赖的源码编译。

```bash
export HTTPS_PROXY=http://127.0.0.1:12080
export HTTP_PROXY=http://127.0.0.1:12080
conan install . --output-folder=.conan/ --build=missing -s build_type=Release \
  -o '&:use_system_curl=True' -o '&:use_system_hwloc=True'
```

> 效果：从「卡死 4 分钟无进展」变为「数十秒完成」，且全部依赖命中缓存。

---

### 3. Python 被 EXTERNALLY-MANAGED 锁定

**现象**：无法 `pip install conan`。

**根因**：Debian 13 的 Python 3.13 带 `EXTERNALLY-MANAGED` 标记，
禁止直接安装第三方包。上游 CI 用的是 Ubuntu 24.04，因此加了
`--break-system-packages`；在 Debian 上该做法不推荐。

**解决**：使用虚拟环境（不要污染系统 Python）。

```bash
python3 -m venv .venv && source .venv/bin/activate
pip install "conan>=2.0" "meson>=1.10"
```

---

### 4. 编译器版本与 -Werror

`meson.build` 默认启用 `werror=true` + `warning_level=3` + `b_lto=true`。
GCC 版本越高告警越多，**GCC 15 的新告警极可能触发 `-Werror` 导致构建失败**。

**解决**：使用 `gcc-13`（与上游 CI pin 一致）。

```bash
# Conan profile 中指定，并配合 buildenv
compiler.version=13
[buildenv]
CC=gcc-13
CXX=g++-13
```

若必须使用 GCC 14+，加 `-D werror=false`（上游 `BUILDING.md` 也有此提示）。

> 附带好处：`conanfile.py` 依据 `__cpp_lib_format` 判定，
> gcc-13 已提供 `std::format`（`202110L`），因此**无需 `fmt` 依赖**。
> 若用 gcc-12 则会自动引入 `fmt/10.2.1`。

---

### 5. meson install 剥离 RPATH

**现象**：编译产物能运行，但 `meson install` 之后不能运行。

```
$ ./builddir/ial/cli/xpu-smi --version      # 正常
Intel XPU System Management Interface -- v2.2

$ /usr/bin/xpu-smi                          # 失败
/usr/bin/xpu-smi: symbol lookup error: undefined symbol: zesDevicePciLinkSpeedUpdateExt
```

> 退出码 **127**，容易被误读为「命令未找到」。

**根因**：`builddir` 内的二进制带有指向 Conan 缓存的 RPATH，
而 `meson install` 会剥离它。安装后的程序随即回落到系统 loader
（1.24.1），而该版本不导出所需的 SYSMAN 符号。
`meson.build` 中**完全没有 `install_rpath` 配置**。

**错误做法**：用 `patchelf` 把 Conan 的 1.33.1 loader 塞进 `/usr/local/lib`
并设置 RPATH。**这会让情况更糟**，原因见下一节。

---

### 6. 核心问题：loader 与驱动版本必须匹配

这是本次最关键、也最容易走错路的发现。

**loader 与厂商驱动需要协商出一致的 DDI 版本**。把过新的 loader 强行装上，
会在 `zeInit()` 阶段直接失败：

```
# 使用 Conan 编译的 loader 1.33.1
$ ZE_ENABLE_LOADER_DEBUG_TRACE=1 zeInit
Loading Driver libze_intel_gpu.so.1 succeeded from: /lib/x86_64-linux-gnu/libze_intel_gpu.so.1
ze_lib Context Init() zeDdiTableInit failed with ZE_RESULT_ERROR_UNSUPPORTED_VERSION
=> zeInit 0x78000002                                    # DRIVER_NOT_FOUND

# 使用系统 loader 1.24.1（厂商配套版本）
$ ZE_ENABLE_LOADER_DEBUG_TRACE=1 zeInit
Loading Driver libze_intel_gpu.so.1 succeeded
check_drivers(flags=ZE_INIT_FLAG_GPU_ONLY)
=> zeInit 0x0                                           # 成功
```

**教训**：不要试图通过升级 loader 来解决符号缺失。
**loader 与驱动必须是厂商配套的版本组合。**

> **2026-11-24 修正**：上述「loader 必须与驱动配套」的结论**只在 loader 1.24.1
> 这个特定版本上成立**。实测把系统 loader 升级到 **1.36.0** 后，与**同一个**
> 驱动 25.31.34666 搭配可以正常工作，`zeInit()` 成功。
> loader 的 DDI 表版本（1.36.0 内含 `loader_driver_ddi46` ~ `ddi54`）
> 向下兼容旧驱动，因此「loader 过新导致 UNSUPPORTED_VERSION」并非普遍规律，
> 而取决于具体版本组合。参见
> [Level Zero loader 升级](#level-zero-loader-升级loader-1241--1360)。

**正确做法**：保留系统 loader，只补上它确实缺失的符号 —— 见下一节。

---

## Level Zero loader 升级（1.24.1 → 1.36.0）

这是 2026-11-24 做的关键一步，直接消除了 SYSMAN 垫片和 stub 构建这两处补丁。

### 为什么能升级

之前担心「loader 过新 → `zeInit()` 报 `ZE_RESULT_ERROR_UNSUPPORTED_VERSION`」，
但实测 loader **1.36.0 + 驱动 25.31.34666** 组合工作正常。
1.36.0 的 DDI 表（`loader_driver_ddi46` ~ `ddi54`）向下覆盖旧驱动。

### 安装步骤

Debian 13 仓库只有 `libze1 1.24.1-2`，且 apt 源中无更高版本。
从 Intel 官方 GitHub release 取：

```bash
# 1) 取公钥并验证签名
gpg --keyserver keyserver.ubuntu.com --recv-keys FA26F9ABC393CB1B851D061BA00302178DE462E4
#    签名验证：gpg --verify sig.asc libze1_1.36.0.deb
#    → "完好的签名，来自于 'Intel oneAPI Level Zero Developers'"

# 2) libze-dev 依赖 libze1 严格同版本，必须一起升
dpkg -i libze1_1.36.0+u24.04_amd64.deb libze-dev_1.36.0+u24.04_amd64.deb
```

### 关键坑：三件套必须同版本一起换

`libze1` 包内含三个 SONAME 相同的库：

```
libze_loader.so.1         -> libze_loader.so.1.36.0
libze_tracing_layer.so.1  -> libze_tracing_layer.so.1.36.0
libze_validation_layer.so.1 -> libze_validation_layer.so.1.36.0
```

**只替换 loader 而留下 1.24.1 的 tracing/validation 层，会导致 vLLM 报**
`XPU device count is zero` → `No XPU devices are available`。

这个故障**单进程 torch 测试测不出来**（torch 走 RPATH 解析），
只有 vLLM 这类走 `LD_LIBRARY_PATH` 的进程才会暴露。
诊断时务必**三件套一起**替换再验证。

### 升级后的收益

- loader 1.36.0 导出 **923** 个符号，1.24.1 只有 **737** 个
- 补齐了 Go 绑定缺失的全部 **15 个** SYSMAN 符号
  （`zesRasGetStateExp2`、`zesPowerGetLimitsExt2`、`zesInfoLog*Ext`、
  `zesDevicePciLinkSpeedUpdateExt` 等）
- `meson setup` **不再需要** `-Dlevel_zero_sysman_compat=true`
- `xpumd` 的 `make build`（非 stub）**可以成功**

---

## 根本矛盾：README 与 conanfile.py 的版本要求不一致

这是导致前述所有问题的根源：

| 来源 | Level Zero 要求 |
|---|---|
| `README.md`（Runtime Dependencies） | **v1.27.0 or later** |
| `conanfile.py` | **`level-zero/1.33.1`**（强制） |
| 官方 Ubuntu 24.04 仓库实测 | 1.24.x ~ 1.2x 区间 |

`conanfile.py` 硬编码了 `1.33.1`，而 README 声明 `1.27.0+` 即满足要求。
对于不自带 Level Zero 1.33.1 的发行版，按 README 判断「依赖已满足」的用户，
实际会在运行时遭遇符号缺失。

> **解法**：Debian 13 仓库只提供 `libze1 1.24.1-2`，但可以从
> [oneapi-src/level-zero](https://github.com/oneapi-src/level-zero) 的
> GitHub release 直接取 `libze1_1.36.0+u24.04_amd64.deb` 安装。
> 见 [Level Zero loader 升级](#level-zero-loader-升级loader-1241--1360)。

---

## SYSMAN 兼容垫片

> **2026-11-24 起本节仅在 loader < 1.36 时适用**。
> loader 升级到 1.36.0 后，三个符号由 loader 原生导出，
> 应使用 `-Dlevel_zero_sysman_compat=false`（默认值），让真实实现生效。

在保留旧系统 loader 的前提下，只需补齐缺失的符号。
比对 xpu-smi 所需的全部 **112 个** Level Zero 外部符号
（启用垫片前）后确认，loader 1.24.1 **仅缺 3 个**：

```
zesDevicePciLinkSpeedUpdateExt
zesRasGetStateExp2
zesRasGetSupportedCategoriesExp
```

三者均为**冷门诊断接口**，不涉及设备发现、遥测、功耗/风扇控制、
固件更新、ECC 等核心功能。

`hal/core/level_zero_compat.c` 提供桩函数，缺失时返回
`ZE_RESULT_ERROR_UNSUPPORTED_FEATURE` —— 这与实际情况语义相符，
且 xpum 既有代码已将非 `ZE_RESULT_SUCCESS` 结果视为「不支持」并优雅降级。

启用方式（**默认关闭**，loader 自带这些符号时仍使用真实实现）：

```bash
meson setup builddir --native-file .conan/conan_meson_native.ini \
  -Dlevel_zero_sysman_compat=true
```

### 编写时的两个陷阱

1. **头文件引用方式**：必须 `#include <zes_ddi.h>`，而非 `<level_zero/zes_api.h>`。
   Meson 只把 `include/level_zero` 加入 `-I` 路径，后者无法解析。
   `zes_ddi.h` 中的函数指针 typedef 是权威的 C ABI。

2. **枚举常量**：正确常量是 `ZES_DEVICE_ACTION_NONE`（枚举），
   不存在 `ZES_STRUCTURE_TYPE_DEVICE_ACTION`。

---

## xpumd Go 绑定的 Level Zero 头文件版本

> 上游 `947b47ea`（bump C headers to API v1.19.12）之后新增。

### 现象

编译 `xpumd` 的 Go 绑定时报错：

```
# github.com/intel/level-zero-go/core
../../level-zero-go/core/core_static.go:29:5: invalid array length
  _level_zero_header_minor_API_version_too_old (constant -6 of type int)
```

### 根因

`level-zero-go/core/core_static.go` 用**编译期数组长度**做版本断言：

```go
_level_zero_header_minor_API_version_too_old =
    int(C.ZE_API_VERSION_CURRENT&0xffff) - int(API_VERSION_CURRENT&0xffff)
```

绑定生成于 Level Zero API **1.19**（`API_VERSION_CURRENT = 65555`），
而当时的系统头文件只有 API **1.13**（loader 1.24.1 自带），差值 `-6` → 负数数组长度。

> **2026-11-24 更新**：系统 `libze-dev` 已升到 **1.36.0**，
> 其头文件 API 版本高于 1.19，该断言**自然通过**。
> 但仓库里 vendored 的 1.19 头文件方案**依然有效且更可控**
> （头文件版本与仓库绑定严格对应），建议保留。

注意：**这与 SYSMAN 垫片是两回事**。垫片补的是**运行时**符号缺失，
这里是**编译期**头文件版本不匹配。

### 解决

仓库里已经 vendored 了 1.19 的头文件
（`xpumd/level-zero-go/level-zero/`，逐字拷贝自 oneapi-src/level-zero v1.34.0），
只需让 pkg-config 指向它们，而**运行时仍链系统 loader**：

```bash
# /public/vllm/.pkgconfig/level-zero.pc
prefix=/public/vllm/xpumanager/xpumd/level-zero-go/level-zero
includedir=${prefix}
libdir=/usr/lib/x86_64-linux-gnu

Name: Level Zero
Description: Level Zero (vendored API 1.19 headers, system loader)
Version: 1.19
Libs: -L${libdir} -lze_loader
Cflags: -I${includedir}
```

```bash
export PKG_CONFIG_PATH=/public/vllm/.pkgconfig:$PKG_CONFIG_PATH
```

思路与上游 stub driver 的 `level-zero-stub/level-zero.pc` 一致：
头文件用新版、链接库用系统版。

### 链接期符号缺失（Go 侧）

即使头文件版本对上了，链接 `xpumd` 时仍会失败：

```
/usr/bin/ld: ... undefined reference to `zesPowerGetUsage'
/usr/bin/ld: ... undefined reference to `zesDriverGetProperties'
...
```

Go 绑定通过 cgo **直接调用**这些 SYSMAN 扩展函数，
而 loader 1.24.1 完全没有导出它们。共缺 **15 个**：

| 类别 | 符号 |
|---|---|
| 健康状态 | `zesDeviceGetHealthStatusExt`、`zesDeviceSetHealthStatusExt`、`zesDevicePciLinkSpeedUpdateExt` |
| Driver 属性/事件 | `zesDriverGetProperties`、`zesDriverEventRegisterExt`、`zesDriverEventListenExt` |
| Info logs | `zesInfoLogCreateInstanceExt`、`zesInfoLogGetPropertiesExt`、`zesInfoLogInstanceDeleteExt`、`zesInfoLogInstancePeekWithMetadataExt`、`zesInfoLogInstanceReadWithMetadataExt`、`zesDriverEnumInfoLogsExt` |
| 功耗 | `zesPowerGetUsage`、`zesPowerGetLimitsExt2`、`zesPowerSetLimitsExt2` |

这与 C++ 侧的 SYSMAN 垫片是**同一个根因**（loader 太老），只是 Go 侧
无法像 C++ 那样在目标文件里塞桩 —— cgo 绑定是直接外部引用。

> **2026-11-24 更新**：系统 loader 升级到 **1.36.0** 后，
> 这 15 个符号**全部由 loader 原生导出**，
> 因此 `make build`（非 stub）**现在可以直接成功**：
>
> ```bash
> cd xpumd
> export GOPROXY=https://goproxy.cn,direct
> export GOSUMDB=sum.golang.google.cn
> export PKG_CONFIG_PATH=/public/vllm/.pkgconfig:$PKG_CONFIG_PATH
> make build              # 产出 dist/xpumd 和 dist/xpuinfo-cli
> ```
>
> 验证：`ldd -r dist/xpumd | grep -c 'undefined symbol'` → **0**。

**（loader 较旧时的）解决：用上游自带的 stub driver 构建**（上游 CI 的常规路径）。
`level-zero-go/level-zero-stub/` 实现了全部 146 个 SYSMAN 符号：

```bash
# 需要额外的系统依赖
apt-get install -y libcyaml-dev libyaml-dev

cd xpumd
export GOPROXY=https://goproxy.cn,direct
export GOSUMDB=sum.golang.google.cn
make build-stub        # 产出 dist-stub/xpumd 和 dist-stub/xpuinfo-cli
```

运行需要指定 stub 的配置：

```bash
SYSMAN_STUB_CONFIG=level-zero-go/level-zero-stub/example-config.yaml \
  ./dist-stub/xpumd --config config-example.yaml
```

> **注意**：`make build-stub` 用的是 stub driver，指标来自模拟设备，
> **不是真实硬件**。loader ≥ 1.36 时应优先用 `make build`。

### xpumd 运行时配置（本机实测）

`config-example.yaml` 里的 Prometheus exporter 默认端口 `8080`，
collector 自身的 telemetry 默认绑 `localhost:8888`。
本机 `8888` 被 docker 占用，实测可行的配置：

```yaml
exporters:
  prometheus:
    endpoint: "127.0.0.1:18888"     # 换成空闲端口

service:
  telemetry:
    metrics:
      readers:                       # collector v0.165 用 readers 语法
        - pull:
            exporter:
              prometheus:
                host: 127.0.0.1
                port: 18889           # 必须与上面的 exporter 端口不同
```

> 旧写法 `service.telemetry.metrics.address` 在 v0.165 已失效，
> 会报 `'migration.MetricsConfigV030' has invalid keys: address`。

启动后确认：

```bash
curl -s http://127.0.0.1:18888/metrics | grep -c '^hw_'   # 本机 34 条真实指标
```

实测 `make build` 的产物在真实 Arc B580 上采集到
`hw_gpu_info`、`hw_memory_*`、`hw_power_*`、`hw_energy_joules_total`、
`hw_frequency_*` 等指标，`sysman/ras.go` 报
`Sysman RAS error sets {created: 0, enumerated: 0}`（消费卡无 RAS 记录，属正常）。

### 顺带：Go 模块代理

`proxy.golang.org` 在本机不可达（IPv6 解析到 `2607:f8b0:400a:800::2011` 后超时），
需改用国内镜像：

```bash
export GOPROXY=https://goproxy.cn,direct
export GOSUMDB=sum.golang.google.cn
```

### 已知非问题

`level-zero-go/internal/testhelper` 需要 `-tags test`（跑 stub 测试）
或 `-tags lint`（跑 golangci-lint）。裸 `go build ./...` 报
`undefined: stubReload` 属**上游设计**，不是回归。

---

## 已知限制

以下 3 项功能在本机不可用，属**预期的降级行为**：

| 功能 | 受影响接口 | 原因 |
|---|---|---|
| PCIe 链路降速 | `zesDevicePciLinkSpeedUpdateExt` | 驱动侧不支持 |
| per-tile RAS 错误计数 | `zesRasGetStateExp2` | 驱动侧不支持 |
| RAS 类别查询 | `zesRasGetSupportedCategoriesExp` | 驱动侧不支持 |

> **2026-11-24 更新**：loader 升级到 1.36.0 后，这 3 个接口**已能正常调用**，
> 返回的是驱动给出的 `ZE_RESULT_ERROR_UNSUPPORTED_FEATURE` ——
> 即 **loader 侧已通，是消费级 Arc B580 的驱动/硬件本身不支持**。
> 旧版（loader 1.24.1 + 垫片）是在 loader 侧就被挡掉。
>
> 实测日志：`xpu-smi raslog` 输出
> `Failed to query extension properties. 0x78000003 (ZE_RESULT_ERROR_UNSUPPORTED_FEATURE)`。
> 这是**真实的能力探测结果**，不再是垫片的假响应。

其余功能（设备枚举、遥测、功耗/风扇、固件更新、ECC）
均基于 Level Zero 稳定接口，不受影响。

### 驱动升级

若需启用上述功能，需将 **loader 与 GPU 驱动一并**升级。
实测 loader 1.36.0 + 驱动 25.31.34666 组合可以正常工作；
更高的驱动版本（compute-runtime ≥ 25.48）在本机 6.12 内核上会
直接 `Abort`（`gmm_helper/resource_info.cpp` / `command_stream_receiver.cpp`），
需先升级内核到 6.14+/7.x。

---

## 环境清理

本次实践中曾部署过一个错误的 loader 配置，已完整回滚。
若你在类似环境中操作过，请确认以下状态：

```bash
# 1. xpu-smi 不应带 RPATH
readelf -d /usr/bin/xpu-smi | grep -iE 'rpath|runpath' || echo "无 RPATH（正确）"

# 2. /usr/local/lib 不应残留 level-zero
ls /usr/local/lib/libze_loader* 2>/dev/null || echo "已清理"

# 3. 程序应加载系统 loader
ldd /usr/bin/xpu-smi | grep ze_loader
# 期望：/lib/x86_64-linux-gnu/libze_loader.so.1

# 4. loader 三件套应同版本（升级后务必检查）
ls -l /usr/lib/x86_64-linux-gnu/libze_{loader,tracing_layer,validation_layer}.so.1
# 期望：三个都指向 .so.1.36.0
```

> `/usr/local/lib` 在 `/etc/ld.so.conf.d/` 中的优先级**低于**
> `/usr/lib/x86_64-linux-gnu`，因此把新 loader 放在那里不会影响
> 其他软件（如 vLLM）继续使用系统原有的 loader。
>
> 升级 loader 后 **vLLM 也要一并验证**：
> 它走 `LD_LIBRARY_PATH` 解析 loader，三件套版本不一致会导致
> `XPU device count is zero`。

---

## 参考

- 上游构建文档：[../BUILDING.md](../BUILDING.md)
- 上游 CI 构建环境：[../.github/docker/Dockerfile.coverage](../.github/docker/Dockerfile.coverage)
- Level Zero 发行说明：<https://github.com/oneapi-src/level-zero/releases>
- Level Zero loader 1.36.0 下载：
  <https://github.com/oneapi-src/level-zero/releases/tag/v1.36.0>
  （`libze1_1.36.0+u24.04_amd64.deb` / `libze-dev_1.36.0+u24.04_amd64.deb`）
- Intel GPU 驱动安装指南：<https://dgpu-docs.intel.com/installation-guides/index.html>
