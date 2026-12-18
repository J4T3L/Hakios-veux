# Darwin 27 (HakiOS) on Redmi Note 11 Pro 5G (`veux`)

iOS / Darwin 27.2 (`24B119`, `iPhone12,1`) port for **Xiaomi Redmi Note 11 Pro 5G / POCO X4 Pro 5G (`veux`, Snapdragon 695 5G / SM6375)** built on [oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel), using a **HyperOS-safe Dual-Boot** setup.

> [!NOTE]
> Repository layout modeled after [NMattyy/IOS-veux](https://github.com/NMattyy/IOS-veux): **sources, patches, and tools only**. No IPSWs, APFS images, Xcode SDKs, compiled objects, or proprietary Qualcomm/Xiaomi firmware/DXE binaries are distributed here.

---

## How Dual-Boot Works (HyperOS Safe)

- **`slot a` (`boot_a` + `userdata`)**: untouched **Xiaomi HyperOS (Android)** — `userdata` is never formatted or written.
- **`slot b` (`boot_b`)**: **`xnuloader`** (`Mu-Silicium` UEFI for `veux`), providing a fastboot USB interface before jumping to XNU.
- Every test boots **entirely in RAM** over USB using [`tools/boot_veux_darwin27.py`](tools/boot_veux_darwin27.py) (streaming `system27-prune.apfs` in 512 MiB chunks + `run27-veux.bin`).

---

## What Works

| Component | Status | Notes |
| --- | --- | --- |
| Boot to Darwin 27 SpringBoard | **Works** | Dual-boot safe via `slot b` (`xnuloader`) + USB RAM image (`rpm_glink=0`) |
| CPU & Interrupts | **Works** | `cpus=8`, EPSS `cpufreq` (`1804` / `2208 MHz`), GICv3 virtual timer on PPI 19 |
| Display | **Works** | `1080x2400` simplefb / `MiniIOMobileFramebuffer` |
| GPU (Adreno 619) & Metal | **Works** | **532 MHz** (`PLL0`), 39-bit GMMU (`cb4`), `a615_zap` TrustZone PAS (`secvid_trust=0`), `HakiosMetal.bundle` active |
| Touch (`Goodix GT9896`) | **Works** | `goodix_i2c.c` over GENI I2C (`8640x19200`, 10 contacts, GPIO22 INT) |
| Buttons & RTC | **Works** | `PM6125` Power/Vol-Down + `PMR735A` Vol-Up, `PMK8350` RTC |
| RPM GLINK | **Isolated / WIP** | Disabled via `rpm_glink=0` to avoid HyperOS `05c6:900e` CrashDump; `rpm_stage=0..3` probes added |
| Wi-Fi & Bluetooth (`WCN3990`) | **Planned** | Next after fixing `rpm_glink` (`0017`, `0019`, `0021` from `IOS-veux`) |
| Audio / Cellular / Charging | **Not implemented** | Upstream WIP |

---

## Repository Layout

```text
Hakios-veux/
├── README.md        # Project overview, hardware status, and dual-boot guide
├── NOTES.md         # Hardware bring-up & debugging findings
├── docs/
│   ├── boot-args.md # Supported veux, GPU, and RPM GLINK boot arguments
│   └── todo.md      # Persistent dual-boot & driver porting roadmap
├── shim/
│   ├── dts/veux/    # board.dts & soc.dtsi for HakiOS
│   ├── uefi/        # Mu-Silicium veuxPkg EDK2 sources & BootShim XNUP patch
│   └── loader-veux.patch
├── userland/
│   ├── 0001-metal-a619.patch      # Mesa / HakiosMetal Adreno 619 & macOS build fixes
│   └── 0002-unpack-darwin27.patch # Darwin 27 IPSW unpack adjustment
├── tools/
│   ├── apply-to-hakios.sh         # Applies all patches/drivers onto hakios-xnu-kernel
│   └── boot_veux_darwin27.py      # 512 MiB chunked USB fastboot runner
└── xnu/
    ├── drivers/     # adreno_a619.{c,h}, goodix_i2c.c, rpm_glink.{c,h}
    └── patches/     # 0001-build-lists, 0002-arm64-platform, 0003-veux-board-drivers
```

---

## Quick Start

### 1. Apply onto `hakios-xnu-kernel`
```sh
git clone https://github.com/oosexgang/hakios-xnu-kernel hakios
cd hakios && git checkout common
/path/to/Hakios-veux/tools/apply-to-hakios.sh .
```

### 2. Build Kernel, Userland Metal, & Darwin Images
- Place your own extracted `veux` vendor firmware files (`a630_sqe.fw`, `a615_zap.{mdt,b00,b01,b02}`, `goodix_*`) under `hakios/firmware/veux/fw/`.
- Follow HakiOS documentation in `kernel/` (`kernel/assemble.sh` & `kernel/build.sh` with `iPhoneOS16.5.sdk`), `darwin/userland/metal.sh`, `darwin/userland/root26-darwin.sh`, and `darwin/tools/mkimage26.py --prune` to produce `system27-prune.apfs` and `root26-darwin.apfs`.
- For `slot b` (`xnuloader`), merge `shim/uefi/veuxPkg/` + `BootShim-payload.patch` into `hiratazx-playground/mu-silicium-xiaomi-sm6375` with your phone's extracted DXEs (`UsbfnDwc3Dxe`, `QcomChargerDxeLA`) and flash to `boot_b`:
```sh
fastboot set_active b
fastboot flash boot_b veux-loader-usb-v3.img
fastboot reboot
```

### 3. Boot Darwin 27 over USB (`xnuloader`)
```sh
python3 tools/boot_veux_darwin27.py --gpu 1 --metal 1 --wifi 0 --extra "rpm_glink=0"
```

Read live boot/driver logs or grab a raw framebuffer screenshot after ~40–45s:
```sh
fastboot -s xnuloader getvar result
fastboot -s xnuloader oem log && fastboot -s xnuloader get_staged /tmp/veux.log
fastboot -s xnuloader oem screenshot && fastboot -s xnuloader get_staged /tmp/veux_screen.raw
```

### 4. Switch Back to Android HyperOS
Reboot into Fastboot (**Vol Down + Power**) at any time:
```sh
fastboot set_active a
fastboot reboot
```

---

## Troubleshooting

| Symptom | Cause / Fix |
| --- | --- |
| Black screen + `05c6:900e` (`QUSB_BULK`) CrashDump | Boot with `--extra "rpm_glink=0"` (or `rpm_stage=1` to inspect MSG RAM safely) |
| USB upload disconnects mid-chunk (`system27`) | Use a direct/stable USB controller port (`@14400000` on Mac) and **never** pipe `fastboot` to `head` (`SIGPIPE` stalls ABL/xnuloader USB) |
| Software renderer lag / missing Liquid Glass | Ensure `--gpu 1 --metal 1` and verify `a619: Adreno 619 ready` + `stage 5 done (zap ok=1)` in `oem log` |

---

## Credits

- [oosexgang/hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) — Base HakiOS XNU kernel, Arcturus `HakiosMetal`, and Darwin 27 bring-up framework
- [NMattyy/IOS-veux](https://github.com/NMattyy/IOS-veux) — SM6375 / `veux` Adreno 619, RPM, Wi-Fi/WCN3990, and Bluetooth hardware research
- [hiratazx-playground/mu-silicium-xiaomi-sm6375](https://github.com/hiratazx-playground/mu-silicium-xiaomi-sm6375) & Project-Silicium — SM6375 UEFI base
- `ilikewindows-lol` (`ios-moonstone`) — GENI I2C touch reference on SM6375

Apple iOS & XNU sources remain Apple's property and are not distributed in this repository.
