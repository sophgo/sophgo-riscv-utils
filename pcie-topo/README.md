# pcie-topo

SG2042 BMC 用的 PCIe 拓扑上报工具：从 sysfs 收集 PCIe 拓扑，序列化成二进制格式，通过 IPMI KCS 发给 BMC。

单文件 C 程序（`pcie-topo.c`），无第三方库依赖。

## 目录结构

```
pcie-topo.c        主程序（收集 + 序列化 + IPMI 发送）
Makefile           
pcie-topo.service  systemd unit
pcie-topo.spec     RPM 打包脚本
```

## 构建

### 交叉构建（给 SG2042 的 RISC-V 目标机）

安装交叉工具链 `sudo apt install gcc-riscv64-linux-gnu`。

```sh
make cross  # 编出 build-riscv64/pcie-topo（riscv64-linux-gnu-gcc 静态链接）
```

### RPM 打包

```sh
rpmbuild -bb --target riscv64 --define "_sourcedir $(pwd)" --define "_rpmdir $(pwd)/out" pcie-topo.spec
```

## 安装
```sh
rpm -ivh pcie-topo-0.1.0-1.riscv64.rpm
```

## 运行

```sh
# 每 5 秒收集一次并发给 BMC，失败不退出、日志节流
./pcie-topo
```

守护模式默认每 5 秒上报一轮（装包后 systemd 自动 enable）。
