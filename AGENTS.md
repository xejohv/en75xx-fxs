# AGENTS.md — 给接手的 AI / 人类读者

这个文件是本仓库的**交接文档**。任何人（或任何 AI）clone 下来，先读这里，再动手。
目标只有一个：把 H3C HM2004-DU（Airoha AN7581）板载 RJ11 的 FXS 打通。

---

## 1. 一句话状态

用户态（H.248 网关、自检工具）已完成并编译通过；内核侧驱动已写、未在目标板编译过；
**卡在 M0：chip_scu `0x1fa201c4` 访问会锁死整机**，AFE/PCM 因此无法启动，SLIC 也就无法探测。

接手时不要假设“驱动写完就能跑”。顺序是硬的：**chip_scu → AFE → SLIC → 协议栈**。

---

## 2. 硬件事实（已在真机验证，不要重新猜）

| 项 | 结论 | 证据强度 |
|---|---|---|
| 板载 FXS 芯片 | Intel/MaxLinear **PEF31001**（DuSLIC-XC1/DXC101），QFN-48，丝印 `SLLUQ` | 强（丝印 + 原厂 `TCSUPPORT_VOIP_SLIC_PEF31001=y` + `slic3_intel.ko` 反汇编） |
| 控制总线 | **CSI**（SPI 变体）：`0x7E` 写 / `0xBE` 读，2.5 MHz、mode 3、字节间 15 µs | 强 |
| 复位 | **GPIO 主动拉低**，原厂 `SPI_Reset` 直接写 GPIO + msleep，**不走 SCU 复位位** | 强 |
| AFE | `0x1fbd0000` 是音频前端；DTS 里另有 `afe@1fbe2200`；PCM/CSI 串行口在 `0x1fbd1000` | 强 |
| 时隙 | 原厂 16 项时隙表，CH0 tx_ts=2 / rx_ts=1（见 `kmod/afe-an7581.h`） | 强 |
| 语音用户态 | 原厂固件有 `voice-apply`、`/etc/config/onu-voice`、LuCI 页；**源码不在公开仓库** | 强 |
| 接口契约 | `/dev/en75xx-fxs0`、`PCM0`、`EN75XX/0`（写死在原厂配置注释里） | 强 |

### 致命地址（读一次就软锁死，只能断电）

```
0x1fa201c4   chip_scu SPI_CLK_DIV_SEL   ← 本次卡点
0x1fa20834   chip_scu RST_CTRL1
0x1fb00094   scuclk
0x1fbd1010   ZSI/CSI port0
0x1fbd0000   AFE
```

安全可读：`0x1fbf0000`（UART1）、`0x1fa20000..0x1fa2003c`（chip_scu 前 0x40）。

### 原厂 AFE 初始化序列（`an7581-pcm.ko` 反汇编还原）

```
1) 读 HIR/mode: 0x0a/0x0c -> 0x214 ; 0x0e..0x10 -> 0x218 ; else -EINVAL
2) update_bits(0x214|0x218, mask 0x3f3300, val 0x3f1200)
3) update_bits(0x1d0, mask 0x000c0000, val 0x000c0000)
4) update_bits(0x1c4, mask 0x00010000, val 0x00010000)   ← 读一下就挂
5) 16 项时隙表，逐项写两个副本
6) base[0x04]=base[0x14]=0x10301020
7) base[0xac]=1
8) base[0x00]=0xf1051306, usleep 1~2ms
9) base[0x00]=0xf5071306, usleep 1~2ms
10) 回读 base[0x00] 校验
```

---

## 3. 代码地图

```
kmod/en75xx-fxs.c        驱动主体：字符设备 / AFE 启动 / SLIC 状态机 / hook 轮询 / 音调
kmod/en75xx_fxs_uapi.h   ABI（与 rtl9617c-fxs 的 /dev/fxs0 完全一致，勿改编号）
kmod/afe-an7581.h        AFE 寄存器 + 时隙表 + afe_configure/start/stop
kmod/dxs-pef31001.h      PEF31001 后端（SPI 帧、mailbox、固件/BBD、校准、PCM 配置）
dts/an7581-fxs.dtsi      DTS 片段，默认 status="disabled"
h248/                    H.248/MEGACO 网关（原样端口，只改设备路径与 UCI 名）
tools/fxs-selftest.c     ABI 自检：status / tone / loop / record / play
tools/serial_capture.ps1 Windows 串口抓日志（U-Boot 阶段用）
docs/uboot-probe-checklist.md  M0 探测清单（含 md 命令、判定表、断电流程）
```

## 4. 构建与验证

用户态（本机可验证，已验证通过）：

```sh
gcc -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -pthread \
    h248/src/fxs-h248d.c h248/src/megaco.c h248/src/dtmf.c h248/src/g711.c \
    -lm -o fxs-h248d

gcc -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror \
    tools/fxs-selftest.c -o fxs-selftest
```

内核模块（需目标树，**尚未编译验证**）：

```sh
make -C <linux-dir> M=$PWD/kmod ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules
# PonWrt 6.18 自编内核常见坑：KBUILD_MODPOST_WARN=1，struct module 尺寸用 patch_modsize.py
```

## 5. 上机顺序与判据

