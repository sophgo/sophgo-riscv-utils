# pcie-topo

SG2042 BMC 用的 PCIe 拓扑上报工具：从 sysfs 收集 PCIe 拓扑，序列化成二进制格式，通过 IPMI KCS 发给 BMC。

单文件 C 程序（`pcie-topo.c`），无第三方库依赖。

## 目录结构

```
pcie-topo.c        主程序（收集 + 序列化 + IPMI 发送）
Makefile           构建规则（宿主 / 交叉两条路径）
pcie-topo.service  systemd unit
pcie-topo.spec     RPM 打包脚本
```

## 构建

### 宿主构建（x86-64 上即可）

```sh
make        # 编出 ./pcie-topo（宿主 cc，动态链接，仅本地用，不交付）
```

### 交叉构建（给 SG2042 的 RISC-V 目标机）

```sh
make cross  # 编出 build-riscv64/pcie-topo（riscv64-linux-gnu-gcc 静态链接）
```

前提：安装交叉工具链 `sudo apt install gcc-riscv64-linux-gnu`。

有 qemu + binfmt 的话（`qemu-riscv64`），交叉产物可以直接在 x86 主机上跑：

```sh
./build-riscv64/pcie-topo --once --dump /tmp/topo.bin --sysfs /sys
```

### RPM 打包

```sh
rpmbuild -bb --target riscv64 pcie-topo.spec
```

spec 会把源码拷进干净的 build 目录跑 `make cross`，并用 `file` 校验产物必须是 RISC-V + 静态链接，否则构建失败。包内安装：

- `/usr/bin/pcie-topo`
- `/usr/lib/systemd/system/pcie-topo.service`
- `/usr/lib/modules-load.d/pcie-topo.conf`（开机加载 `ipmi_si`）

**Ubuntu 22.04 (rpm 4.17) 宿主需要** `/etc/rpmrc` 里有：

```
buildarch_compat:   x86_64: noarch riscv64
```

否则 `rpmbuild --target riscv64` 会直接报 "No compatible architectures found for build"。

## 运行

```sh
pcie-topo [--sysfs DIR] [--dump FILE] [--once]
```

| 选项 | 作用 |
|---|---|
| `--sysfs DIR` | 用指定目录代替 `/sys` 作为 sysfs 根（测试 / 无真实硬件时用） |
| `--dump FILE` | 只把序列化后的拓扑包写到 FILE，不发送 |
| `--once` | 跑一轮（收集 + 发送）后退出；不带任何选项时默认进入守护模式 |

典型用法：

```sh
# 本机看拓扑（只收集 + dump，不碰 IPMI）
./pcie-topo --sysfs /sys --dump /tmp/topo.bin

# 守护模式（默认）：每 5 秒收集一次并发给 BMC，失败不退出、日志节流
./pcie-topo
```

守护模式默认每 5 秒上报一轮（`pcie-topo.service` 就是这么跑的，装包后 systemd 自动 enable）。

## 提交范围

只提交源码和打包脚本：

- **提交**：`pcie-topo.c`、`Makefile`、`pcie-topo.spec`、`pcie-topo.service`、`.gitignore`
- **不提交**（已在本目录 `.gitignore` 里）：`pcie-topo`（宿主二进制）、`build-riscv64/`（交叉产物）、`tests.h` / `tests/`（内嵌自测，不上传）、`*.rpm`、rpmbuild 中间目录
