# tcp_elastic_fec

**`tcp_elastic_fec`** 是一个面向 Linux 内核的树外（out-of-tree）可动态加载 TCP 拥塞控制与单端前向纠错模块（注册拥塞控制算法名称：`elastic_fec`）。

它无需任何用户态代理协同，也不要求对端修改协议栈，即可在**每一个 TCP 连接独立粒度**上自动感知链路带宽、真实线损、排队膨胀、ECN 拥塞标记、限速器（Policer）反噬与数据包乱序，并结合 **D-SACK 闭环守恒** 与 **时间分集 Repetition-FEC**，在保持标准公网兼容性与低排队延迟的同时，显著提升高丢包/弱网环境下的吞吐与交互尾延迟。

---

## 核心亮点

- **零配置、零写死参数**：不硬编码任何带宽上限或链路速率，冷启动由无量纲关系 `init_cwnd * MSS / RTT` 推导，自动适配从 `1ms 10Gbps LAN` 到 `250ms 卫星链路` 的全谱系网络。
- **零用户态协同、纯单端标准 TCP**：对端可以是任意未修改的 Linux / Windows / macOS / iOS / Android 客户端，100% 兼容 RFC 标准 TCP 与 SACK/D-SACK。
- **按连接完全隔离**：每个 TCP 连接拥有独立状态机（精确 `100 字节`，零堆分配，直接内嵌于 `inet_connection_sock.icsk_ca_priv`），同一台主机可同时服务 0% 丢包内网与 50%+ 丢包弱网客户端而互不干扰。
- **时间分集单端 Repetition-FEC**：针对延迟敏感报文（队头重传 HoL、建连初期、稀疏交互小包、真实交互尾包/FIN 及限速保护的 `SYN-ACK`），按闭式二项方程 $p^{1+r} \le \varepsilon$ 计算最优冗余副本数，并通过 `sch_fq` Earliest Departure Time (EDT) 非均匀几何间隔（`+0.75·dt`、`+2.5·dt`）分散发送，穿透相关突发丢包。
- **抗误判、低膨胀、公平共存**：
  - 区分外生随机丢包、浅缓冲限速器反噬、深缓冲队列膨胀、ECN 标记与 ECMP 重排伪丢包；
  - 干净链路自动退化为零冗余发包（`dups = 0`），不浪费一字节流量；
  - 支持 FQ-CoDel / CAKE 等 ECN AQM 零丢包调速，并与 CUBIC / BBR 公平共存。
- **100% 安全热插拔**：支持在线 `insmod` / `rmmod`，无需重启或修改内核源码树。

---

## 内核兼容性矩阵

`tcp_elastic_fec` 通过 `Kbuild` 自动探测目标内核头文件特征（而非仅依赖脆弱的 `LINUX_VERSION_CODE` 宏），同时兼容**主线内核**、**发行版 LTS 反向移植内核**以及**带 BBRv3 补丁的内核树**（如 XanMod / CachyOS）。

| Linux 内核版本 | 编译与运行状态 | 关键特性支持说明 |
| :--- | :--- | :--- |
| **6.10 – 7.0+**（主线 / 发行版） | 完全支持 | 4 参数 `cong_control`、`SKB_CLOCK_MONOTONIC` EDT、`rs->delivered_ce`、`min_tso_segs` |
| **6.6 – 6.18+（BBRv3 补丁树）** | 完全支持 | 自动识别 `.tso_segs` + `tcp_tso_autosize` 与扩展 `tcp_bbr_info` 诊断字段 |
| **6.1 – 6.9 LTS / 稳定版** | 完全支持 | 自动识别 `skb_set_delivery_time` 的 `bool` / `SKB_CLOCK_MONOTONIC` 签名（含 6.6.90+ 反向移植） |
| **5.4 – 5.15 LTS** | 完全支持 | 直接设置 `skb->tstamp` 供 `sch_fq` EDT 调度；ECN 自动回退至 `tp->delivered_ce` 增量追踪 |
| **4.19 LTS**（最低支持版本） | 支持（受限） | 完整支持拥塞控制、D-SACK 守恒、ECN 与 Repetition-FEC；因 `sch_fq` EDT 在 Linux 4.20 引入，4.19 上冗余副本无时间间隔展开（推荐 5.4+） |
| **< 4.19**（如 4.9 / 4.14） | 不支持 | 缺少 `tp->dsack_dups`、`tp->reord_seen`、`tp->tcp_mstamp`、`tp->delivered_ce` 等核心内核遥测，编译期明确报错退出 |