| 步骤 | 操作 | 通过判据 |
|---|---|---|
| M0 | `insmod en75xx-fxs.ko`（默认 `afe_enable=0`） | `/dev/en75xx-fxs0` 出现；stats 里 `pcm_ready=0 slic_ready=0`；反复 rmmod/insmod 不挂 |
| M0' | 按 `docs/uboot-probe-checklist.md` 在 U-Boot 里读 `0x1fa201c4` | 得到 A/B/C 三类结论之一 |
| M1 | `insmod ... afe_enable=1` | `pcm_ready=1`；`fxs-selftest record` 不是全 0 |
| M2 | 同上，等 SLIC probe | `dmesg` 出现 `PEF31001 ready (RCN ... PCN ...)` |
| M3 | `fxs-selftest status/tone/loop` | 摘机变 off-hook；能听到 450 Hz；`loop` PASS |
| M4 | `uci` 配 MGC 后 `/etc/init.d/en75xx-fxs-h248 restart` | MGC 注册成功，能通话 |

## 6. 硬性约定（改代码前必须遵守）

1. **ABI 不许改**：ioctl 编号、`S16_LE` 8 kHz 全双工语义、`/dev/en75xx-fxs0` 名字。
   改了 `fxs-h248d` 和所有第三方用户态就全废。
2. **`afe_enable` 默认必须是 0**：这是唯一能让人安全 insmod 的开关。
3. **不要写 `0x834`**：位极性未知，同 bank 有别的模块。
4. **不要为了“先跑起来”去裸写 `0x1c4`**：这条路径已经让板子挂过多次。
5. **`scu_unlock` 只作为“最后手段”保留**，正常解法是把 `0x1c4` 的访问换成 clk 框架的
   `clk_prepare_enable("slic"/"spi")`。
6. 所有 SPI 访问放在 `spi_lock` 里，所有 PCM FIFO 访问放在 `pcm_lock` 里。

## 7. 已知未验证 / 待办（按优先级）

1. **chip_scu 根因**：clk 驱动缺 `slic`/`spi` gate，还是需要 ATF 代劳 —— 见 docs/uboot-probe-checklist.md。
2. **AFE 缓冲区同步**：现在按 20 ms 整块刷新，没用 `AFE_IRQ0_CON0/IRQ_STS` 做半缓冲，会漂几毫秒。
3. **SPI 控制器归属**：DTS 暂挂 `&spi1`，需按原理图确认（Flash 占了主控制器）。
4. **复位 GPIO 编号**：DTS 里是占位 `&gpio0 0`。
5. **AC 阻抗**：`SET_AC_PROFILE` 目前只重载内置 R600 表，国标 200+680||100nF 曲线未接。
6. **CLIP 来电显示**：未实现 FSK/DTMF 生成，话机屏幕不会显号。
7. **ALSA 声卡**：未做（非必需，`/dev/en75xx-fxs0` 已够 Asterisk/PJSIP 用）。

## 8. 环境限制（接手者须知）

当前操作者只有 **TTL 串口 / 万用表 / 电烙铁 / 一部 HCD6238P/TSDL 模拟话机**，没有示波器。
因此验证策略是：

- 用“能读到 chip ID”代替测 PCLK（DuSLIC 由 PCLK 驱动，读到即证时钟通）；
- 用 `fxs-selftest loop` 的比特级自环代替眼图；
- 用耳朵听 450 Hz 拨号音代替频谱仪；
- 用万用表测摘挂机电压（挂机 ~48 V、摘机 ~8 V）代替电流探头。

**不要建议“买个示波器”作为前置条件**，也不要把实验设计成必须看波形才能判断。

## 9. 上游与许可

- `kmod/dxs-pef31001.h`、`h248/` 源自 [crysister/rtl9617c-fxs](https://github.com/crysister/rtl9617c-fxs)（GPL-2.0），
  保留了原始协议头，改动仅在上下文结构体名与设备路径。
- 硬件事实与 AFE 序列来自 [LazuliKao/ponwrt](https://github.com/LazuliKao/ponwrt) PR #3 的 `pots/docs`
  （作者 xejohv）以及 [LazuliKao/openwrt-fttr](https://github.com/LazuliKao/openwrt-fttr) issue #15。
- 本仓库整体 GPL-2.0-only，见 LICENSE。

## 10. 仓库与跨机接续

- 权威版本：<https://github.com/xejohv/en75xx-fxs>（Public，main 分支）。
- 换电脑后恢复全部前期工作，不需要任何凭据（仓库公开）：

```sh
git clone https://github.com/xejohv/en75xx-fxs.git
cd en75xx-fxs
```

- 回推需要写权限，两种方式任选：
  1. SSH：`ssh-keygen -t ed25519 -C "en75xx-fxs@<机器名>"`，公钥加到
     <https://github.com/settings/keys>，再 `git remote set-url origin git@github.com:xejohv/en75xx-fxs.git`；
  2. PAT：`git remote set-url origin https://<token>@github.com/xejohv/en75xx-fxs.git`（用完即撤销）。
- 交给任意 AI 接续时，先把 `docs/handoff-prompt.md` 整段贴给它，再让它读本文件；两处合起来就是完整上下文。
