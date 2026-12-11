#ifndef HW4_JUDGE_EVIDENCE_H
#define HW4_JUDGE_EVIDENCE_H

#include <stdbool.h>
#include <stdint.h>

#define HW4_EVIDENCE_SCHEMA 2
#define HW4_POLICY_VERSION "IR-D-v1.3"
#define HW4_CHECK_SYNC_SAFETY "R9"
#define HW4_CHECK_POST_SYNC_ACCESS "R11"

struct event {
    unsigned length;
    char line[1536];
};

void evidence_open(void);
void evidence_prepare(struct event *event, bool trace, const char *type,
                      const char *fields, ...) __attribute__((format(printf, 4, 5)));
void evidence_send(const struct event *event);
uint64_t evidence_trace_dropped(void);
_Noreturn void evidence_failure(void);

#endif