> **队列调度器建议**：时间分集 Repetition-FEC 依赖内核按 EDT 时间戳延迟发包，强烈建议在出口网卡上启用 **`fq`**（`tc qdisc replace dev <iface> root fq`）。若未启用 `fq`，拥塞控制主体仍正常工作，但副本时间分散效果会退化。

---

## 快速上手（用户指南）

### 1. 环境准备

确保已安装当前运行内核对应的头文件和构建工具：

```bash
# Debian / Ubuntu
sudo apt update && sudo apt install -y build-essential linux-headers-$(uname -r)

# RHEL / Rocky / Fedora
sudo dnf install -y kernel-devel-$(uname -r) gcc make
```

若目标内核使用 Clang/LLVM 编译（`CONFIG_CC_IS_CLANG=y`），本项目的 `Makefile` 会自动检测并启用 `LLVM=1`（需安装 `clang` / `lld`）。

### 2. 编译与热加载

```bash
# 默认针对当前运行内核编译
make

# 或显式指定内核构建目录 / 工具链
make KDIR=/lib/modules/$(uname -r)/build
make KDIR=/path/to/kernel/build LLVM=1

# 动态加载（无需重启）
sudo insmod ./tcp_elastic_fec.ko

# 查看加载状态与可用算法
make status
```

加载成功后，`sysctl net.ipv4.tcp_available_congestion_control` 中会出现 `elastic_fec`。

### 3. 启用方式

**方式 A：按应用/单连接灰度启用（推荐先行验证）**

无需改动全局默认算法，应用程序在创建 socket 时设置 `TCP_CONGESTION` 即可：

```c
const char *cc = "elastic_fec";
setsockopt(fd, IPPROTO_TCP, TCP_CONGESTION, cc, strlen(cc));
```

**方式 B：设为系统默认 TCP 拥塞控制算法**

```bash
# 强烈建议同时开启 fq 队列以发挥 EDT 时间分集效果
sudo sysctl -w net.core.default_qdisc=fq
sudo sysctl -w net.ipv4.tcp_congestion_control=elastic_fec
```

### 4. 安装到系统 / DKMS 持久化

```bash
# 直接安装到当前内核模块目录
sudo make install

# 或注册至 DKMS（随系统内核升级自动重编）
sudo cp -r . /usr/src/tcp_elastic_fec-1.0.0
sudo dkms add -m tcp_elastic_fec -v 1.0.0
sudo dkms build -m tcp_elastic_fec -v 1.0.0
sudo dkms install -m tcp_elastic_fec -v 1.0.0
```

> 若系统开启了 Secure Boot / 模块签名强制校验（`CONFIG_MODULE_SIG_FORCE=y`），请在 `insmod` 前使用对应 MOK 或内核签名私钥对 `tcp_elastic_fec.ko` 签名。

### 5. 运行时观测与在线调参

模块默认参数已覆盖绝大多数网络场景，通常**无需手工调参**；所有参数支持运行时热修改（`/sys/module/tcp_elastic_fec/parameters/`）：

| 参数 | 默认值 | 取值范围 | 说明 |
| :--- | :--- | :--- | :--- |
| `dup_enable` | `1` | `0 / 1` | 自适应时间分集 Repetition-FEC 总开关 |
| `hint_enable` | `1` | `0 / 1` | 每前缀（IPv4 `/24`、IPv6 `/48`）120s 衰减先验缓存开关 |
| `max_dup_copies` | `2` | `0 .. 2` | 单个关键报文允许追加的最大时间分集副本数 |
| `min_ack_rate` | `35` | `25 .. 100` | 非保护态下丢包补偿对应的最小确认率下限（`35` ≈ 最高 `2.86×` 补偿；极高丢包若偏好极限大流可调低至 `25`） |
| `dup_delay_min_us` | `2000` | `200 .. 50000` | 按 RTT 缩放的 EDT 副本基础间隔下限（微秒） |
| `dup_delay_max_us` | `15000` | `200 .. 50000` | 按 RTT 缩放的 EDT 副本基础间隔上限（微秒） |
| `max_rate` | `0` | `0` 或 `>=16384` | 可选硬速率天花板（B/s，`0` 表示全自动无上限） |
| `stats` | 只读/写入清零 | 写入任意值清零 | 实时输出活跃连接数、主动/重传/SYN-ACK 副本数、限速保护、探测、反噬与 ECN 事件计数 |

