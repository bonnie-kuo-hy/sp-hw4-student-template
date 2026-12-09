# HW4 initial student template

Use the course Linux workstation with GCC (C11 and pthread support), GNU Make, and Python 3. `make submission` also needs the `zip` and `unzip` utilities. The assignment specification is distributed separately through the approved course release channel; this template does not include a final specification PDF.

Edit `tpool.c` and `tpool.h` to implement the required thread pool API. The included starter builds but is unfinished. Keep copies of your own `tpool.c` and `tpool.h` when updating this template later, so an update does not overwrite your work.

- `make` builds the normal `./hw4` program.
- `./hw4 < input.in` runs the Standard Driver using the input grammar in the assignment specification.
- `make test-basic` runs six ordinary input/output checks. `make test` temporarily runs the same basic suite. Both compare exact stdout only; neither calculates a public Judge score or verifies every concurrency or implementation requirement. The complete public self-test will be provided separately and announced on NTU COOL.
- `make submission` creates the approved ZIP after you set `STUDENT_ID` in `Makefile` to your lowercase student ID. It contains one matching top-level directory with only `tpool.c` and `tpool.h`.
- `make clean` removes `hw4` and `build/`. It leaves the submission ZIP in place.

The basic suite runs each case three times by default with a five-second **local diagnostic watchdog** per run. For local debugging, you may use `make test-basic TEST_TIMEOUT=10 TEST_REPEAT=1`. These settings are not formal grading resource limits. Crashes, nonzero exits, output mismatches and diagnostic timeouts fail the basic check.
