#ifndef HW4_JUDGE_DELAY_H
#define HW4_JUDGE_DELAY_H

#include "registry.h"
#include <stdbool.h>

void delay_configure(void);
bool delay_active(void);
uint64_t delay_mix(uint64_t seed, enum hook_kind kind, int order, int bowl);
void delay_ingredient(struct invocation call);

#endif
