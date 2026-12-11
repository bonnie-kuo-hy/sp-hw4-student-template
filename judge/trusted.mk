# Public-only trusted build rules; synced from the shared accepted build.
.DEFAULT_GOAL := normal

CC := gcc
OBJCOPY ?= objcopy
BUILD_DIR ?= build
TPOOL_DIR ?=
PYTHON ?= python3

BASE_CFLAGS := -std=c11 -O2 -g -Wall -Wextra -pthread
KITCHEN_INCLUDE := assignment/include
KITCHEN_SOURCE := assignment/kitchen
INSTRUMENT := judge/instrumentation
COMMON_INCLUDES := -I$(KITCHEN_INCLUDE) -I$(KITCHEN_SOURCE)
DRIVER_INCLUDES := $(COMMON_INCLUDES) -Ijudge/drivers -I$(INSTRUMENT)
CANDIDATE := $(BUILD_DIR)/candidate
NORMAL := $(BUILD_DIR)/normal
INSTRUMENTED := $(BUILD_DIR)/instrumented
FOUNDATION := $(BUILD_DIR)/foundation
STAGE := $(BUILD_DIR)/build-stage
STUDENT_WRAPS := pthread_join pthread_detach pthread_tryjoin_np pthread_timedjoin_np pthread_clockjoin_np \
	sleep usleep sched_yield nanosleep clock_nanosleep pthread_cond_timedwait
STUDENT_WRAPS += pthread_cond_wait
MULTI_PLAN_SOURCE := judge/tests/public/g4/multi_plans.c
MULTI_SOURCES := judge/drivers/multi.c $(MULTI_PLAN_SOURCE)

.PHONY: resource-launcher
resource-launcher:
	mkdir -p "$(BUILD_DIR)"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) judge/runner/resource_launcher.c -o "$(BUILD_DIR)/resource-launcher"

.PHONY: normal instrumented candidate
normal: candidate
	@printf '%s\n' trusted_normal > "$(STAGE)"
	mkdir -p "$(NORMAL)"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(COMMON_INCLUDES) -c $(KITCHEN_SOURCE)/compute.c -o "$(NORMAL)/compute.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(COMMON_INCLUDES) -c $(KITCHEN_SOURCE)/kitchen.c -o "$(NORMAL)/kitchen.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -Iassignment/starter -c assignment/driver/main.c -o "$(NORMAL)/main.o"
	@printf '%s\n' link_normal > "$(STAGE)"
	$(CC) $(LDFLAGS) -pthread "$(NORMAL)/main.o" "$(NORMAL)/compute.o" "$(NORMAL)/kitchen.o" "$(CANDIDATE)/tpool.o" -o "$(NORMAL)/hw4"
	@printf '%s\n' done_normal > "$(STAGE)"

instrumented: candidate
	@printf '%s\n' trusted_instrumented > "$(STAGE)"
	mkdir -p "$(INSTRUMENTED)"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(COMMON_INCLUDES) -c $(KITCHEN_SOURCE)/compute.c -o "$(INSTRUMENTED)/compute.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -c $(INSTRUMENT)/kitchen.c -o "$(INSTRUMENTED)/kitchen.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -c $(INSTRUMENT)/registry.c -o "$(INSTRUMENTED)/registry.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -c $(INSTRUMENT)/evidence.c -o "$(INSTRUMENTED)/evidence.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -Iassignment/starter -DHW4_INSTRUMENTED -c assignment/driver/main.c -o "$(INSTRUMENTED)/main.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -c $(INSTRUMENT)/gate.c -o "$(INSTRUMENTED)/gate.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -c $(INSTRUMENT)/delay.c -o "$(INSTRUMENTED)/delay.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -c $(INSTRUMENT)/idle.c -o "$(INSTRUMENTED)/idle.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -c judge/drivers/scenario.c -o "$(INSTRUMENTED)/scenario.o"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -c judge/drivers/progress.c -o "$(INSTRUMENTED)/progress.o"
	@printf '%s\n' link_instrumented > "$(STAGE)"
	$(LD) -r $(foreach name,$(STUDENT_WRAPS),--wrap=$(name)) "$(CANDIDATE)/tpool.o" -o "$(INSTRUMENTED)/candidate-wrap.o"
	$(OBJCOPY) $(foreach name,$(STUDENT_WRAPS),--redefine-sym __wrap_$(name)=judge_student_$(name)) \
	    "$(INSTRUMENTED)/candidate-wrap.o" "$(INSTRUMENTED)/candidate.o"
	$(CC) $(LDFLAGS) -pthread -Wl,--wrap=pthread_create "$(INSTRUMENTED)/main.o" "$(INSTRUMENTED)/compute.o" \
	    "$(INSTRUMENTED)/kitchen.o" "$(INSTRUMENTED)/registry.o" "$(INSTRUMENTED)/evidence.o" "$(INSTRUMENTED)/gate.o" "$(INSTRUMENTED)/delay.o" "$(INSTRUMENTED)/idle.o" "$(INSTRUMENTED)/scenario.o" "$(INSTRUMENTED)/progress.o" "$(INSTRUMENTED)/candidate.o" -o "$(INSTRUMENTED)/hw4"
	@printf '%s\n' done_instrumented > "$(STAGE)"

.PHONY: normal-multi instrumented-multi
normal-multi: normal
	@printf '%s\n' link_normal_multi > "$(STAGE)"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -Iassignment/starter $(MULTI_SOURCES) \
	    "$(NORMAL)/compute.o" "$(NORMAL)/kitchen.o" "$(CANDIDATE)/tpool.o" $(LDFLAGS) -o "$(NORMAL)/multi"
	@printf '%s\n' done_normal_multi > "$(STAGE)"

instrumented-multi: instrumented
	@printf '%s\n' link_instrumented_multi > "$(STAGE)"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) $(DRIVER_INCLUDES) -Iassignment/starter -DHW4_INSTRUMENTED \
	    $(MULTI_SOURCES) judge/drivers/multi_control.c $(LDFLAGS) -Wl,--wrap=pthread_create \
	    $(addprefix $(INSTRUMENTED)/,compute.o kitchen.o registry.o evidence.o gate.o delay.o idle.o scenario.o progress.o candidate.o) \
	    -o "$(INSTRUMENTED)/multi"
	@printf '%s\n' done_instrumented_multi > "$(STAGE)"

candidate:
	@test -n "$(TPOOL_DIR)" || { printf '%s\n' 'Set TPOOL_DIR to the directory containing tpool.c and tpool.h.' >&2; exit 1; }
	mkdir -p "$(CANDIDATE)"
	@printf '%s\n' staging > "$(STAGE)"
	cp "$(TPOOL_DIR)/tpool.c" "$(TPOOL_DIR)/tpool.h" "$(CANDIDATE)"
	@printf '%s\n' candidate_compile > "$(STAGE)"
	$(CC) $(BASE_CFLAGS) $(CFLAGS) -I$(KITCHEN_INCLUDE) -include "$(KITCHEN_INCLUDE)/kitchen.h" -c "$(CANDIDATE)/tpool.c" -o "$(CANDIDATE)/tpool.o"

