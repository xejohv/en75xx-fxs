# en75xx-fxs — HM2004-DU（AN7581）板载 FXS 打通工程

目标：让 H3C HM2004-DU 的 RJ11（PEF31001 SLIC）在 PonWrt / OpenWrt 上出 FXS，
用模拟话机直接注册到运营商 IMS（H.248）或自由软交换（SIP）。

这份代码补的就是原厂 26.12.12 固件里空着的那一层：

```
LuCI 语音页 / uci onu-voice     原厂已有
voice-apply 网络承载            原厂已有
────────────────────────────────────────
/en75xx-fxs0 字符设备           ← 本项目
AFE PCM 时隙 + PEF31001 控制    ← 本项目
SIP/H.248 协议栈               ← 本项目（H.248 端口）
```

## 关于 chip_scu / AFE：是，绕不过去

顺序是死的，不能并行：

1. **chip_scu（`0x1fa201c4`）必须先解决。** 现在读一次就软锁死整机，而原厂 `an7581-pcm.ko` 的
   前导正是 `0x214/0x218 → 0x1d0 → 0x1c4`。驱动里把这段放在 `scu_unlock` 后面、默认关闭，
   并且优先走 clk 框架（`clk_get("slic"/"spi")`），就是逼你自己走正路，而不是照抄写序把板子挂死。
2. **AFE（`0x1fbd0000`）必须跑起来。** PEF31001 板上没有晶振，PCLK/FSYNC 全部来自 AFE，
   `dxs_hw_reset()` 之后如果没时钟，SPI 探测一定失败。所以 `afe_enable=0` 时驱动连 SLIC 都不 probe。

换句话说：**先 M0（chip_scu/时钟），再 M1（AFE），最后才有 SLIC 和语音。**

## 目录

```
en75xx-fxs/
├── Makefile                 OpenWrt 包（kmod-en75xx-fxs + en75xx-fxs-h248）
├── kmod/
│   ├── en75xx-fxs.c         驱动主体：字符设备 + AFE + SLIC 状态机
│   ├── en75xx_fxs_uapi.h    ABI（与 rtl9617c-fxs 的 /dev/fxs0 完全一致）
│   ├── afe-an7581.h         AFE 寄存器 + 原厂 16 项时隙表
│   ├── dxs-pef31001.h       PEF31001（DuSLIC-XS）后端，移植自 rtl9617c-fxs
│   └── Makefile             kbuild
├── dts/an7581-fxs.dtsi      DTS 片段（默认 disabled）
├── h248/                    H.248/MEGACO 网关（端口版，仅改设备路径与 UCI 名）
├── tools/fxs-selftest.c     ABI 自检：status / tone / loop / record / play
└── files/en75xx-fxs.conf    模块参数默认值
```

## ABI：一个字节都没改

`/dev/en75xx-fxs0` 用的就是 `rtl9617c-fxs` 的那套：

- `read()/write()`：8 kHz、`S16_LE`、单声道全双工 PCM
- `FXS_IOC_GET_HOOK`(1) / `SET_STATE`(2) / `SET_RING`(3) / `SET_TONE`(4) / `SET_LOOPBACK`(5) / `SET_AC_PROFILE`(6)

所以 `fxs-h248d` 只改了 `FXS_DEFAULT_DEV` 一行（`/dev/en75xx-fxs0`）和 UCI 命名空间
（`en75xx_fxs_h248`），协议栈、G.711、DTMF、主备 MGC 逻辑原样不动。移植过来的 daemon
已在本机用 `gcc -Werror` 编译通过，79 KB。

## 编译

用户态（本机就能验证）：

```sh
gcc -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -pthread \
    h248/src/fxs-h248d.c h248/src/megaco.c h248/src/dtmf.c h248/src/g711.c \
    -lm -o fxs-h248d
```

内核模块（要在目标树里编，宿主机编不出来）：

```sh
# 在 PonWrt 主树中
cp -r en75xx-fxs package/kernel/
make package/kernel/en75xx-fxs/compile V=s
```

单独编也可以：

```sh
make -C <linux-dir> M=$PWD/kmod ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules
```

注意 PonWrt 6.18.60 是自编内核，`modules_prepare` 之外还有 struct module 尺寸校验，
必要时用 `KBUILD_MODPOST_WARN=1`，以及社区那个 `patch_modsize.py` 修 vermagic/size。

