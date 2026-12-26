# HakiOS for Xiaomi Redmi 6A (`cactus` / MT6761)

Port of **HakiOS** (**XNU 8796 + iOS 16.5 `20F66`**) with hardware-accelerated **PowerVR Rogue GE8320** (`BVNC 22.87.104.18` via Mesa Zink/Vulkan) onto **Xiaomi Redmi 6A (`cactus`, MediaTek MT6761 / Helio A22)**.

## Hardware Support Status
- **SoC / CPU:** MediaTek MT6761 (`MT6762V/CN`), all 4× Cortex-A53 cores online at **1899 MHz @ 1200 mV** (`mtk_cpufreq=3`)
- **Memory:** 2 GiB LPDDR (`0x40000000..0xC0000000`) with full MT6761 EMI-MPU/TEEI/SSPM/DRM hole carving (`ramscan: checked=1472 MiB failed=0 MiB`)
- **Display:** 720×1440 BOE ILI9881C (`MiniIOMobileFramebuffer`, `fbscale=2`, non-coherent GPU DMA `FlushPoC_DcacheRegion` sync)
- **GPU:** PowerVR Rogue GE8320 (`BVNC 22.87.104.18`, MIPS FW `rogue_22.87.104.18_v1.fw`, `HakiosPVR` synchronous combined kicks with soft HWR recovery, `FHCTL3` MFGPLL clock control)
- **Touchscreen:** FocalTech FT5422U (`i2c0@0x38`, `bsd/dev/mtk_touch_ft5x.c`)
- **Storage & Persistence:** eMMC root (`system` partition) + `XLOG0001` persistent kernel log (`vendor` `[0..64 MiB)`) + `var_store` persistence (`vendor` `[64..768 MiB)`)
- **Buttons / PMIC:** MT6357 PMIC (`mtk_keys_mt6357.c`, power + volume keys, Vproc/VSRAM/VCORE)
- **Performance Presets (`v15`):**
  - System-wide `Reduce Transparency` + `Reduce Motion` + `Prefer Cross-Fade` (`userland/src/init.c`)
  - Vibrancy blur disabled (`userland/src/inject_sb.c`) and `vblur=0` variable-radius Gaussian blur disabled (`build_all.sh`)
  - Removed crashing `com.apple.analyticsd` and background benchmark `com.hakios.demo` from `root.apfs`
  - Synchronous `HakiosPVR` kicks with 500 ms cap and non-fatal HWR recovery (`FL_RECON_UPD`)

## Repository Layout
- `build_all.sh` — Builds bare-metal `shim.Image`, generates `cactus-hakios.adt` (`iPhone10,3` / `D22AP`, 4 cores, 2 GiB RAM), and packs `cactus.payload`
- `cactus-xnu-bundle/xnu-8796-hakios/` — XNU 8796 kernel with MT6761 (`cactus`) board table, EMI-MPU RAM holes, PowerVR GE8320 (`mtk_gpu.c` + `HakiosPVR.cpp`), FT5422U touch (`mtk_touch_ft5x.c`), and `MiniIOMobileFramebuffer.cpp`
- `cactus-xnu-bundle/xnu-kernel-mtk-helio/` — HakiOS userland (`init`, `var_store`, `eagl`, `inject*`), PowerVR MIPS firmware, and build tooling
- `cactus-xnu-bundle/shim/` — Bare-metal AArch64 XNU boot shim for `cactus` (chained from `uniLoader`)
- `cactus-xnu-bundle/dtb/` — Base ADT template
- `cactus-xnu-bundle/tools/` & `scripts/` — Payload/ADT/APFS packing utilities
- `uniloader/board-cactus.c` — `uniLoader` board descriptor for Redmi 6A (`cactus`)

## Companion Mainline Linux Kernel
- [linux-cactus-mainline](https://github.com/meowchik69/linux-cactus-mainline) — Mainline Linux 7.3.8 kernel tree (also provides `mt6761-xiaomi-cactus.dtb` used by `build_all.sh`).

## Partition Layout (Redmi 6A `cactus`)
- `boot` (`mmcblk0p28`): Direct `uniLoader` + `shim.Image` + `cactus.payload` (64 MiB Android boot image v0)
- `system` (`mmcblk0p36`): iOS 16.5 (`20F66`) rootfs (`system.apfs`, not included in this repo)
- `vendor` (`mmcblk0p35`): `[0..64 MiB)` `XLOG0001` kernel log ring, `[64..768 MiB)` `var_store` A/B slots
- `userdata` (`mmcblk0p39`): Untouched
