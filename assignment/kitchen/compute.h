#ifndef HW4_COMPUTE_H
#define HW4_COMPUTE_H

#include <stdint.h>

enum ingredient_domain {
    NOODLE_DOMAIN = 0,
    SOUP_DOMAIN = 1,
    TOPPING_DOMAIN = 2
};

/* Both identity fields are in [0, INT32_MAX]. */
uint64_t ingredient_seed(enum ingredient_domain domain, uint32_t order_id,
                         uint32_t index);
uint64_t compute_ingredient(uint64_t seed);
uint64_t compute_result(uint64_t noodle, uint64_t soup, uint64_t topping);

#endif
