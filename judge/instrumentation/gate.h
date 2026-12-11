#ifndef HW4_JUDGE_GATE_H
#define HW4_JUDGE_GATE_H

#include "evidence.h"
#include "registry.h"

enum gate_state { GATE_ARMED, GATE_BLOCKED, GATE_RELEASED, GATE_ABORTED };

struct gate_target {
    uint64_t pool;
    int order, bowl;
    enum hook_kind kind;
};

struct gate_call {
    struct gate_target target;
    uint64_t batch, generation, invocation, thread;
};

struct ingredient_gate {
    struct gate_target target;
    struct gate_call call;
    uint64_t id, blocked_at;
    enum gate_state state;
};

struct gate_controller {
    pthread_t thread;
    void *(*run)(void *);
    void *arg;
    bool ready;
};

/* Observation operations suffixed _locked run under the same mutex.
   Registry may acquire this mutex, never the reverse. Evidence writes
   and all student APIs run outside both locks. */
void gate_enable(void);
bool gate_enabled(void);
void gate_lock(void);
void gate_unlock(void);
uint64_t gate_now(void);
uint64_t gate_deadline(uint64_t now, unsigned milliseconds);
bool gate_wait_until_locked(uint64_t deadline);
void gate_notify_locked(void);
struct ingredient_gate *gate_arm_locked(struct gate_target target, struct event *frame);
void gate_open_locked(struct ingredient_gate *gate, bool abort, const char *reason,
                      struct event *frame);
void gate_ingredient(struct gate_call call);
int gate_controller_start(struct gate_controller *controller, void *(*run)(void *),
                          void *arg, uint64_t deadline);

#endif