```bash
# 查看实时统计计数器
cat /sys/module/tcp_elastic_fec/parameters/stats

# 清零统计计数器（不影响 active_flows）
echo 1 | sudo tee /sys/module/tcp_elastic_fec/parameters/stats

# 查看单个连接实时内部遥测（带宽、min_rtt、平滑线损、保护态等）
ss -tin state established | grep elastic_fec
```

### 6. 安全回滚与热卸载

```bash
# 1. 将全局默认算法切回原算法（例如 cubic 或 bbr）
sudo sysctl -w net.ipv4.tcp_congestion_control=cubic

# 2. 确认活跃连接计数归零后即可安全卸载
cat /sys/module/tcp_elastic_fec/parameters/stats   # 确认 active_flows=0
sudo rmmod tcp_elastic_fec
```

---

## 性能基准对比

所有对比均在相同软硬件条件下与传统固定速率 **Brutal**（高发包上限配置）及 **BBRv3** 同台实测，涵盖 **14 组隔离 `netns` 对抗性合成场景** 与 **3 类真实跨国公网路径**（均为服务端作为发送端向客户端下行发送）。

### 1. 14 组 `netns` 对抗性合成基准（`veth` + `sch_fq` + `ifb` + `tbf`/`netem`/`fq_codel`）

| 场景 | 网络工况 | Brutal | BBR (v3) | **`elastic_fec`** | 关键收益 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **R1** | 1ms 10G 干净内网 | 285.2M / 98.9% | 7873M / 99.8% | **9331M / 99.9% / dups=0** | 吞吐第一，零冗余开销 |
| **R2** | 20ms Wi-Fi 5% 丢包 80M | 74.6M / rtt 300ms / p95 142ms | 26.6M / rtt 20ms / p95 150ms | **72.6M / eff 93.8% / rtt 23ms / p95 24.4ms** | 2.7× BBR，延迟膨胀较 Brutal 降 13×，交互 p95 降 **83%** |
| **R3** | 80ms 深缓冲 30M 0% 丢包 | 23.6M / eff 30.4% / rtt 343ms | 27.2M / eff 98.0% / rtt 80.1ms | **27.7M / eff 94.6% / rtt 80.1ms / dups=0** | 吞吐反超 BBR，零排队膨胀、零冗余 |
| **R4** | 80ms 浅限速器 30M + 10% 外生丢包 | 25.9M / rtt 1491ms / p95 460ms | 7.5M / rtt 81ms / p95 270ms | **23.7M / rtt 112ms / p95 85.6ms** | 3.2× BBR，膨胀较 Brutal 降 13×，交互 p95 降 **81%** |
| **R5** | 100ms 25% Gilbert 相关突发丢包 | 116.2M / p95 432ms / max 822ms | 6.7M / p95 496ms / max 714ms | **81.5M / rtt 99.4ms / p95 105.1ms** | 12.1× BBR，交互 p95 压至 **1.05× RTT**（降 76%–79%） |
| **R6** | 250ms 卫星 15% 丢包 40M | 16.3M / rtt 980ms / p95 777ms | 1.9M / rtt 254ms / p95 863ms | **14.4M / rtt 255ms / p95 264.3ms** | 7.5× BBR，膨胀低 3.8×，交互 p95 降 **66%–69%** |
| **R7** | 0% 正向 + 30% 反向 ACK 丢包 | 66.1M / eff 86.4% / rtt 289ms | 69.3M / eff 99.3% / rtt 82.3ms | **69.6M / eff 97.7% / rtt 82.3ms** | 吞吐第一，反向丢包不触发虚假前向冗余 |
| **R8** | 0% 丢包 + 25% 强 ECMP 重排（3 轮） | 20.5–50.6M / eff 28% / rtt 124–564ms | 2.5–5.7M / rtt 78–83ms | **21.3–25.4M / eff 59.2% / rtt 85–87ms** | 4–9× BBR，较 Brutal 效率翻倍且 RTT 减半 |
| **R8b** | 10% 真丢包 + 25% 强重排混合 | 50.0M / rtt 356ms / max 274ms | 2.4M / rtt 77ms / max 453ms | **45.6M / rtt 113ms / p95 89.6ms / max 90.7ms** | 19.3× BBR，30 次交互请求**零卡顿** |
| **R9** | 4 流错峰公平（60M + 5% 丢包） | — | sum 52.1M / Jain 0.891 | **sum 70.9–73.7M / Jain 0.77–0.90** | 总吞吐高出 BBR 25%–41%，空闲带宽回收迅速 |
| **R10** | 跨协议共存（60M 深缓冲 0% 丢包） | — | — | **vs CUBIC: 34.6M/21.5M (Jain 0.948)** | 与 CUBIC 高度公平，零饿死、零冗余 |
| **R11** | 动态阶跃 60M→15M→60M（5% 丢包） | eff 63.9%，降速跌至 3.8M | eff 92.7%，升速卡死在 8–11M | **eff 93.3%，稳定跟踪 55M→18M→55M** | 兼顾最高线效率与容量回升跟踪 |
| **R12** | ECN AQM `fq_codel`（30M 0% 丢包） | 22.8M / ret 23787 / rtt 492ms | 27.1M / ret 0 / rtt 80.1ms | **25.7M / eff 96.6–97.3% / ret 0 / dups=0** | 完整零丢包 ECN 响应 |
| **R13** | 同 `/24` 从 20% 正向切至 0%正+30%反 | — | — | **首流 62.5M → 次流 72.2M / eff 98.8% / ret 0** | 过时高丢包缓存快速自动收敛清除 |

