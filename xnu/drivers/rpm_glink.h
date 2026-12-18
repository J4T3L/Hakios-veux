#ifndef _HAKIOS_RPM_GLINK_H
#define _HAKIOS_RPM_GLINK_H

#include <stdbool.h>
#include <stdint.h>

#define RPM_RWGX        0x78677772u     /* "rwgx": SM6375 GPU GX rail */
#define RPM_VLVL        0x6c766c76u     /* "vlvl": corner voltage level */

void hakios_rpm_glink_init(void);
void hakios_rpm_glink_quiesce(void);
bool hakios_rpm_glink_ready(void);
bool hakios_rpm_glink_vote(uint32_t type, uint32_t id, uint32_t key, uint32_t value);
bool hakios_rpm_glink_enable_wcn(void);

#endif /* _HAKIOS_RPM_GLINK_H */
