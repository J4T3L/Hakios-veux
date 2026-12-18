# Boot Arguments (`veux` / SM6375)

## Core Hardware Flags (via `tools/boot_veux_darwin27.py`)
- `gpu=0|1` — Enable Adreno 619 (`a619`) hardware initialization and `HakiosGPU`
- `metal=0|1` — Load `/hakios/lib/HakiosMetal.bundle` (`HakiosMetalDevice`) in supported processes
- `wifi=0|1` — Reserved for WCN3990 Wi-Fi driver (not yet enabled on `veux`)
- `cpus=8 bootcpu=7 cpufreq=1 buttons=1 touchscreen=1` — SMP, EPSS cpufreq, PMIC buttons, Goodix GT9896 touch

## Adreno 619 Debug / Tuning Flags
- `a619_stage=1..6` (default `99`) — Stop Adreno 619 init after stage `N` (1=CX/GX GDSC, 2=SMMU/GMMU, 3=holi_hw_init+CP_ME_INIT, 4=PLL0 532 MHz, 5=zap shader, 6=smoke IB1+GMMU)
- `a619mmu=0|1` (default `1`) — Toggle 39-bit stage-1 GMMU (`cb4`)
- `a619mhz=266..650` (default `532`) — Set GPU core clock via PLL0 (`set_pll0_mhz`)
- `a619zap=0|1` (default `1`) — Toggle TrustZone PAS 13 `a615_zap` authentication & `CP_SET_SECURE_MODE 0`
- `a619gov=0|1` / `a619boost=0|1` — GPU clock governor / boost >650 MHz (requires `rpm_glink`)

## RPM GLINK Debug Flags
- `rpm_glink=0|1` (default `1`) — Enable/disable RPM GLINK (`0x045f0000` / IPCC `0x00208000`). Use `rpm_glink=0` on HyperOS firmware to avoid CrashDump `05c6:900e` while debugging
- `rpm_stage=0..3` (default `3`) — Stepwise RPM GLINK handshake probe (`0`=skip after delay, `1`=MMIO map + log FIFO indices, `2`=VERSION handshake, `3`=full OPEN)