### 2. 三类真实跨国公网链路实测（服务端下行发送）

| 链路类别 | 负载类型 | Brutal | BBR (v3) | **`elastic_fec`** |
| :--- | :--- | :--- | :--- | :--- |
| **Path A：干净跨国专线**<br>（0% 丢包，~99ms RTT） | 大流吞吐 (12s) | 267.86 Mbps (`71k` NIC pkts) | 224.30 Mbps (`14k` pkts) | **270.21 Mbps**（`14.4k` pkts 省 4.9× 发包，`dups=0`） |
| | 并发大流 + 交互 | 266.98M / 交互 p99 107.7ms | 216.36M / 交互 p99 106.2ms | **268.86M / 交互 max 98.9ms**（`dups=0`） |
| **Path B：高丢包跨国机房链路**<br>（~27% ICMP / ~34% TCP 丢包，~101ms RTT） | 大流吞吐 (12s) | 31.61 Mbps (rtt 113.7ms) | 0.24 Mbps（失速） | **31.29 Mbps**（自动测速，**130× BBR**，rtt 108.1ms） |
| | 交互小包 (45 RPC) | avg 200.2 / **p90 407.9ms** / 卡顿>400ms: **5** | avg 226.2 / **p90 546.2ms** / 卡顿: **9** | **avg 128.9 / p90 115.8ms (-72%) / 卡顿>400ms: 0** |
| | 短流 (4KB × 25) | ok 24/25 / **p50 423.1ms** | ok 24/25 / **p50 846.1ms** | **ok 25/25 (100%) / p50 245.9ms (-42% / -71%)** |
| | 并发大流 + 交互 | 33.06M / p90 464.4ms / 卡顿: 7 | 0.37M / p90 470.1ms / 卡顿: 5 | **36.51M (+10.4%) / p90 306.6ms / 卡顿: 2 (-71%)** |
| **Path C：极端丢包跨国末梢链路**<br>（~47% ICMP / ~60–76% TCP 丢包，~122ms RTT） | 交互小包 (45 RPC) | avg 258.9 / **p90 600.0ms** / 卡顿>400ms: **10** | avg 226.1 / **p90 551.7ms** / 卡顿: **7** | **avg 148.1 / p90 143.9ms (-76%) / 卡顿>400ms: 2 (-80%)** |
| | 短流 (4KB × 25) | **p50 1035.6** / avg 1692.5ms | p50 800.7 / avg 1107.8ms | **p50 535.4 (-48%) / avg 980.3ms (-42%)** |
| | 并发大流 + 交互 | 0.80M (线发 7.20MB) / **p90 599.2 / max 822.5ms / 卡顿: 15/9** | 0.02M / p90 591.8ms / 卡顿: 11/5 | 0.43M (线发 3.37MB 省 53%，**21.5× BBR**) / **p90 136.6 / max 137.9ms (-83%) / 卡顿: 0/0** |

---

## 开发者技术架构与技术栈

### 技术栈与内核集成点

