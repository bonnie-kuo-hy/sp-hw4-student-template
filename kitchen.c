#include "kitchen.h"
#include "compute.h"

Noodle cook_noodle(const Order *o, int bowl_id)
{
    return compute_ingredient(ingredient_seed(NOODLE_DOMAIN,
                                              (uint32_t)o->order_id,
                                              (uint32_t)bowl_id));
}

Soup brew_soup(const Order *o)
{
    return compute_ingredient(ingredient_seed(SOUP_DOMAIN,
                                              (uint32_t)o->order_id,
                                              (uint32_t)o->soup_type));
}

Topping cut_topping(const Order *o, int bowl_id)
{
    return compute_ingredient(ingredient_seed(TOPPING_DOMAIN,
                                              (uint32_t)o->order_id,
                                              (uint32_t)bowl_id));
}

void serve(Order *o, int bowl_id, Noodle n, Soup s, Topping t)
{
    o->result[bowl_id] = compute_result(n, s, t);
}
