# Development Notes (`veux` / Darwin 27.2 `24B119`)

## HyperOS CrashDump `05c6:900e` Isolation
- Booting with `--gpu 0 --metal 0` (no `rpm_glink=0`) entered Qualcomm CrashDump (`05c6:900e`), whereas **`--gpu 0 --metal 0 --extra "rpm_glink=0"`** booted cleanly into iOS SpringBoard (`result: running 999 0`).
- Root cause isolated to `rpm_glink.c` accessing RPM MSG RAM / IPCC under HyperOS firmware (`rpm_stage=1..3` probes added).

## Adreno 619 Bring-Up & Fixes (`adreno_a619.c`)
1. **16 KiB sub-page `pmap.c:694` panic:** `A619_ZAP_PA` (`0x8b61a000`) and `A619_QFPROM_PA` (`0x01b46000`) are not 16 KiB page-aligned (`PAGE_SIZE = 0x4000`). Switched to `ml_io_map_unmappable` + page-aligned `ml_io_unmap(trunc_page(...), round_page(...))`.
2. **TrustZone `PAS_SHUTDOWN(13)` before `PAS_INIT_IMAGE`:** Removed pre-shutdown call that isn't needed on cold/warm boot (`0018-gpu.patch` never calls it).
3. **`secvid_trust=0x1` race after `CP_SET_SECURE_MODE 0`:** Checking `CP_RB_RPTR` (`0x806*4`) exited immediately (`rptr=11`) while the zap shader was still busy (`rbbm=0xc00015`, `st1=0x81104000`). Waiting for `trust == 0` / GPU idle resolved it in **`~100 us`** (`stage 5 done (zap ok=1)`).
4. **`fence_completed()` D-cache bug:** `hakios_cache_flush((vm_offset_t)gs.fence, 64u)` passed `64u` as the `end` address instead of `addr + 64u`, so the cache line was never invalidated and CPU always read stale `0` on `smoke ib1` even though `rptr=19 == wptr=19`. Fixed with initial `to_memory(gs.fence, 64u)` + `hakios_cache_invalidate(..., ... + 64u)`.
5. **Verified Result (`--gpu 1 --metal 1 --extra "rpm_glink=0"`):**
   - `a619: gx rail PM6125 S8 vset=784 mV status1=0x8f en_ctl=0x80`
   - `a619: mmu enabled (SCTLR=0x67 TTBR0=0x20b520000)`
   - `a619: stage 4 done: core clock now 532 MHz (measured 532 MHz)`
   - `a619: stage 5 done (zap ok=1)` (`wait=100us trust=0 hw_fault=0`)
   - `a619: Adreno 619 ready (532 MHz, GMMU on, speed bin 0xb1)`
   - `HakiosMetal[backboardd 36]`: Adreno Metal plug-in active, pipelines linked on device (`VfxXh+A3Xhf` in 22.3 ms), `MiniIOMobileFramebuffer` GPU surface submissions working (`423 us` GPU wait).
