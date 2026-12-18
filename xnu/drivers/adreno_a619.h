#ifndef _HAKIOS_ADRENO_A619_H
#define _HAKIOS_ADRENO_A619_H

#include <stdbool.h>
#include <stdint.h>

void hakios_a619_init(void);
void hakios_a619_stop(void);
void hakios_a619_quiesce(void);
bool hakios_a619_ready(void);
uint32_t hakios_a619_core_mhz(void);
bool hakios_a619_parameter(uint32_t which, uint64_t *value);
uint64_t hakios_a619_address(uint64_t size);
void hakios_a619_address_free(uint64_t address, uint64_t size);
void hakios_a619_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes, unsigned *most,
    uint64_t *lost, uint32_t *refused);
bool hakios_a619_map(uint64_t address, uint64_t phys, bool read_only);
void hakios_a619_mapped(void);
bool hakios_a619_unmap(uint64_t address, uint64_t size);
void hakios_a619_to_memory(void *start, uint64_t size);
uint32_t hakios_a619_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count);
bool hakios_a619_done(uint32_t fence);
uint32_t hakios_a619_last(void);
void hakios_a619_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7]);
void hakios_a619_report(const char *why);
void hakios_a619_ib(uint64_t ib[2]);
bool hakios_a619_recover(void);

#endif /* _HAKIOS_ADRENO_A619_H */
