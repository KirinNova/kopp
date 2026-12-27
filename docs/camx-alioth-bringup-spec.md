# Redmi K40 (`alioth`) ACK 6.18 CamX 相机与闪光灯接入技术规格书

> 本文档按 `doc-coauthoring` 规范编写，用于在代码修改前明确架构方向、硬件映射、风险边界与验证门禁，并作为 `systematic-debugging` 与 ECC 审查的基准规格。

## 1. 背景与目标

### 1.1 问题根因
在当前 `alioth-ack618`（`6.18.68-Ikun-KirinNova`，SM8250-AC / HyperOS 4 / Android 17）主线分支中：
1. 内核启用了 Linux 主线 `CONFIG_VIDEO_QCOM_CAMSS=y` 与 `CONFIG_I2C_QCOM_CCI=y`，并在 `dts/sm8250-xiaomi-alioth-ack618.dts` 中挂载了主线 `&camss`、`&cci0`、`&cci1` 节点。
2. HyperOS 原厂 `vendor.camera-provider` HAL 强依赖高通下游 **Spectra 480 / CamX** V4L2/MediaController/CRM（`cam-req-mgr`、`cam-sync`、`cam-isp`、`cam-icp`、`cam-cci`、`cam-sensor`、`cam-flash`）驱动栈，无法对接主线 `camss`。
3. 闪光灯底层虽然已启用 `CONFIG_LEDS_QCOM_FLASH=y`（`&pm8150l_flash`），但缺少 `cam_flash` 驱动与 `cam-torch0` LED trigger 绑定，导致依赖 Camera HAL 的系统手电筒开关和拍照补光无法联动。

### 1.2 交付目标
- 在 `scripts/build-ci.sh` 中复用 `KirinNova/android_kernel_xiaomi_psyche` 已移植到 ACK 6.18 的外置 CamX 模块 **`psyche/external/ext-camera`（`camera.ko`）**，完成编译、strip、内核密钥签名与 `modinfo` 校验。
- 禁用冲突的主线 `camss` / `i2c-qcom-cci` 驱动与 DTS 节点，避免抢占 CCI（`0xac4f000`/`0xac50000`）及 CSIPHY/CSID/VFE 寄存器与中断。
- 新增 `dts/alioth-camera.dtsi`，以 K40 官方 4.19 内核（`KirinNova/android_kernel_xiaomi_sm8250`）硬件为准，补齐 4 颗真实传感器、CCI0/CCI1、PM8008/PM8150L 稳压器、MCLK/RESET GPIO、GDSC 桥接、SMMU、CPAS/CDM/ISP/ICP/JPEG/FD 以及 `cam-torch0` 闪光灯触发器。
- 保持 **100% 零 Magisk、严格 SELinux Enforcing、独立 `boot.img`（`<128 MiB`）** 架构，通过 `scripts/pack-alioth-boot.py` 打包 `camera.ko` 至 `/alioth_payload/camera.ko`，由 `post-fs-data.sh` 加载（`service.sh` 兜底），并保持 `ramdisk/runtime/` 与 `bakasu-module/` 字节级一致。

## 2. 架构选型与关键决策

