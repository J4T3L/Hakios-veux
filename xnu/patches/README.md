# XNU Patches (`Hakios-veux`)

Generated cleanly against `oosexgang/hakios-xnu-kernel` (`common` @ `f9ef8c6d`):

1. `0001-build-lists.patch` — Adds `goodix_i2c.c`, `adreno_a619.c`, `rpm_glink.c` to `kernel/patches/0001-build.patch` (`bsd/conf/files`).
2. `0002-arm64-platform.patch` — GICv3 virtual timer PPI 19 selection for `veux` (`gic_v3_irq.c`) and `loader_return.c` quiesce hooks (`goodix_i2c`, `rpm_glink`).
3. `0003-veux-board-drivers.patch` — `HAKIOS_HAS_GPU_A619`, `adreno.c` A619 backend dispatch, `drivers.c` init, `input.h` touch descriptor, `Kconfig`, `tools/boards.py`.

New kernel source files live in `../drivers/` and copy directly into `hakios/drivers/board/`.
