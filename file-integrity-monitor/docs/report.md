# Project Report: File Integrity Monitor

**Course:** CSC322 Operating Systems (Lab)
**Project:** #26, File Integrity Monitor
**Student name / Reg. no.:** [YOUR NAME] / [REG. NO.]
**Instructor:** [INSTRUCTOR NAME]
**Date:** [DATE]

---

## 1. Introduction and problem statement

Critical files such as configuration files, user lists and scripts are common targets. An attacker who gets access can change a setting, make a script world-writable so anyone can edit it, or swap a file for a malicious copy. Often nobody notices until damage is done.

The aim of this project is a **File Integrity Monitor**: a command-line C program for Linux that

- takes a **baseline snapshot** of the metadata of selected files (inode, size, modification time, permission bits, owner) using the `stat()` and `fstat()` system calls,
- **re-scans** the files once or periodically and detects any difference, and
- **alerts** by writing timestamped messages to `stderr` and to a log file (`fim.log`).

To apply the threads topic from the course, the re-scan is split across several **POSIX threads**. A **mutex** prevents a race condition on the shared log.

## 2. Objectives

1. Use `stat()` and `fstat()` to read file metadata and explain how they differ.
2. Detect five kinds of change: modified, permissions changed, inode changed (replaced), owner changed, deleted.
3. Report alerts on `stderr` and in a timestamped log file.
4. Support periodic monitoring with clean `SIGINT` (Ctrl+C) handling.
5. Parallelize the scan with pthreads and protect shared data with a mutex.
6. Verify everything with an automated test script.

## 3. System design

*(Summarized from `docs/design.md`.)*

### 3.1 Architecture

[INSERT DIAGRAM: copy the data-flow diagram from docs/design.md section 2, or draw it neatly]

The program has four commands:

| Command | What it does |
|---|---|
| `init <watchlist>` | reads the watch list, snapshots each file with `open()`+`fstat()`, writes `baseline.db` |
| `check <watchlist> [-t N]` | loads `baseline.db`, re-scans with N worker threads, reports differences |
| `monitor <watchlist> <sec> [-t N]` | runs `check`'s scan every `sec` seconds until Ctrl+C |
| `update <watchlist>` | same as `init`: accepts the current state as the new baseline |

### 3.2 Data structures and file formats

- `struct snap` holds one snapshot: path, inode, size, mtime, mode, uid, gid.
- `baseline.db` holds one tab-separated line per file: `path inode size mtime mode uid gid`.
- `fim.log` holds one line per alert: `[YYYY-MM-DD HH:MM:SS] ALERT <type>: <path> (<details>)`.

### 3.3 Threading design

- The baseline array is split into `T` contiguous chunks of size `ceil(count / T)`. Each chunk goes to one worker created with `pthread_create()`.
- Workers only **read** the baseline, and each one checks **only its own indices**, so the baseline needs no locking.
- All alerts go through `log_alert()`. It locks `log_lock` while it writes to `stderr`, appends to `fim.log` and increments `changes_found`.
- The main thread calls `pthread_join()` on every worker before it reads `changes_found` and prints the summary.

## 4. Implementation

### 4.1 Environment

- OS: [e.g. Ubuntu 22.04 on WSL2 / Linux lab machine]
- Compiler: [output of `gcc --version`, first line]
- Build command: `gcc -Wall -Wextra -std=gnu99 -pthread -o fim fim.c` (via `make`)

[INSERT SCREENSHOT: `make clean && make` showing compilation with zero warnings]

### 4.2 Key functions

| Function | Purpose |
|---|---|
| `load_watchlist()` | parses the watch list, skips blanks and `#` comments |
| `take_snapshot()` | `stat()` on a path, fills `struct snap` |
| `snapshot_with_fstat()` | `open()` + `fstat()` on the descriptor (used for the baseline) |
| `save_baseline()` / `load_baseline()` | write/read `baseline.db` |
| `compare_and_report()` | compares one entry, calls `log_alert()` per difference |
| `log_alert()` | mutex-protected, timestamped output to `stderr` and `fim.log` |
| `scan_worker()` | thread function: checks indices `[start, end)` |
| `run_scan()` | creates and joins worker threads, returns number of changes |
| `do_monitor()` | loop of `run_scan()` + `sleep()`, stops on the `SIGINT` flag |

### 4.3 Important implementation notes

