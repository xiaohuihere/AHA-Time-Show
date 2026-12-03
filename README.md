xiaohui_demo/
├── dts/
│   ├── tspi-timewarp.dtsi # 板级入口
│   ├── tspi-panel31.dtsi # MIPI 屏、触摸和背光
│   └── tspi-ec11-irq.dtsi # EC11 旋钮和按键
├── panel-tspi31/ #  panel 驱动
├── rotary-ec11/ #  旋钮中断驱动
├── vcam/ #  虚拟 V4L2 驱动
├── twmem/ #  dma-buf 帧内存驱动
├── twblk/ #  blk-mq 内存块设备
├── rt-lab/ #  实验脚本（stress-ng、trace-cmd）与数据
└── docs/ # 每个节点的调试记录与数据

硬件：
RK3566 泰⼭派；USB UVC 免驱摄像头；OV5695 摄像头（2-lane，30PIN MIPI）；3.1 ⼨ MIPI 屏 + 转
接板；HDMI 扩展板；EC11 旋转编码器（20 脉冲，带按键开关）；

开发路线：
EC11

## EC11 旋钮

`CONFIG_XIAOHUI_EC11_IRQ=m` 生成
`kernel-6.1/drivers/xiaohui_demo/rotary-ec11/ec11_irq.ko`。
`TSPI_EC11_IRQ` 控制板级设备树中的旋钮和按键节点。
将与板端运行内核一起编译的 `ec11_irq.ko` 复制到开发板，再手动加载。

```sh
insmod ./ec11_irq.ko
```

## C42388916 3.1 寸 MIPI 屏

`CONFIG_XIAOHUI_PANEL_TSPI31=y` 和 `CONFIG_XIAOHUI_PWM_GP7101=y`
将面板和背光 PWM 驱动编入内核。`TSPI31_PANEL` 控制设备树中的屏幕配置。

在泰山派 1M（RK3566）上先用 BSP 的 `simple-panel-dsi` 验证显示，再换用自研的
`panel-tspi31`。两阶段的编译、接线及 DRM 验收步骤见 [上板调试记录](docs/panel-tspi31.md)。
