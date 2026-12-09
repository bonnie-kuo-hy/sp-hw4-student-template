/*
 * kitchen.h - Shisa's Ramen Shop (SP 2026 HW4)
 *
 * DO NOT MODIFY THIS FILE.
 * The judge builds your code with its own copy of kitchen.h and kitchen.c,
 * so any change you make here is ignored during grading.
 *
 * All four kitchen functions are thread-safe: they may be called
 * concurrently by several worker threads, even for different bowls of the
 * same order. You do not need a lock around them.
 *
 * Bowl IDs are zero-based (0 .. num_bowls - 1). Ingredient values may be any
 * uint64_t value, including zero. Do not assume any particular order in which
 * the ingredient functions finish.
 */
#ifndef HW4_KITCHEN_H
#define HW4_KITCHEN_H

#include <stdint.h>

typedef uint64_t Noodle, Soup, Topping;

typedef struct {
    int order_id;       /* unique among all orders */
    int soup_type;      /* only affects the value of the soup */
    int num_bowls;      /* 1 <= num_bowls <= 1000 */
    uint64_t *result;   /* length num_bowls, written by serve() */
} Order;

/* Call exactly once per bowl. */
Noodle cook_noodle(const Order *o, int bowl_id);

/*
 * Call exactly once per order. The pot is shared by all bowls of `o`:
 * reuse the returned value for every bowl. Different orders never share a
 * pot, even with the same soup_type.
 */
Soup brew_soup(const Order *o);

/* Call exactly once per bowl. */
Topping cut_topping(const Order *o, int bowl_id);

/*
 * Call exactly once per bowl, only after the noodles and toppings of
 * bowl `bowl_id` and the soup of `o` have all been returned.
 * Writes o->result[bowl_id].
 */
void serve(Order *o, int bowl_id, Noodle n, Soup s, Topping t);

#endif /* HW4_KITCHEN_H */