## 上机顺序（每一步都有判据）

**M0 — chip_scu 安全访问（不做完别往下走）**

```sh
insmod en75xx-fxs.ko                # 默认 afe_enable=0
ls -l /dev/en75xx-fxs0              # 设备节点必须出现
cat /sys/class/en75xx-fxs0/stats    # pcm_ready=0 slic_ready=0，这是预期
```

判据：反复 `rmmod/insmod` 不挂，`dmesg` 里只有 “AFE disabled (afe_enable=0)”。
然后去解决 `0x1c4`：改 clk、试 uncached 别名、或 U-Boot 里读，三条路任选一条走通。

**M1 — AFE / PCM0**

```sh
insmod en75xx-fxs.ko afe_enable=1
cat /sys/class/en75xx-fxs0/stats    # pcm_ready=1
./fxs-selftest /dev/en75xx-fxs0 record /tmp/a.raw 1000   # 应能看到非零采样
```

判据：`pcm_ready=1`，record 出来的不是全 0。全 0 说明时隙和 PEF31001 的
`dxs_pcm_ch_enable(ch0, tx=2, rx=1)` 没对上，回到 `afe-an7581.h` 核对 slot 表。

**M2 — SLIC 探测**

```sh
insmod en75xx-fxs.ko afe_enable=1
dmesg | grep -i pef                 # "PEF31001 ready (RCN ... PCN ... FW ...)"
cat /sys/class/en75xx-fxs0/chip     # PEF31001
```

判据：读到 RCN/PCN。读不到就贴 `dmesg` 里那行 `reg0x06=... rx=...`，那是 SPI 时序/片选/复位脚的问题。

**M3 — 话机**

```sh
./fxs-selftest /dev/en75xx-fxs0 status          # 摘机 -> off-hook
./fxs-selftest /dev/en75xx-fxs0 tone dial 3000  # 听 450 Hz 拨号音
./fxs-selftest /dev/en75xx-fxs0 loop 1000       # PASS = 音频通路比特级正常
```

**M4 — 语音网关**

```sh
uci set en75xx_fxs_h248.main.interface='voip'    # 或 pon0.43
uci set en75xx_fxs_h248.main.mgc_ip='10.x.x.x'
uci set en75xx_fxs_h248.main.term_id='USER0010100'
uci set en75xx_fxs_h248.main.enabled='1'
uci commit en75xx_fxs_h248 && /etc/init.d/en75xx-fxs-h248 restart
logread -f | grep fxs-h248d
```

## 还没验证的部分（照实说）

1. **AFE 的缓冲区语义**：`DL1_BASE/END` 按 RFC 是 DRAM 地址，驱动按“20 ms 整块刷新”实现，
   没有用 IRQ0 做半缓冲同步，长时间跑会有几毫秒漂移。
2. **SPI 控制器归属**：DTS 里挂的是 `&spi1`，实际这块板 SLIC 挂哪条 SPI 要看原理图；
   PonWrt 里 SPI Flash 占着主控制器，`0x1c4` 的 `spi` 分频也印证了这一点。
3. **复位 GPIO 编号**：DTS 写的是占位 `&gpio0 0`，必须按板子改。
4. **AC 阻抗切换**：`SET_AC_PROFILE` 现在只是重载 BBD（内置 R600 表），
   国标 200+680||100nF 的曲线来自原厂 `slic3_intel.ko`，还没接进参数选择。
5. **未做 ALSA 声卡**：H.248 和 Asterisk 都能直接吃 `/dev/en75xx-fxs0`，
   `hw:0,0` 是可选加分项，没做。
6. **内核模块没在目标板上编译过**：本机只验证了用户态（daemon + 自检工具），
   `en75xx-fxs.c` 是按 6.18 API 写的，第一次 `make` 可能要修一两个符号。

## 安全

- `afe_enable=1` 之前，确认 `afe@1fbe2200` 的 `reg` 和实际窗口一致；`0x1fbd0000` 读一次就挂。
- 48 V 馈电 / 120 V 振铃都在 RJ11 上，接线和测点先做好隔离。
- 调试只走 initramfs + 串口，锁死等 75~90 秒再上电，别指望 `reboot`。

## 授权

GPL-2.0-only。`dxs-pef31001.h` 与 `h248/` 源自 `crysister/rtl9617c-fxs`（GPL-2.0），
保留了原始协议头；改动部分见各文件注释。
