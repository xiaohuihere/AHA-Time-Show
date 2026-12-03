# 泰山派 1M 的 C42388916 显示调试

断电后，用 31P MIPI 排线和 6P 触摸排线连接扩展板。31P 传输 DSI，6P 上的 I²C1
同时连接触摸控制器（`0x38`）和 GP7101（`0x58`）。保留扩展板出厂的 R3/R4
背光选择，由扩展板提供约 20 mA 的背光电流。泰山派主板的背光输出约 111 mA，
超过这块屏的额定电流。 [立创扩展板原理图](https://wiki.lckfb.com/zh-hans/lushan-pi-k230/open-source-hardware/lckfb-mipi-3.1inch-screen.html)

## 两个阶段

| 阶段 | DTB | Linux panel 驱动 |
| --- | --- | --- |
| 1 | `tspi-rk3566-user-v10-linux.dtb` | BSP `simple-panel-dsi`，从设备树读取时序和 DCS 指令 |
| 2 | `tspi-rk3566-user-v10-linux-panel-stage2.dtb` | `panel-tspi31`，匹配 `lckfb,c42388916`，从 C 代码提供时序并发送 DCS 指令 |

两阶段共用 [tspi-panel31.dtsi](../dts/tspi-panel31.dtsi) 的接线和 KMS 图。
RK3566 的 VOP2 VP0 通过 DSI1 和 VIDEO_PHY1 连到面板，使用 2 条 lane、
500 Mbps/lane 和 RGB888 video burst。480×800 模式的像素时钟为 30.816 MHz，
总时序为 600×856，对应 60 Hz。面板复位引脚为低有效的 GPIO3_C1。
时序、复位延时和初始化字节以本 SDK 的 `tspi-rk3566-dsi-v10.dtsi` 为准。
[立创 4M 同型号屏配置](https://wiki.lckfb.com/zh-hans/tspi-4-rk3588/system-development-compilation/Ubuntu24/display-switch.html#_3-1%E5%AF%B8-%E6%98%BE%E7%A4%BA%E5%B1%8F)

两个 DTB 都从 Linux KMS 首次点亮面板。`dsi1_in_vp0` 启用 DRM 图路由，
`route_dsi1` 是 BSP 的开机 logo 路由，设为禁用，因为 SDK 的 U-Boot 缺少 GP7101
驱动。Linux 的 `pwm-backlight` 调用 `pwm-gp7101` 写入 8 位占空比，
亮度范围为 0–255，默认 100。 [GP7101 数据手册](https://files.pine64.org/doc/datasheet/quartz64/GP7101_cn_V1_qsxn.pdf)

阶段 2 在 `prepare` 中接通面板电源并执行复位和 DCS 初始化。DSI host 开始送帧后，
`enable` 等待 100 ms，DRM 随后打开背光。关闭时 DRM 先熄灭背光，
`unprepare` 发送 Display Off 和 Sleep In，再拉低复位并释放供电引用。
`get_modes` 注册 480×800@60 首选模式。

## 编译与切换

在 SDK 根目录用 BSP 配置生成内核及两个 DTB。两个新驱动都由 `rk3566.config`
编入内核，可用同一内核对比两个阶段。

```sh
make -C kernel-6.1 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    rockchip_linux_defconfig rk3566.config
make -C kernel-6.1 -j"$(nproc)" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    Image modules rockchip/tspi-rk3566-user-v10-linux.dtb \
    rockchip/tspi-rk3566-user-v10-linux-panel-stage2.dtb
```

DTB 位于 `kernel-6.1/arch/arm64/boot/dts/rockchip/`。使用 SDK 的 Buildroot FIT
启动时，本次产物是 SDK 根目录下的 `output/tspi31/boot-panel-stage1.img` 和
`output/tspi31/boot-panel-stage2.img`。以当前 Buildroot FIT 布局将对应镜像写入
`boot` 分区，然后重启。自行重编时，阶段 1 使用 1M 板级配置的默认 `RK_KERNEL_DTS_NAME`。
要用 `./build.sh kernel` 打包阶段 2，在
`device/rockchip/.chips/rk3566_rk3568/rockchip_rk3566_taishanpi_1m_v10_defconfig`
中将 `RK_KERNEL_DTS_NAME` 改为 `tspi-rk3566-user-v10-linux-panel-stage2`，
再运行 `./build.sh rockchip_rk3566_taishanpi_1m_v10_defconfig` 和 `./build.sh kernel`。
回退时选择阶段 1 的启动镜像，或把该变量切回默认值重新打包。

## 串口启动排查

阶段 1 的串口日志已经进入 Linux。触摸 `1-0038` 和 GP7101 `1-0058`
均返回 `-ENXIO`，说明 I²C 地址未收到应答。GP7101 注册失败后，面板在等待
背光设备时返回 `-EPROBE_DEFER`，Rockchip DRM 因此无法绑定 DSI。现有日志到
DMC 初始化为止，系统是否完成根分区挂载仍待确认。

两份对照镜像沿用发生问题的内核和 rootfs 启动参数。每次只更新 `boot` 分区，
从串口观察是否出现登录提示。

| 镜像（SDK 根目录下） | 设备树配置 | 验证项 |
| --- | --- | --- |
| `output/tspi31/boot-hdmi-recovery.img` | HDMI，DSI 和屏幕 I²C1 禁用 | 串口进入系统 |
| `output/tspi31/boot-panel-no-i2c.img` | 阶段 2 自研 DSI 驱动，屏幕 I²C1 禁用 | 串口进系统后用 `modetest -M rockchip -c` 查 DSI |

第二份镜像使用扩展板出厂 R3/R4 接法下的默认背光使能。触摸和调光需要恢复到
带 GP7101 的镜像，并在断电时确认 6P 排线的主板端、扩展板端和插接方向。
[立创扩展板原理图](https://wiki.lckfb.com/zh-hans/lushan-pi-k230/open-source-hardware/lckfb-mipi-3.1inch-screen.html)

实机串口日志确认 HDMI 恢复镜像已挂载 ext4 并进入 shell。MIPI 对照镜像
已越过 DMC 初始化，但仍记录了 DSI `-EPROBE_DEFER`，该次采集未见挂载根分区。
原内核中自研面板驱动的注册晚于 Rockchip DRM。新版
`output/tspi31/boot-panel-no-i2c-v2.img` 将面板驱动提前到 `subsys_initcall`。
实机确认 v2 出现了 `attached C42388916 panel`，随后 Rockchip DRM 完成注册。
日志在 DMC 初始化附近中断，尚未看到根分区挂载或登录提示。
`output/tspi31/boot-panel-no-dmc.img` 使用 v2 的同一内核，仅在设备树禁用 DMC
驱动，用于验证 DDR 调频是否影响启动。若能登录，运行 `modetest -M rockchip -c`
检查 DSI connector，再运行 `/tmp/uvc-mipi --test-pattern` 检查画面。

实机确认关闭 DMC 后挂载了 ext4、进入了串口 shell，DRM 已启用
480×800@60。日志核对显示该内核与 v2 相同，DTB 的差异为 DMC 状态。
`output/tspi31/boot-panel-dmc-fixed.img` 用于下一轮对照。它保留 DMC 驱动，
关闭按负载自动调频，并使用启动日志中的 1056 MHz 作为正常目标频率。
实机日志已核对到该镜像的 DTB 哈希。DMC 和面板均完成初始化，系统挂载了 ext4
并进入串口 shell，DRM 启用了 480×800@60。日志中的 1056 MHz 是配置目标，
可读取 `/sys/class/devfreq/dmc/cur_freq` 确认 Linux 下的实际运行频率。
按负载动态调频仍待验证。

## 上板验收

在板端从串口或 SSH 运行，确保能取得 DRM master。若桌面或 Weston 占用了显示，
先停掉对应的显示服务。

```sh
modetest -M rockchip -c
```

找到状态为 `connected` 的 `DSI-1`，确认列出 `480x800`、60 Hz。将输出中的
connector ID 代入下面的命令，保持进程运行以观察 SMPTE 彩条。

```sh
connector=123  # 替换成板端输出的 ID
modetest -M rockchip -F smpte -s "${connector}:480x800@XR24"
```

彩条显示期间，在另一个终端以 root 身份调节背光，比较低亮、高亮、熄灭和恢复。
按回车退出 `modetest`，再启动一次，可重测面板关闭与初始化流程。

```sh
bl=/sys/class/backlight/backlight
cat "$bl/max_brightness"
echo 32 > "$bl/brightness"
echo 180 > "$bl/brightness"
echo 0 > "$bl/brightness"
echo 100 > "$bl/brightness"
```

阶段 2 可用下面的命令确认匹配到了自研驱动，再查看 DSI 或背光报错。

```sh
ls /sys/bus/mipi-dsi/drivers/panel-tspi31/
dmesg | grep -Ei 'dsi|panel-tspi31|gp7101|backlight'
```

如果没有 DSI connector，先检查启动用的 DTB 和 GP7101 的 I²C 应答。
背光调节也依赖 6P 排线接通。若 connector 和背光都工作但没有彩条，
检查 31P 排线方向和 DSI 初始化日志。

## 验证记录

主机端已交叉编译 ARM64 内核和模块，校验两个 FIT 内的 DTB 与内核，以及两阶段
与 BSP 一致的 332 字节初始化序列。设备树编译报告了已有的 CSI 图端点单向连接告警。
板端待记录 DSI connector 输出、彩条、亮度切换及重复 modeset 的结果。
