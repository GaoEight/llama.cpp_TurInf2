#ifndef EXP2_HMX_POWER_HOOK_H
#define EXP2_HMX_POWER_HOOK_H

#include <HAP_power.h>

int exp2_hap_power_set(void * ctx, HAP_power_request_t * request);

#define HAP_power_set exp2_hap_power_set

#endif
