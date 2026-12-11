#define _POSIX_C_SOURCE 200809L
#include "multi_plan.h"
#include "boundary.h"
#include "idle.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The largest batch in the frozen typed plans has two orders in one pool. */
enum { BATCH_ORDERS = 2 };

struct batch_entry {
    Order *original;
    Order snapshot;
};

struct pool_slot {
    struct tpool *handle;
    struct batch_entry orders[BATCH_ORDERS];
    size_t count;
    bool synced;
#ifdef HW4_INSTRUMENTED
    uint64_t generation, batch, idle_window;
#endif
};

static _Noreturn void driver_failure(const char *reason)
{
    fprintf(stderr, "multi driver: %s\n", reason);
    judge_driver_error();
    exit(EXIT_FAILURE);
}

static char slot_name(enum multi_slot slot)
{
    return slot == POOL_A ? 'A' : 'B';
}

static int print_action(const struct multi_action *action)
{
    char slot = slot_name(action->slot);
    switch (action->kind) {
    case MULTI_INIT:
        return printf("init %c %d\n", slot, action->value.workers);
    case MULTI_ORDER:
        return printf("order %c %d %d %d\n", slot, action->value.order.id,
                      action->value.order.soup, action->value.order.bowls);
    case MULTI_SYNC:
        return printf("sync %c\n", slot);
    case MULTI_DESTROY_POOL:
        return printf("destroy %c\n", slot);
    case MULTI_OBSERVE:
        if (action->value.second == NO_POOL)
            return printf("observe %c\n", slot);
        return printf("observe %c %c\n", slot, slot_name(action->value.second));
    case MULTI_IDLE:
        return printf("idle %d %d\n", JUDGE_IDLE_SETTLE_MS, JUDGE_IDLE_MEASURE_MS);
    case MULTI_ARM:
        return printf("arm %c %d soup\n", slot, action->value.target_id);
    case MULTI_AWAIT:
        return printf("await %c %d\n", slot, action->value.target_id);
    case MULTI_RELEASE:
        return printf("release %c %d\n", slot, action->value.target_id);
    }
    return -1;
}

