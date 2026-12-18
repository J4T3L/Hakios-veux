# UEFI `xnuloader` (`veux` / Redmi Note 11 Pro 5G)

Source package & `BootShim` patch extracted from the local `hiratazx-playground/mu-silicium-xiaomi-sm6375` workspace used to build `veux-loader-usb-v3.img` (`slot b`).

## Contents
- `veuxPkg/` — EDK2 platform package (`veux.dsc`, `veux.fdf`, `DeviceBuild.py`, `DynamicRamDxe`, `PlatformBootManagerLib`, `MemoryMapLib`, `ConfigurationMapLib`, `Include/*.inc`)
- `BootShim-payload.patch` — Adds trailing `XNUP` payload copy (`0xf0000000`) to `BootShim/BootShim.S`

## Excluded Proprietary Vendor Blobs
Qualcomm/Xiaomi DXE binaries extracted from the device firmware are intentionally excluded for GitHub distribution. Place your own extracted copies under `veuxPkg/` before running `build_uefi.sh`:
- `Drivers/UsbfnDwc3Dxe/UsbfnDwc3Dxe.{efi,depex}`
- `Drivers/QcomChargerDxe/QcomChargerDxeLA.{efi,depex}`
- `RawFiles/QcomChargerCfg.cfg`
