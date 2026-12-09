#define _POSIX_C_SOURCE 200809L

#include "kitchen.h"
#include "boundary.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define WHITESPACE " \t\r\n\v\f"

struct batch_entry {
    Order *original;
    Order snapshot;
};

struct batch {
    struct batch_entry *orders;
    size_t count;
    size_t capacity;
};

struct seen_ids {
    uint32_t *keys;
    size_t count;
    size_t capacity;
};

static bool decimal(const char *token, int min, int max, int *value)
{
    if (token == NULL)
        return false;

    char *end;
    errno = 0;
    intmax_t parsed = strtoimax(token, &end, 10);
    if (end == token || *end != '\0' || errno == ERANGE ||
        parsed < min || parsed > max)
        return false;
    *value = (int)parsed;
    return true;
}

static bool parse_order(char *rest, Order *fields)
{
    return decimal(strtok_r(NULL, WHITESPACE, &rest), 0, INT32_MAX,
                   &fields->order_id) &&
           decimal(strtok_r(NULL, WHITESPACE, &rest), 0, INT32_MAX,
                   &fields->soup_type) &&
           decimal(strtok_r(NULL, WHITESPACE, &rest), 1, 1000,
                   &fields->num_bowls) &&
           strtok_r(NULL, WHITESPACE, &rest) == NULL;
}

/* Capacities are powers of two. Store ID + 1 so that zero marks an empty slot. */
static size_t find_key(const uint32_t *keys, size_t capacity, uint32_t key)
{
    uint64_t hash = key * UINT64_C(0x9e3779b97f4a7c15);
    size_t mask = capacity - 1;
    size_t slot = (size_t)(hash ^ (hash >> 32)) & mask;
    while (keys[slot] != 0 && keys[slot] != key)
        slot = (slot + 1) & mask;
    return slot;
}

static bool grow_ids(struct seen_ids *ids)
{
    if (ids->capacity > SIZE_MAX / sizeof(*ids->keys) / 2)
        return false;

    size_t capacity = ids->capacity ? 2 * ids->capacity : 16;
    uint32_t *keys = calloc(capacity, sizeof(*keys));
    if (keys == NULL)
        return false;
    for (size_t i = 0; i < ids->capacity; ++i) {
        uint32_t key = ids->keys[i];
        if (key != 0)
            keys[find_key(keys, capacity, key)] = key;
    }
    free(ids->keys);
    ids->keys = keys;
    ids->capacity = capacity;
    return true;
}

static const char *remember_id(struct seen_ids *ids, int order_id)
{
    if (ids->count == ids->capacity / 2 && !grow_ids(ids))
        return "cannot allocate order ID set";

    uint32_t key = (uint32_t)order_id + 1;
    size_t slot = find_key(ids->keys, ids->capacity, key);
    if (ids->keys[slot] != 0)
        return "duplicate order ID";
    ids->keys[slot] = key;
    ++ids->count;
    return NULL;
}

static bool reserve_order(struct batch *batch)
{
    if (batch->count < batch->capacity)
        return true;
    if (batch->capacity > SIZE_MAX / sizeof(*batch->orders) / 2)
        return false;

    size_t capacity = batch->capacity ? 2 * batch->capacity : 16;
    struct batch_entry *orders = realloc(batch->orders, capacity * sizeof(*orders));
    if (orders == NULL)
        return false;
    batch->orders = orders;
    batch->capacity = capacity;
    return true;
}

static Order *add_order(struct batch *batch, Order fields)
{
    size_t bowls = (size_t)fields.num_bowls;
    if (bowls > SIZE_MAX / sizeof(*fields.result) || !reserve_order(batch))
        return NULL;

    Order *order = malloc(sizeof(*order));
    if (order == NULL)
        return NULL;
    fields.result = malloc(bowls * sizeof(*fields.result));
    if (fields.result == NULL) {
        free(order);
        return NULL;
    }
    *order = fields;
    batch->orders[batch->count++] = (struct batch_entry){order, fields};
    return order;
}

