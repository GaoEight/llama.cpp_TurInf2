#ifndef EXP4_HMX_POWER_HOOK_H
#define EXP4_HMX_POWER_HOOK_H

#include <HAP_power.h>

int exp4_hap_power_set(void * ctx, HAP_power_request_t * request);

#define HAP_power_set exp4_hap_power_set

#endif