- **语言与构建**：C（GNU11 内核标准）、Kbuild 头文件特征自探、GCC / Clang(LLVM) 双工具链自适应、DKMS 支持。
- **Linux 内核子系统**：
  - `tcp_congestion_ops`（`cong_control` / `tso_segs` 或 `min_tso_segs` / `get_info` / `init` / `release`）
  - `Netfilter`（`NF_INET_POST_ROUTING`、`NF_IP_PRI_LAST` / `NF_IP6_PRI_LAST`、`pernet_operations` 多网络命名空间隔离）
  - `sch_fq` Earliest Departure Time (EDT) 孤儿桶调度（`skb_copy` + `skb_dst_force` + `nf_reset_ct` + `state->okfn(net, NULL, dup)`）
  - `inet_diag`（`INET_DIAG_BBRINFO` 结构兼容 `ss -tin` 观测）与 `sysfs` 参数回调

### 数据通路与状态机总览

```text
                    +-------------------------------------------+
                    |        TCP ACK / SACK / D-SACK / ECN      |
                    +---------------------+---------------------+
                                          |
                                          v
                    +-------------------------------------------+
                    |           efec_main (cong_control)        |
                    |  - Committed Retrans (R) vs D-SACK (S)    |
                    |  - Little's Law 1-RTT Pipeline Lag        |
                    |  - Delivery-Rate 2-Epoch Max Filter       |
                    |  - 3-Sigma Standing Queue & ECN-CE Track  |
                    +---------------------+---------------------+
                                          |
           +------------------------------+------------------------------+
           v                                                             v
+-------------------------+                               +-----------------------------+
|  Elastic State Machine  |                               |    16-Stripe Prefix Cache   |
|  STARTUP -> DRAIN ->    |                               |  IPv4 /24 & IPv6 /48 (120s) |
|  CRUISE <-> PROBE       |                               |  Decaying Loss / BW / RTT   |
|         \-> GUARD       |                               +--------------+--------------+
+------------+------------+                                              |
             | sets sk_pacing_rate & snd_cwnd                            | SYN-ACK & cold-start prior
             v                                                           v
+---------------------------------------------------------------------------------------+
|                       NF_INET_POST_ROUTING (efec_nf_out)                              |
|  Classify: HoL Retrans / Early Flow / Thin-Sparse / True Interactive Tail / SYN-ACK  |
|  Binomial Solver: min r in {0,1,2} s.t. p^(1+r) <= eps                                |
|  Inject Copies: skb_copy -> skb_dst_force -> nf_reset_ct -> Geometric EDT (+0.75/+2.5)|
|                 -> state->okfn(net, NULL, dup) -> sch_fq orphan bucket (sk == NULL)   |
+---------------------------------------------------------------------------------------+
```

### 七大核心数学/物理模型

1. **精确承诺重传–D-SACK 守恒方程 + Little's Law 管道补偿**：
   - 使用承诺重传增量 $R$（即 `tp->total_retrans` 增量）替代投机性 `TCPCB_LOST` 标记（后者在乱序晚到未重传时会被 RACK 静默清除而不产生 D-SACK）。
   - 设 3 秒滑窗内承诺重传 $R$、NF 副本 $D$、收到 D-SACK 数 $S$：
     - 当 $S > D$ 时，扣除伪重传及其在途 1-RTT 回程滞后 $L_{\text{in-flight}} = \min\left(\frac{(S - D) \cdot \text{srtt}}{T_{\text{win}}}, \frac{S - D}{2}\right)$；
     - 当 $D > S$ 时，通过未确认副本反推 FEC 之前的真实线损；并在满足统计显著性（滑窗 `acked >= 40` 或全连接 `delivered >= 40 && total_retrans == 0`，覆盖 $\ge 4$ 个 `1-in-10` 非冗余哨兵包）且零重传时将推断权重衰减至 `0.125×`，打破反向 ACK 丢包造成的假正向丢包正反馈。
2. **无量纲冷启动**：`init_bw = max(snd_cwnd, 10) * MSS / RTT`，全程无任何链路速率硬编码。
3. **弹性探测、限速器反噬保护与公平退让**：
   - `EFEC_STARTUP`（`2.0×`）跟踪有效发送窗口 `min(snd_cwnd, snd_wnd/mss)` 与接收窗增长；
   - `EFEC_PROBE`（`+25%`）检验边际有效吞吐效率 $\eta = (\rho - 1)/0.25$ 与理论限速器超额丢包增量 $\Delta p_{\text{theory}} = 0.20(1-p_0)$（要求真实丢包 `>= 3%` 才可触发 `EFEC_GUARD`）；
   - `EFEC_CRUISE`（`1.00×`）在 ECN-CE 出现时平滑降速（`1.00× → 0.85×`），并在持续 3-sigma 队列膨胀叠加真实丢包时退让 `0.85×`。