static int print_plan(const struct multi_plan *plan)
{
    for (size_t i = 0; i < plan->count; ++i) {
        if (print_action(&plan->actions[i]) < 0)
            return EXIT_FAILURE;
    }
    return fflush(stdout) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

static void order(struct pool_slot *slot, const struct multi_action *action)
{
    if (!slot->handle || slot->count == BATCH_ORDERS)
        driver_failure("invalid order action");
    Order *original = malloc(sizeof(*original));
    uint64_t *results = malloc((size_t)action->value.order.bowls * sizeof(*results));
    if (!original || !results) {
        free(original);
        free(results);
        driver_failure("cannot allocate order");
    }
    *original = (Order){action->value.order.id, action->value.order.soup,
                        action->value.order.bowls, results};
    slot->orders[slot->count++] = (struct batch_entry){original, *original};
    driver_order(slot->handle, original);
}

static int compare_ids(const void *left, const void *right)
{
    const struct batch_entry *a = left;
    const struct batch_entry *b = right;
    int x = a->snapshot.order_id, y = b->snapshot.order_id;
    return (x > y) - (x < y);
}

static void synchronize(struct pool_slot *slot)
{
    if (!slot->handle)
        driver_failure("invalid sync action");
    driver_sync(slot->handle);
    if (slot->count > 1)
        qsort(slot->orders, slot->count, sizeof(slot->orders[0]), compare_ids);
    for (size_t i = 0; i < slot->count; ++i) {
        const Order *view = &slot->orders[i].snapshot;
        for (int bowl = 0; bowl < view->num_bowls; ++bowl) {
            if (printf("%d %d %016" PRIx64 "\n", view->order_id, bowl, view->result[bowl]) < 0)
                driver_failure("cannot write order results");
        }
    }
    if (fflush(stdout))
        driver_failure("cannot flush order results");
    for (size_t i = 0; i < slot->count; ++i) {
        struct batch_entry *entry = &slot->orders[i];
        judge_retire(entry->original);
        free(entry->snapshot.result);
        free(entry->original);
    }
#ifdef HW4_INSTRUMENTED
    multi_retired(slot->generation, slot->batch);
    ++slot->batch;
    if (slot->count && slot->idle_window) {
        judge_idle_wakeup(slot->idle_window, slot->generation, true);
        slot->idle_window = 0;
    }
#endif
    slot->synced = true;
    slot->count = 0;
}

#ifdef HW4_INSTRUMENTED
static void idle(const struct multi_plan *plan, struct pool_slot slots[2])
{
    uint64_t generations[2];
    size_t count = 0;
    bool after_sync = true;
    for (unsigned i = 0; i < 2; ++i) {
        if (slots[i].handle) {
            if (slots[i].idle_window)
                driver_failure("idle window has no intervening work");
            generations[count++] = slots[i].generation;
            after_sync &= slots[i].synced;
        }
    }
    uint64_t window = judge_idle_measure(plan->id, generations, count, after_sync);
    for (unsigned i = 0; i < 2; ++i) {
        if (slots[i].handle)
            slots[i].idle_window = window;
    }
}
#else
static void idle(void)
{
    struct timespec duration = {0, (JUDGE_IDLE_SETTLE_MS + JUDGE_IDLE_MEASURE_MS) * 1000000L};
    struct timespec remaining;
    int error;
    while ((error = clock_nanosleep(CLOCK_MONOTONIC, 0, &duration, &remaining)) == EINTR)
        duration = remaining;
    if (error)
        driver_failure("cannot wait for idle diagnostic");
}
#endif

static void execute(const struct multi_plan *plan)
{
    struct pool_slot slots[2] = {0};
    for (size_t i = 0; i < plan->count; ++i) {
        const struct multi_action *action = &plan->actions[i];
        struct pool_slot *slot = action->slot == NO_POOL ? NULL : &slots[action->slot];
        switch (action->kind) {
        case MULTI_INIT:
            if (slot->handle)
                driver_failure("pool slot is already active");
            *slot = (struct pool_slot){.handle = driver_init(action->value.workers)};
            if (!slot->handle)
                driver_failure("cannot initialize pool");
#ifdef HW4_INSTRUMENTED
            slot->generation = judge_pool_generation(slot->handle);
            slot->batch = 1;
#endif
            break;
        case MULTI_ORDER:
            order(slot, action);
            break;
        case MULTI_SYNC:
            synchronize(slot);
            break;
        case MULTI_DESTROY_POOL:
            if (!slot->handle || !slot->synced || slot->count)
                driver_failure("cannot destroy a missing pool or unsynchronized batch");
            driver_destroy(slot->handle);
            slot->handle = NULL;
            break;
        case MULTI_IDLE:
#ifdef HW4_INSTRUMENTED
            idle(plan, slots);
#else
            idle();
#endif
            break;
        case MULTI_OBSERVE:
#ifdef HW4_INSTRUMENTED
            if (action->value.second != NO_POOL)
                judge_multi_observe(slot->generation, slots[action->value.second].generation);
#endif
            break;
        case MULTI_ARM:
#ifdef HW4_INSTRUMENTED
            multi_arm(plan->control, slot->generation, action->value.target_id,
                      slots[action->slot == POOL_A ? POOL_B : POOL_A].generation);
#endif
            break;
        case MULTI_AWAIT:
#ifdef HW4_INSTRUMENTED
            multi_await();
#endif
            break;
        case MULTI_RELEASE:
#ifdef HW4_INSTRUMENTED
            multi_release();
#endif
            break;
        }
    }
    if (slots[POOL_A].handle || slots[POOL_B].handle)
        driver_failure("scenario ended with an active pool");
#ifdef HW4_INSTRUMENTED
    if (slots[POOL_A].idle_window || slots[POOL_B].idle_window)
        driver_failure("scenario ended before idle wakeup");
    multi_finish();
#endif
}

int main(int argc, char **argv)
{
    bool export_plan = argc == 3 && strcmp(argv[1], "--plan") == 0;
    if (argc != 2 && !export_plan) {
        fputs("usage: multi [--plan] CASE\n", stderr);
        return EXIT_FAILURE;
    }
    const struct multi_plan *plan = judge_multi_plan(argv[export_plan ? 2 : 1]);
    if (!plan) {
        fputs("multi driver: unknown scenario\n", stderr);
        return EXIT_FAILURE;
    }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        fputs("multi driver: cannot configure SIGPIPE handling\n", stderr);
        return EXIT_FAILURE;
    }
    if (export_plan)
        return print_plan(plan);

    judge_start();
#ifdef HW4_INSTRUMENTED
    if (!judge_lifecycle_enabled())
        driver_failure("missing lifecycle observation");
#endif
    execute(plan);
    judge_finish();
    return EXIT_SUCCESS;
}
