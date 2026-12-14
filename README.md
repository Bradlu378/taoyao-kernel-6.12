# Linux 6.12 LTS for Xiaomi 12 Lite (`taoyao`)

[![CI](https://github.com/Meddax/taoyao-kernel-6.12/actions/workflows/build.yml/badge.svg?branch=linux-6.12)](https://github.com/Meddax/taoyao-kernel-6.12/actions/workflows/build.yml)
[![License: GPL-2.0-only](https://img.shields.io/badge/License-GPL--2.0--only-blue.svg)](COPYING)
[![Support on Boosty](https://img.shields.io/badge/Boosty-Support%20Development-f15f2c?logo=boosty&logoColor=white)](https://boosty.to/meru_ii)

Linux `6.12` (`android16-6.12` GKI LTS) kernel source tree for **Xiaomi 12 Lite (`taoyao`, Qualcomm Snapdragon 778G / SM7325 / `yupik`)**, engineered to boot and run unmodified `LA.UM.9.14` (`msm-5.4`) vendor userspace across Stock HyperOS/MIUI, HyperOS derivatives, and AOSP distributions.

## Platform & Subsystem Matrix

| Subsystem | Components | Notes |
|---|---|---|
| **Compute & Memory** | `qcom-cpufreq-hw`, `qcom-dcvs`, `sched-cass`, `msm_ion_heaps`, `zram` | Kryo 670 (`4+3+1` Cortex-A55 / Cortex-A78), EPSS hardware cpufreq & LMh DCVS, `bus_dcvs` (`DDR`, `LLCC`, `L3`), EEVDF + CASS placement, IO-coherent MSM ION heaps |
| **Display & Graphics** | `msm_drm`, `mi_disp`, `msm_kgsl` | L9 DSC command-mode AMOLED (`60/120 Hz`), `/dev/mi_display/disp_feature` ABI, optical LHBM FOD & AOD, Adreno 642L (`LLCC_GPU` system cache, lazy DMA-FQ SMMU) |
| **Camera & Multimedia** | `camera`, `msm-vidc`, `frpc-adsprpc` | Spectra 570L ISP (`CSIPHY`, `IFE`, `ICP`, `JPEG`), Iris2 hardware V4L2 video codec, CDSP/ADSP FastRPC |
| **Storage & Filesystems** | `ufs-qcom`, `ufshcd-crypto-qti`, `f2fs`, `erofs`, `overlay` | UFS 2.2 QMP v4 PHY (`HS-G3`, WriteBooster), ICE v3.2 inline encryption (`wrappedkey_v0`), F2FS, EROFS (`LZ4`/`LZMA`/`DEFLATE`/`ZSTD`), FUSE passthrough |
| **Touch, FOD & Haptics** | `goodix_core`, `focaltech_touch`, `xiaomi_touch`, `goodix_fod`, `haptic` | Goodix GT9916 & FocalTech FT3680 SPI touch controllers, `xiaomi_touch` char/sysfs interface, Goodix optical UDFPS, Awinic AW8622x/AW8624 LRA haptics |
| **Power & Type-C** | `qti_battery_charger`, `qti_pmic_glink`, `ucsi_qti_glink`, `dwc3-msm` | ADSP PMIC GLink transport, Xiaomi 67W USB-PD PPS + `SVID 0x2717` UVDM authentication (`batterysecret`), UCSI Type-C role/altmode control, `mi_thermal_interface` |
| **Audio & Sensors** | `machine_dlkm`, `bolero_cdc_dlkm`, `wcd937x_dlkm`, `tfa98xx_dlkm`, `us_prox_iio` | QGKI ALSA/compress offload ABI, WCD937x SoundWire codec, dual NXP TFA9874/TFA9873 SmartPA (`0x34`/`0x35`), Elliptic Labs ultrasound proximity |
| **Connectivity** | `ipam`, `rmnet_*`, `icnss2`, `wlan`, `btpower`, `nfc_i2c` | IPAv3 v4.11 (`rmnet_ctl`/`rmnet_shs`/`rmnet_offload`), WCN6750 (`qcacld-3.0`), Slimbus/HS-UART Bluetooth, NXP SN100U NFC/eSE |
| **Security & Hardening** | `selinux`, `baseband_guard`, `susfs` | Optional Baseband Guard LSM (`CONFIG_BBG=y`) protecting radio/calibration/bootloader partitions from untrusted root writes, optional compile-time SuSFS v2.4.0 inline hooks (`CONFIG_KSU_SUSFS=y`) |

## `LA.UM.9.14` Vendor ABI Compatibility

Xiaomi 12 Lite ships a frozen `msm-5.4` vendor partition (`super` / `vendor` / `odm`). Rather than requiring binary patches to proprietary HALs, compatibility is maintained at the kernel boundary:

- **Memory Allocation & IOMMU (`drivers/staging/android/ion`, `drivers/iommu`)**: Retains `/dev/ion` and MSM heap IDs expected by `gralloc`, CamX, and Codec2 while keeping `/dev/dma_heap/system` disabled so legacy multimedia HALs do not diverge onto incompatible allocation paths. Preserves hardware `IOMMU_CACHE` coherency and `LLCC` system cache attributes.
- **Charging & Thermal Telemetry (`drivers/power/supply/qti_battery_charger.c`, `drivers/thermal`)**: Implements the `taoyao` PMIC GLink property map, USB-PD Unstructured VDM (`SVID 0x2717`) state machine for `/vendor/bin/batterysecret`, active E-marked cable `DR_Swap` handling, and `/sys/class/thermal/thermal_message` (`sconfig`, `boost`, `screen_state`, persistent `cdev` floor voting) for `mi_thermald`. See [`Documentation/ABI/testing/sysfs-class-qcom-battery`](Documentation/ABI/testing/sysfs-class-qcom-battery).
- **PowerHAL Interconnect & L3 `memlat` Bridge (`drivers/soc/qcom/dcvs/taoyao_perf_compat.c`)**: Exposes the `msm-5.4` `bw_hwmon` devfreq nodes (`soc:qcom,cpu-cpu-llcc-bw`, `soc:qcom,cpu-llcc-ddr-bw`), per-cluster L3 `memlat` nodes (`/sys/devices/system/cpu/memlat/c{0,4,7}_memlat/cpu{0,4,7}-cpu-l3-lat`), and legacy WALT sysctl knobs written by vendor `perfhal`, translating bandwidth, L3 cache, and boost requests into Linux `6.12` `qcom-dcvs` (`DDR`, `LLCC`, `L3`) votes and CPU PM-QoS constraints.
- **Dual-Layout IPAv3 & Audio FE Mapping (`techpack/dataipa`, `techpack/audio`)**: Supports both stock MIUI 13 (`ipam.uapi_stock=1`) and HyperOS / AOSP (`ipam.uapi_stock=0`) `/dev/ipa` ioctl layouts, as well as `lahaina-yupikidp-snd-card` front-end PCM numbering (`machine_dlkm.fe_num_stock`).
- **SDE DRM & Xiaomi Display Feature (`techpack/display`)**: Translates `msm-5.4` color-processing DRM properties and 32/64-bit `/dev/mi_display/disp_feature` ioctls (`LHBM`, DC dimming, AOD doze states). See [`Documentation/ABI/testing/sysfs-class-mi-display`](Documentation/ABI/testing/sysfs-class-mi-display).
- **Ashmem & Cgroup v1/v2 Coexistence**: Enables Rust `CONFIG_ASHMEM` for 5.4 `libcutils` clients alongside `MEMCG_V1` / `CPUSETS_V1` controllers required by vendor `cgroups.json` profiles.

## Supported ROMs & Flashable Packages

Release archives are published in two clean variants:

- **`taoyao-6.12-vX.Y-full.zip`**: **SukiSU-Nova Full** build with integrated **SukiSU-Nova** (`CONFIG_KSU=y`), **SuSFS v2.4.0** compile-time inline hooks (`CONFIG_KSU_SUSFS=y`), and **Baseband Guard** LSM partition protection (`CONFIG_BBG=y`). Intended for setups without Magisk/APatch in `boot`.
- **`taoyao-6.12-vX.Y-noksu.zip`**: **Non-SukiSU** clean GKI kernel without KernelSU, SuSFS, or Baseband Guard. Recommended for unrooted installations or setups using **Magisk** / **APatch** (existing Magisk ramdisk patches in `boot` are preserved automatically during installation).

Verified across:
- **Stock Xiaomi HyperOS & MIUI** (`EROFS` / `EXT4` `super`, `mi_ext` overlays)
- **HyperOS-based custom distributions** (Greeshan, Xiaomi.eu, and regional ports)
- **AOSP distributions** (LineageOS, Evolution X, crDroid, PixelOS, AOSPA)

### Installation & Rollback

Flash the package via **OrangeFox**, **TWRP**, `adb sideload`, or a root kernel flasher. The transactional installer in [`anykernel/`](anykernel/) performs all image repacking in RAM prior to writing flash storage:

1. Verifies hardware identity (`taoyao`), unlocked bootloader state, active/pending Virtual A/B GPT slot flags, and ROM/ramdisk consistency across `boot`, `vendor_boot`, and `dtbo`.
2. Creates a sector-verified backup of the current `boot`, `vendor_boot`, and `dtbo` partitions alongside a standalone recovery rollback package (`taoyao-restore-<timestamp>_<slot>.zip`) under `/sdcard/taoyao-6.12-backup/`.
3. Writes `vendor_boot`, `boot`, and `dtbo` sequentially with full `SHA-256` readback verification, rolling back automatically if any partition write fails.

## Building from Source

Toolchain revisions (`CLANG_VERSION`, `RUSTC_VERSION`) are pinned in [`build.config.constants`](build.config.constants). Host prerequisites: AOSP `clang`/`lld`, `rustc` (with `rust-src` library sources), `bindgen` (`0.69.5`), `pahole` (`>= 1.26`), `dtc`, `fdtoverlay`, `kmod`, and `python3`.

```bash
export ARCH=arm64 LLVM=1 LLVM_IAS=1

make O=out rustavailable
make O=out taoyao_defconfig
# Optional diagnostic profile (SLUB/PM/hung-task/IPC_LOGGING/WLAN tracing):
# scripts/kconfig/merge_config.sh -m -O out out/.config arch/arm64/configs/taoyao_debug.config && make O=out olddefconfig

# Run static Kconfig, Device Tree, and 5.4 UAPI ABI verification gates
python3 scripts/checks/cfgcheck.py arch/arm64/configs/taoyao_defconfig out/.config \
  --ignore CONFIG_RUST_INLINE_HELPERS
python3 scripts/checks/dtcheck.py --kernel . \
  --base arch/arm64/boot/dts/vendor/qcom/yupik-taoyao.dts \
  --overlay arch/arm64/boot/dts/vendor/qcom/taoyao-sm7325-overlay.dtso \
  --cpp clang
UAPICHECK_CC=clang python3 scripts/checks/uapicheck/uapicheck.py check \
  --tree . --config arch/arm64/configs/taoyao_defconfig

make O=out -j"$(nproc)" headers
make O=out -j"$(nproc)" Image modules dtbs
```

Primary build outputs:
- Kernel image (`boot`): `out/arch/arm64/boot/Image`
- Base SoC DTB (`vendor_boot`): `out/arch/arm64/boot/dts/vendor/qcom/yupik-taoyao.dtb`
- Board DTBO (`dtbo`): `out/arch/arm64/boot/dts/vendor/qcom/taoyao-sm7325-overlay.dtbo`
- First-stage `vendor_boot` module resolver: [`scripts/gen_vendor_boot_modules.py`](scripts/gen_vendor_boot_modules.py)
- Userspace UAPI headers (`make headers_install`): exports core and Qualcomm `techpack` UAPI headers (`LA.UM.9.14` / `lahaina` ABI) directly for inline AOSP/LineageOS builds without a separate `msm-5.4` header tree

## Support Development

If this project is useful to your daily driver or ROM trees, you can support ongoing maintenance, hardware testing, and future LTS rebases on Boosty:

- **Boosty**: [https://boosty.to/meru_ii](https://boosty.to/meru_ii)

## License

Released under the GNU General Public License v2.0 only (`GPL-2.0-only`). See [`COPYING`](COPYING) and [`MAINTAINERS`](MAINTAINERS).
