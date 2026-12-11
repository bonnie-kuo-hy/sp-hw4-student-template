#include "registry.h"
#include "compute.h"
#include "gate.h"
#include "delay.h"

static uint64_t ingredient(enum hook_kind kind, enum ingredient_domain domain,
                           const Order *order, int bowl)
{
    struct invocation call = judge_hook_enter(kind, order, bowl, NULL);
    gate_ingredient((struct gate_call){
        .target = {call.pool, call.order_id, call.bowl, call.kind},
        .batch = call.batch, .generation = call.generation,
        .invocation = call.id, .thread = call.gate_caller,
    });
    delay_ingredient(call);
    uint64_t value = compute_ingredient(ingredient_seed(domain, (uint32_t)call.order_id,
                                                       (uint32_t)call.index));
    judge_hook_complete(call, value);
    return value;
}

Noodle cook_noodle(const Order *o, int bowl_id)
{
    return ingredient(NOODLE, NOODLE_DOMAIN, o, bowl_id);
}

Soup brew_soup(const Order *o)
{
    return ingredient(SOUP, SOUP_DOMAIN, o, -1);
}

Topping cut_topping(const Order *o, int bowl_id)
{
    return ingredient(TOPPING, TOPPING_DOMAIN, o, bowl_id);
}

void serve(Order *o, int bowl_id, Noodle n, Soup s, Topping t)
{
    uint64_t supplied[] = {n, s, t};
    struct invocation call = judge_hook_enter(SERVE, o, bowl_id, supplied);
    judge_hook_complete(call, compute_result(n, s, t));
}