| 决策项 | 选定方案 | 放弃方案与理由 |
|---|---|---|
| CamX 驱动来源 | 复用 CI 已拉取的 `psyche/external/ext-camera` 编译为单模块 `camera.ko` | 放弃 `scripts/adapt-camx-618.py` 从 4.19 `techpack/camera` 重写：前者已在同平台 SM8250-AC ACK 6.18 完成 API 适配（含 `cam_gdsc_bridge`、`cam_bus_compat`、`cam_compat_618.h`），维护成本和编译风险显著更低 |
| 主线相机驱动处理 | 关闭 `CONFIG_VIDEO_QCOM_CAMSS` 与 `CONFIG_I2C_QCOM_CCI`，DTS 中禁用 `&camss`/`&cci0`/`&cci1` | 不能共存：主线与 CamX 绑定相同的 MMIO 基址（`0xac4f000` 等）和中断号，共存会导致 probe 冲突或总线挂死 |
| DTS 标签隔离 | 新增 `dts/alioth-camera.dtsi`，使用 `alioth_*` 前缀标签（如 `alioth_titan_top_gdsc`、`alioth_cam_mclk0_active`） | 不复用 `alioth-dtbo-stubs.dtsi` 中的同名 stub 标签：避免 `dtc` 重复标签报错，同时防止 ABL 应用原厂 DTBO 覆盖 ACK 6.18 相机节点 |
| 电源轨映射 | 严格按 K40 4.19 硬件映射 PM8008（`vreg_l1p..l7p`）与 PM8150L（`vreg_l2c/l3c/l5c/l7c`） | 严禁照搬 `psyche-camera.dtsi` 电压：`psyche` 的 PM8008 L6/L7 为 3.1V，而 K40 L6P 为 1.8V、L7P 为 2.8–2.9V；且 4.19 中 `pm8150a_l*` 对应主线 PM8150L（`vreg_l*c`）而非 PM8150（`vreg_l*a`） |
| 闪光灯联动 | 保留主线 `&pm8150l_flash`，绑定 `linux,default-trigger = "cam-torch0"` 并挂载 `qcom,camera-flash-0/1/2` | 与 `ext-camera` 内 `cam_flash_soc.c` 机制匹配，兼顾 sysfs 直接控制与 Camera HAL 补光/手电筒 |
| 模块打包与加载 | `pack-alioth-boot.py --camera-ko`（支持自动发现）打入 `/alioth_payload/camera.ko`，`post-fs-data.sh` 暂存 `CAMERA_ICP.elf` 后 `insmod` | 不放 PID 1 加载：相机晚于显示启动，在 `post-fs-data.sh` 阶段 `/vendor/firmware_mnt` 与 `pm8008`/QSEECOM 均已就绪，与 `mhi_pci_generic.ko` 模式一致 |

## 3. Redmi K40 (`alioth`) 实机硬件映射矩阵

交叉核对自 `KirinNova/android_kernel_xiaomi_sm8250`（`alioth-sm8250-camera-board.dtsi`、`alioth-sm8250-camera-sensor-mtp.dtsi`）与 `dts/sm8250-xiaomi-alioth-ack618.dts`：

| 镜头（型号） | `cell-index` | CCI / Master | CSIPHY | MCLK (GPIO / 频率) | RESET GPIO | `cam_vio` | `cam_vana` | `cam_vdig` | 扩展/马达/EEPROM/闪光 |
|---|---|---|---|---|---|---|---|---|---|
| 后置主摄 Wide (IMX582) | `0` | `cci0` / `0` | `1` | `MCLK0` (GPIO 94 / 19.2MHz) | GPIO 93 | `vreg_l5c_1p8` (1.8V) | `vreg_l7p` (2.9V) | `vreg_l2p` (1.1V) | `cam_v_custom1=vreg_l6p` (1.8V), `actuator_wide` (`vreg_l7c_2p85`), `eeprom_wide`, `led_flash_wide` (`0`), `cam-res-mgr` 共享 GPIO 94/93 |
| 前置 Front (S5K3T2) | `1` | `cci1` / `1` | `4` | `MCLK3` (GPIO 97 / 19.2MHz) | GPIO 109 | `vreg_l5c_1p8` (1.8V) | `vreg_l5p` (2.8V) | `vreg_l1p` (1.05V) | `eeprom_alioth_front`（无 VCM、无闪光） |
| 后置超广角 UW (IMX355) | `2` | `cci1` / `0` | `2` | `MCLK2` (GPIO 96 / 19.2MHz) | GPIO 78 | `vreg_l5c_1p8` (1.8V) | `vreg_l3p` (2.7V) | `vreg_l3c_1p2` (1.2V) | `eeprom_ultra_wide`, `led_flash_ultra_wide` (`1`) |
| 后置微距 Macro (S5K5E9) | `3` | `cci0` / `1` | `0` | `MCLK1` (GPIO 95 / 19.2MHz) | GPIO 92 | `vreg_l5c_1p8` (1.8V) | `vreg_l4p` (2.8V) | `vreg_l2c_1p3` (1.2V) | `actuator_alioth_macro` (`vreg_l7c_2p85`), `eeprom_macro`, `led_flash_macro` (`2`) |

