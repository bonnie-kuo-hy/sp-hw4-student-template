#include "compute.h"

#include <limits.h>

_Static_assert(INT_MAX >= INT32_MAX, "int must represent the full order ID range");

#define INGREDIENT_ROUNDS UINT32_C(4096)

static uint64_t mix64(uint64_t x)
{
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

uint64_t ingredient_seed(enum ingredient_domain domain, uint32_t order_id,
                         uint32_t index)
{
    return ((uint64_t)domain << 62) | ((uint64_t)order_id << 31) | (uint64_t)index;
}

uint64_t compute_ingredient(uint64_t seed)
{
    uint64_t x = seed;
    for (uint32_t i = 0; i < INGREDIENT_ROUNDS; ++i)
        x = mix64(x + UINT64_C(0x9e3779b97f4a7c15));
    return x;
}

uint64_t compute_result(uint64_t noodle, uint64_t soup, uint64_t topping)
{
    uint64_t x = mix64(noodle ^ UINT64_C(0x5345525645000000));
    x = mix64(x ^ soup);
    return mix64(x ^ topping);
}
