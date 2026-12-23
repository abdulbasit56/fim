# File Integrity Monitor (`fim`)

**CSC322 Operating Systems Lab: Project #26**

`fim` is a small C program for Linux that watches a list of important files and detects unauthorized changes. It records a metadata snapshot of each file using `stat()` and `fstat()`. The snapshot covers the **inode number, size, modification time, permission bits and owner**. Later it re-scans the files and compares. Every difference is reported as an **alert on `stderr`** and appended to **`fim.log`** with a timestamp.

The re-scan runs in parallel on several **POSIX threads**. One **mutex** keeps the alert output from different threads from mixing.

It detects:

| Alert | Meaning |
|-------|---------|
| `MODIFIED` | size or modification time changed (content was edited) |
| `PERMISSIONS CHANGED` | permission bits changed, e.g. `0644 -> 0777` |
| `INODE CHANGED` | the file was replaced by a different file with the same name |
| `OWNER CHANGED` | owner uid or group gid changed |
| `DELETED / MISSING` | the file no longer exists |

---

## Requirements

- Linux, or WSL (Windows Subsystem for Linux) with Ubuntu
- `gcc`, `make`, `bash` (on Ubuntu: `sudo apt install build-essential`)

> **WSL users:** copy the project into the Linux filesystem (e.g. `cp -r file-integrity-monitor ~/` then `cd ~/file-integrity-monitor`). On Windows drives (`/mnt/c`, `/mnt/e`), `chmod` and owners may not behave like a real Linux filesystem, and the permission test can fail.

For a full walkthrough (copying to Linux, installing tools, building, testing, demo and screenshots), see [docs/linux_run_guide.md](docs/linux_run_guide.md).

## Build

```bash
make            # compiles with: gcc -Wall -Wextra -std=gnu99 -pthread
make test       # builds, then runs the 11 automated tests
make clean      # removes fim, baseline.db, fim.log and test scratch files
```

## Usage

```
./fim init    <watchlist>                    # create baseline.db from the watch list
./fim check   <watchlist> [-t N]             # compare once against baseline.db, then exit
./fim monitor <watchlist> <seconds> [-t N]   # re-check every <seconds> until Ctrl+C
./fim update  <watchlist>                    # accept the current state as the new baseline
```

- `-t N`: number of worker threads, 1 to 16 (default 4). The program never uses more threads than there are files.
- **Exit codes:** `0` = no changes, `1` = changes detected, `2` = error (bad arguments, no baseline, ...).

### Watch list format

A plain text file with one path per line. Blank lines and lines starting with `#` are ignored:

```
# files to protect
testdata/config.conf
testdata/users.txt
```

### Files created

| File | Contents |
|------|----------|
| `baseline.db` | one line per file, tab-separated: `path inode size mtime mode uid gid` (mode in octal) |
| `fim.log` | every alert, appended, `[YYYY-MM-DD HH:MM:SS] ALERT ...` |

## Demo (example session)

The numbers below (inodes, times, uids) are examples; yours will differ.

```text
$ ./fim init watchlist.txt
Baseline created: 4 of 4 file(s) recorded in baseline.db

$ ./fim check watchlist.txt
Scanning 4 file(s) with 4 thread(s)...
Result: OK - all 4 file(s) match the baseline.

$ echo "max_users=9999" >> testdata/config.conf
$ chmod 777 testdata/backup.sh
$ rm testdata/notes.txt

$ ./fim check watchlist.txt -t 2
Scanning 4 file(s) with 2 thread(s)...
[2026-12-20 20:41:07] ALERT MODIFIED: testdata/config.conf (size 74 -> 89, mtime 1797778800 -> 1797779467)
[2026-12-20 20:41:07] ALERT PERMISSIONS CHANGED: testdata/backup.sh (0644 -> 0777)
[2026-12-20 20:41:07] ALERT DELETED / MISSING: testdata/notes.txt
Result: 3 change(s) detected (see stderr and fim.log).
$ echo $?
1
```

Monitor mode (press Ctrl+C to stop):

```text
$ ./fim monitor watchlist.txt 2
Monitoring 4 file(s) every 2 second(s). Press Ctrl+C to stop.

--- Scan #1 ---
Scanning 4 file(s) with 4 thread(s)...
Scan #1: OK (0 change(s))
...
^C
Stopped by Ctrl+C. Summary: 5 scan(s), 1 alert(s) in total.
```

Note: monitor keeps comparing against the same baseline, so a change is reported again on **every** scan until you run `./fim update watchlist.txt`.

To restore the demo files after playing with them, undo your changes by hand (e.g. `chmod 644 testdata/backup.sh`, recreate `notes.txt`) and run `./fim update watchlist.txt`.

## Running the tests

```bash
make test 2>&1 | tee docs/test_results.txt
```

The script `tests/run_tests.sh` works only inside `testdata/work/` (created and deleted automatically) and prints `PASS`/`FAIL` for 11 cases: the five alert types, three edge cases (missing path at init, empty/commented watch list, no baseline), and three threading cases (`-t 1` vs `-t 4` give the same alerts, 20 simultaneous alerts with `-t 8` produce 20 complete log lines, and `-t` limits/invalid values).

## Project layout

```
file-integrity-monitor/
├── fim.c                 # the whole program (commented)
├── Makefile              # all, test, clean
├── watchlist.txt         # sample watch list (testdata/ files only)
├── testdata/             # small demo files
├── tests/run_tests.sh    # automated tests (11 cases)
├── docs/
│   ├── design.md         # design document + diagrams
│   ├── report.md         # report skeleton with screenshot placeholders
│   ├── viva_notes.md     # answers to likely viva questions
│   ├── linux_run_guide.md # step-by-step guide to build, test and demo on Linux
│   └── test_results.txt  # saved output of `make test`
├── README.md
└── .gitignore
```

## Safety

`fim` only **reads** metadata; it never changes the files it watches. The sample watch list and all tests use files inside `testdata/` only.