> **关键硬件差异**：K40（`alioth`）主摄**无 OIS 光学防抖**（区别于 `psyche`），且全部 4 颗镜头均通过 PM8008 + PM8150L 供电，无需 `psyche` 的 6 路 GPIO 固定 LDO。`&camera_mem` 保留原已验证的 `0x8be00000`（5 MiB）物理地址不变，仅追加 `compatible = "shared-dma-pool";`。

## 4. 变更范围与风险控制

1. **Kconfig（`alioth-ack618.fragment`）**：禁用 `CONFIG_VIDEO_QCOM_CAMSS`、`CONFIG_I2C_QCOM_CCI`；确保 `CONFIG_V4L2_FWNODE=y`、`CONFIG_V4L2_ASYNC=y`、`CONFIG_VIDEOBUF2_V4L2=y`、`CONFIG_LEDS_TRIGGERS=y`（不引入重复配置项）。
2. **设备树（`dts/alioth-camera.dtsi` + `dts/sm8250-xiaomi-alioth-ack618.dts`）**：移除冲突的主线 `&camss`/`&cci0`/`&cci1` 及旧 pinctrl，引入 `alioth-camera.dtsi`；映射 `&alioth_refgen` 与 `&vreg_l9a_1p2`。
3. **构建与打包（`scripts/build-ci.sh`、`scripts/patch-psyche-for-alioth.py`、`scripts/pack-alioth-boot.py`）**：CI 拷贝 `alioth-camera.dtsi` 并编译/strip/签名/校验 `dist/camera.ko`；为 `ext-camera/Kbuild` 追加局部警告抑制；`pack-alioth-boot.py` 支持 `--camera-ko` 与自动探测。
4. **运行时与安全（`ramdisk/runtime/` 同步至 `bakasu-module/`）**：`post-fs-data.sh` 暂存 `CAMERA_ICP.elf` 并加载 `camera.ko`，设置 `/dev/video*`、`/dev/media*`、`/dev/v4l-subdev*` 权限；`service.sh` 增加未加载兜底。全程严格 SELinux Enforcing。

## 5. 验证门禁

### 5.1 提交前本地门禁（ECC & Verification-Before-Completion）
- `bash scripts/check-repo.sh` 全项通过（Python/Shell 语法、`ramdisk/runtime/` 与 `bakasu-module/` 字节一致、`alioth-ack618.fragment` 无重复项）。
- `dts/alioth-camera.dtsi` 与 `dts/sm8250-xiaomi-alioth-ack618.dts` 所有 phandle 静态闭环校验（0 未定义引用、0 标签冲突）。
- 补丁 `git apply --check` / `--reverse` 在干净 `HEAD` 上 100% 干净应用。

### 5.2 CI 与真机验证清单
- **CI 门禁**：`dist/camera.ko` 生成且 `modinfo -F depends` 为空、`vermagic` 匹配 `6.18.68-Ikun-KirinNova`；双 DTB 编译通过且大小 `< 256 KiB`。
- **真机验证（`fastboot boot`）**：
  1. `dmesg | grep -E "psyche-camera-618|cam_gdsc_bridge|CAM_INFO|CAM_ERR"` 确认 35 个子驱动初始化完成、无 `cam_smmu`/`cam_cpas`/`cam_cci` probe 报错；
  2. `ls -l /dev/media* /dev/video* /dev/v4l-subdev*` 确认 `cam-req-mgr` 与 V4L2 节点就绪；
  3. `dumpsys media.camera` 确认识别到 4 颗物理传感器且可正常预览/拍照/切镜头，并验证手电筒与拍照闪光联动。
