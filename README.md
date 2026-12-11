# SP2026 HW4 — Shisa's Ramen Shop

The complete scored public Judge is included in the December 11, 2026 release. The soft deadline is December 26 at 23:59 and the hard deadline is December 31 at 23:59, Taiwan time (UTC+8). The course announcement gives the submission and late-credit rules.

Use the course Linux workstation with GCC (C11 and pthread support), GNU Make, GNU binutils `objcopy`, and Python 3.11 or newer. `make submission` also needs the `zip` and `unzip` utilities. The assignment specification is distributed separately through the approved course release channel; this template does not include a final specification PDF.

Edit `tpool.c` and `tpool.h` to implement the required thread pool API. The included starter builds but is unfinished. Keep copies of your own `tpool.c` and `tpool.h` when updating this template later, so an update does not overwrite your work.

- `make` builds the normal `./hw4` program.
- `./hw4 < input.in` runs the Standard Driver using the input grammar in the assignment specification.
- `make test-basic` keeps the six ordinary input/output checks. `make test` runs the complete scored public suite and reports a public self-test score normalized to 100. `make list-tests` lists the public cases; `make test CASE=G4-01` runs one case and reports no complete-suite score.
- `make test CASE=G4-01 TRACE=1` adds one bounded, unscored trace execution of the selected case. It leaves the case factor and retry count unchanged; inspect the reported trace record path for details.
- G4-01 also runs an ASan/LSan memory diagnostic when available. Memory diagnostics do **not** contribute to the numeric score. A leak warning can accompany 100/100; please correct detected memory defects. C7 remains an assignment requirement. If the sanitizer is unavailable, the runner explains why and continues safe ordinary scoring. A skipped or failed diagnostic is never reported as a pass.
- `make submission` creates the approved ZIP after you set `STUDENT_ID` in `Makefile` to your lowercase student ID. It contains one matching top-level directory with only `tpool.c` and `tpool.h`.
- `make clean` removes `hw4` and `build/`. It leaves the submission ZIP in place.

The basic suite runs each case three times by default with a five-second **local diagnostic watchdog** per run. For local debugging, you may use `make test-basic TEST_TIMEOUT=10 TEST_REPEAT=1`. These settings are not formal grading resource limits. Crashes, nonzero exits, output mismatches and diagnostic timeouts fail the basic check.

The scored public runner retains per-attempt records under `build/public-runs/`. An ordinary unresolved run may receive one retry with the same case and seed; an unresolved score is shown as pending, never as definitive 100/100. Numeric penalties use reliable evidence from scored executions; public tests cannot detect every possible violation. Memory warnings alone do not change the numeric score. Direct `python3 -m judge.runner.public` returns exit 0 for a resolved 100/100, 1 for a resolved lower score, and 2 for configuration errors or unresolved ordinary evidence. GNU Make returns 0 for a successful `make test` and a nonzero status otherwise; consult the displayed verdict and detailed records to distinguish lower scores from pending results. A public score is neither a final course grade nor proof of complete specification compliance.