4. **连续排队驻留 CWND 增益**：

   $$
   G_{\text{cwnd}} = \mathrm{clamp}\left(2.0 + 0.5 \cdot \frac{p}{1 - p}, 2.0, 4.5\right)
   $$

5. **连续突发丢包 TSO 分片**：在支持 `.tso_segs` 的内核上约束单次突发期望丢包 $N \cdot p \le 0.3$（受限速保护时上限 `<= 2 MSS`，早期/稀疏高丢包流 `1 MSS`）；在主线内核上通过 `.min_tso_segs` 允许 1-MSS 细粒度发包。
6. **闭式二项 Repetition-FEC 求解器**：对不同优先级报文给定目标单跳残余失败率 $\varepsilon$（HoL/早期/稀疏 `4%`，真实交互尾包/FIN/SYN-ACK `8%`，非 HoL 大流重传 `22%`），零浮点开销求解最小 $r \in \lbrace 0, 1, 2 \rbrace$ 满足 $p^{1+r} \le \varepsilon$。
7. **非均匀几何 EDT 时间分集与并发安全**：
   - `k = 1` 偏移 `+0.75·dt`（快恢复随机丢包），`k = 2` 偏移 `+2.5·dt`（拉宽时间跨度穿透突发丢包），且严格受 `srtt / 3` 上限约束并对非法非单调 `skb->tstamp` 设有 1 秒视界护栏；
   - 副本 `dup->sk == NULL`，落入 `sch_fq` 1024 个孤儿哈希桶独立调度，不干扰原连接 `sk_wmem_alloc` 与原流 Pacing，也不持有任何指向模块代码/数据的指针，结合 `unregister_pernet_subsys` + `synchronize_net()` 确保 `rmmod` 绝对安全。

### 内存布局与热路径约束

- `struct efec` 总计 **100 字节**（主线 `ICSK_CA_PRIV_SIZE = 104` 字节，编译期 `BUILD_BUG_ON` 强校验）：
  - 带宽字段以 `64 B/s`（`>> 6`）定点存储为 `u32`，覆盖 `512 bps – 2.19 Tbps`；
  - 3 秒守恒滑窗 `efec_slot[3]` 共 `36` 字节，每槽 `12` 字节；
  - 前缀缓存采用 `256` 桶 × `16` 分片自旋锁（`EFEC_LOCK_STRIPES = 16`），每连接仅每 4 秒及断连时同步一次。

### 工程演进中经 A/B 实测否决的反例（供开发者参考）

- **BBRv3 式 `extra_acked` CWND 垫片**：在浅缓冲限速器（R4）与反向丢包（R7）下反而引起排队膨胀与额外重传，已移除（本算法 `cwnd_gain >= 2.0` 已足以吸收 ACK 聚合）。
- **`rwnd_limited` 时跳过 `PROBE`**：高丢包 SACK 空洞下会锁死对端 `rcvbuf` 自动扩窗导致吞吐腰斩，已移除。
- **无条件 Drain 后重锚 `min_rtt`**：多流或与 CUBIC 共存时会误将排队 RTT 写入 `min_rtt` 导致公平性崩塌；现严格限定仅在双峰 ECMP 重排（`reord_seen > 16 && min_rtt < 0.65 * srtt && ce_pct < 5%`）时触发。

---

## 仓库目录结构

```text
.
├── tcp_elastic_fec.c   # 内核模块完整源码（拥塞控制 + Netfilter Repetition-FEC + sysfs）
├── Kbuild              # Kbuild 规则与跨内核版本头文件特征自动探测
├── Makefile            # 树外构建脚本（自动识别 GCC / Clang 内核）
├── dkms.conf           # DKMS 自动化安装配置
├── .gitignore
├── LICENSE             # GPL-2.0
└── README.md           # 用户与开发者文档
```

---

## 许可证

本项目遵循 **GNU General Public License v2.0 (GPL-2.0)** 协议发布，与 Linux 内核保持一致。