- **stat vs fstat:** `stat()` looks up the file by name. `fstat()` reads the metadata of a file that is already open, which avoids a time-of-check/time-of-use race on the name. Both are used.
- **Permission bits** are compared as `mode & 07777` so that file-type bits do not show up in the output (`0644`, not `100644`).
- **Missing files** never crash the program. `stat()` failing with `ENOENT` becomes a `DELETED / MISSING` alert.
- **SIGINT:** the handler only sets a `volatile sig_atomic_t` flag. The main loop checks it, and `sleep()` returns early when the signal arrives, so Ctrl+C stops the monitor within a moment and prints a summary.
- **Exit codes** `0`/`1`/`2` make the program easy to test from a script.

[INSERT SCREENSHOT: the `log_alert()` function in the editor, showing the mutex lock/unlock]

## 5. Testing and results

### 5.1 Automated tests (`make test`)

| # | Test | Expected | Result |
|---|---|---|---|
| 1 | baseline then check, no change | exit 0, no alerts | [PASS/FAIL] |
| 2 | append to a watched file | `MODIFIED` | [PASS/FAIL] |
| 3 | `chmod 777` a watched file | `PERMISSIONS CHANGED (0644 -> 0777)` | [PASS/FAIL] |
| 4 | delete a watched file | `DELETED / MISSING`, no crash | [PASS/FAIL] |
| 5 | replace a file (`mv` over it) | `INODE CHANGED` | [PASS/FAIL] |
| 6 | edge: nonexistent path at init | warning, skipped, no crash | [PASS/FAIL] |
| 7 | edge: empty list / blanks / `#` comments | handled gracefully | [PASS/FAIL] |
| 8 | edge: `check` without `baseline.db` | clear error, exit 2 | [PASS/FAIL] |
| 9 | threads: `-t 1` vs `-t 4` on 20 files | same alerts, same exit code | [PASS/FAIL] |
| 10 | threads/mutex: 20 changes, `-t 8` | 20 complete, well-formed log lines | [PASS/FAIL] |
| 11 | edge: `-t 16` with 2 files; `-t 0`/`abc`/`17` | 2 threads used; usage error, exit 2 | [PASS/FAIL] |

[INSERT SCREENSHOT: terminal output of `make test` showing all PASS lines (also saved in docs/test_results.txt)]

### 5.2 Manual demonstration

[INSERT SCREENSHOT: `./fim init watchlist.txt` followed by `./fim check watchlist.txt` showing "Result: OK"]

[INSERT SCREENSHOT: after `echo hacked >> testdata/config.conf` and `chmod 777 testdata/backup.sh`, the `./fim check watchlist.txt` output showing MODIFIED and PERMISSIONS CHANGED alerts]

[INSERT SCREENSHOT: `cat fim.log` showing timestamped alert lines]

[INSERT SCREENSHOT: `./fim monitor watchlist.txt 2` in one terminal, with a file modified from a second terminal and the alert appearing]

[INSERT SCREENSHOT: pressing Ctrl+C in monitor mode, showing "Stopped by Ctrl+C. Summary: ..."]

[INSERT SCREENSHOT: `./fim check watchlist.txt -t abc` showing the usage message and `echo $?` printing 2]

## 6. Discussion

- **Threads:** the alert sets from `-t 1` and `-t 4` were identical (test 9), so parallelism does not change correctness. The 20 simultaneous alerts in test 10 all appeared as complete lines, which shows that the mutex works.
- **Performance:** for a handful of files, threads give no visible speed-up. The work is tiny and I/O-bound, creating threads costs time, and alert writing is serialized by the mutex. Threads would help more with thousands of files on slow storage.
- **Limitations:** detection uses only metadata. Someone could edit a file and restore the old mtime (`touch -d`) without changing the size, and the tool would not notice. Changes made and undone between two scans are also missed.

## 7. Conclusion

The File Integrity Monitor meets the project brief. It records metadata snapshots with `stat()` and `fstat()`, detects modification, permission, inode, owner and deletion changes by periodic re-scanning, and reports them as timestamped alerts on `stderr` and in `fim.log`. The project applied file-system concepts (inodes, permission bits, file descriptors), signal handling (`SIGINT`), and thread synchronization (`pthread_create`, `pthread_join`, mutex).

**Future improvements:** SHA-256 content hashing to detect content changes that keep the same metadata, `inotify` for instant notification instead of polling, recursive directory watching, and protecting `baseline.db` itself (e.g. read-only storage or a signature).

## 8. References

- Linux man pages: `stat(2)`, `fstat(2)`, `open(2)`, `inode(7)`, `chmod(1)`, `pthread_create(3)`, `pthread_join(3)`, `pthread_mutex_lock(3)`, `sigaction(2)`, `sleep(3)`, `strftime(3)`
- [COURSE TEXTBOOK, e.g. Silberschatz, Galvin, Gagne, *Operating System Concepts*]
