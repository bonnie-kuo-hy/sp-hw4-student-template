# SP 2026 HW4 - Shisa's Ramen Shop
#
#   make             build ./hw4 from your tpool.c / tpool.h
#   make test-basic  build, then run six basic output checks
#   make test        run the complete scored public self-test
#   make test CASE=ID run one public case without a full-suite score
#   make list-tests list scored public cases
#   make submission  pack <student_id>.zip for NTU COOL
#   make clean       remove build outputs
#
# Fill in your student ID in lowercase before running `make submission`,
# e.g.  STUDENT_ID := r15922177
STUDENT_ID :=

# ---------------------------------------------------------------------------
# You should not need to change anything below this line. The formal Judge
# uses TA-controlled build rules and separate trusted/instrumented paths.
# This template keeps compatible baseline GCC/C11/pthread compilation flags.
# ---------------------------------------------------------------------------

CC     := gcc
CFLAGS := -std=c11 -O2 -g -Wall -Wextra -pthread
LDLIBS := -pthread

BUILD  := build
BIN    := hw4
OBJS   := $(BUILD)/tpool.o $(BUILD)/kitchen.o $(BUILD)/compute.o $(BUILD)/main.o

# Local diagnostic watchdog and repetitions for basic output checking only.
TEST_DIR     := tests/public
TEST_TIMEOUT ?= 5
TEST_REPEAT  ?= 3

.PHONY: all test test-basic list-tests submission clean
.DEFAULT_GOAL := all

all: $(BIN)

$(BIN): $(OBJS)
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

# Compile tpool.c with baseline flags compatible with the trusted build.
$(BUILD)/tpool.o: tpool.c tpool.h kitchen.h | $(BUILD)
	$(CC) $(CFLAGS) -I. -include kitchen.h -c $< -o $@

$(BUILD)/kitchen.o: kitchen.c kitchen.h compute.h | $(BUILD)
	$(CC) $(CFLAGS) -I. -c $< -o $@

$(BUILD)/compute.o: compute.c compute.h | $(BUILD)
	$(CC) $(CFLAGS) -I. -c $< -o $@

$(BUILD)/main.o: main.c boundary.h tpool.h kitchen.h | $(BUILD)
	$(CC) $(CFLAGS) -I. -c $< -o $@

$(BUILD):
	@mkdir -p $@

test:
	@PYTHONDONTWRITEBYTECODE=1 python3 -m judge.runner.public --candidate . --artifacts build/public-runs $(if $(strip $(CASE)),--case '$(CASE)',) $(if $(filter 1,$(TRACE)),--trace,)

list-tests:
	@PYTHONDONTWRITEBYTECODE=1 python3 -m judge.runner.public --list

test-basic: $(BIN)
	@sh tests/run_public.sh ./$(BIN) $(TEST_DIR) $(TEST_TIMEOUT) $(TEST_REPEAT)

submission:
	@if [ -z "$(STUDENT_ID)" ]; then \
	    echo "error: set STUDENT_ID at the top of the Makefile first, e.g. STUDENT_ID := r15922177" >&2; \
	    exit 1; \
	fi
	@if ! printf '%s' "$(STUDENT_ID)" | grep -Eq '^[a-z0-9]+$$'; then \
	    echo "error: STUDENT_ID '$(STUDENT_ID)' must contain only lowercase letters and digits, e.g. r15922177" >&2; \
	    exit 1; \
	fi
	@for f in tpool.c tpool.h; do \
	    [ -f "$$f" ] || { echo "error: $$f not found" >&2; exit 1; }; \
	done
	@rm -rf $(BUILD)/submission "$(STUDENT_ID).zip"
	@mkdir -p $(BUILD)/submission/$(STUDENT_ID)
	@cp tpool.c tpool.h $(BUILD)/submission/$(STUDENT_ID)/
	@cd $(BUILD)/submission && zip -q -X -r "../../$(STUDENT_ID).zip" "$(STUDENT_ID)"
	@rm -rf $(BUILD)/submission
	@echo "Created $(STUDENT_ID).zip:"
	@unzip -l "$(STUDENT_ID).zip"
	@echo "Upload $(STUDENT_ID).zip to NTU COOL."

clean:
	rm -rf $(BUILD) $(BIN)