static int compare_order_ids(const void *left, const void *right)
{
    const Order *a = &((const struct batch_entry *)left)->snapshot;
    const Order *b = &((const struct batch_entry *)right)->snapshot;
    return (a->order_id > b->order_id) - (a->order_id < b->order_id);
}

static bool print_batch(struct batch *batch)
{
    if (batch->count > 1)
        qsort(batch->orders, batch->count, sizeof(*batch->orders), compare_order_ids);

    for (size_t j = 0; j < batch->count; ++j) {
        const Order *o = &batch->orders[j].snapshot;
        for (int i = 0; i < o->num_bowls; ++i) {
            if (printf("%d %d %016" PRIx64 "\n", o->order_id, i,
                       o->result[i]) < 0)
                return false;
        }
    }
    return fflush(stdout) == 0;
}

static void free_batch(struct batch *batch)
{
    for (size_t i = 0; i < batch->count; ++i) {
        judge_retire(batch->orders[i].original);
        free(batch->orders[i].snapshot.result);
        free(batch->orders[i].original);
    }
    batch->count = 0;
}

int main(void)
{
    struct tpool *pool = NULL;
    struct batch batch = {0};
    struct seen_ids ids = {0};
    char *line = NULL;
    size_t line_capacity = 0;
    const char *error = NULL;
    bool synchronized = false;

    /* A closed output pipe is a write error and must take the cleanup path. */
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        fputs("driver: cannot configure SIGPIPE handling\n", stderr);
        return EXIT_FAILURE;
    }

    judge_start();
    for (;;) {
        ssize_t length = getline(&line, &line_capacity, stdin);
        if (ferror(stdin) || (length < 0 && !feof(stdin))) {
            error = "cannot read input";
            break;
        }
        if (length < 0) {
            if (pool == NULL)
                error = "missing worker count";
            else if (!synchronized)
                error = "input must end with sync";
            break;
        }
        if (memchr(line, '\0', (size_t)length) != NULL) {
            error = "embedded NUL in input";
            break;
        }

        char *rest;
        char *command = strtok_r(line, WHITESPACE, &rest);
        if (command == NULL)
            continue;

        if (pool == NULL) {
            int workers;
            if (!decimal(command, 1, 32, &workers) ||
                strtok_r(NULL, WHITESPACE, &rest) != NULL) {
                error = "expected a worker count in [1, 32]";
                break;
            }
            pool = driver_init(workers);
            if (pool == NULL) {
                error = "cannot initialize thread pool";
                break;
            }
        } else if (strcmp(command, "order") == 0) {
            Order fields = {0};
            if (!parse_order(rest, &fields)) {
                error = "expected order <ID 0..2147483647> <type 0..2147483647> <bowls 1..1000>";
                break;
            }
            error = remember_id(&ids, fields.order_id);
            if (error != NULL)
                break;
            Order *order = add_order(&batch, fields);
            if (order == NULL) {
                error = "cannot allocate order or batch";
                break;
            }
            driver_order(pool, order);
            synchronized = false;
        } else if (strcmp(command, "sync") == 0) {
            if (strtok_r(NULL, WHITESPACE, &rest) != NULL) {
                error = "sync takes no arguments";
                break;
            }
            driver_sync(pool);
            synchronized = true;
            if (!print_batch(&batch)) {
                error = "cannot write results";
                break;
            }
            free_batch(&batch);
        } else {
            error = "expected order or sync";
            break;
        }
    }

    if (error != NULL)
        fprintf(stderr, "driver: %s\n", error);

    if (pool != NULL) {
        if (!synchronized)
            driver_sync(pool);
        free_batch(&batch);
        driver_destroy(pool);
    }
    free(batch.orders);
    free(ids.keys);
    free(line);
    if (error != NULL) {
        judge_driver_error();
        return EXIT_FAILURE;
    }
    judge_finish();
    return EXIT_SUCCESS;
}
