# Design Document: File Integrity Monitor

CSC322 Operating Systems Lab, Project #26

## 1. Problem statement and goal

Attackers or faulty programs often change important files without anyone noticing. They might edit a configuration file, make a script world-writable, or replace a file with a different one. The goal of this project is a small Linux tool that:

1. records a **baseline snapshot** of the metadata of selected critical files,
2. **re-scans** them (once, or periodically) and compares the current state with the baseline, and
3. **alerts** on every difference via timestamped messages on `stderr` and in a log file.

The work is done with the system calls `stat()` and `fstat()`. The re-scan uses **POSIX threads** with a **mutex** to show concurrency and synchronization.

## 2. Architecture / data flow

```
   watchlist.txt                       (one path per line, # comments)
        │  load_watchlist()
        ▼
 ┌──────────────────┐   init / update (single thread)
 │  snapshot each   │   open() + fstat()   [fallback: stat()]
 │  file            │
 └────────┬─────────┘
          │ save_baseline()
          ▼
     baseline.db                         (tab-separated text)
          │ load_baseline()
          ▼
 ┌────────────────────────────────────────────────────────┐
 │ run_scan(T)    check: once  /  monitor: every N seconds│
 │                                                        │
 │ baseline[0 .. count-1] split into contiguous chunks    │
 │                                                        │
 │  ┌──────────┐ ┌──────────┐ ┌──────────┐ ┌──────────┐   │
 │  │ worker 0 │ │ worker 1 │ │ worker 2 │ │ worker 3 │   │
 │  │  [0,c)   │ │  [c,2c)  │ │ [2c,3c)  │ │  [3c,n)  │   │
 │  └────┬─────┘ └────┬─────┘ └────┬─────┘ └────┬─────┘   │
 │       │            │            │            │         │
 │       │  each worker: stat() + compare()     │         │
 │       └────────────┴─────┬──────┴────────────┘         │
 │                          ▼ (one alert per difference)  │
 │   log_alert():  lock(log_lock)                         │
 │                 write alert to stderr                  │
 │                 append alert to fim.log                │
 │                 changes_found++                        │
 │                 unlock(log_lock)                       │
 │                                                        │
 │ main thread: pthread_join() every worker               │
 └──────────────────────────┬─────────────────────────────┘
                            ▼
        summary on stdout, exit code 0 (OK) / 1 (changes) / 2 (error)
```

Monitor mode loop (main thread only, no extra thread):

```mermaid
flowchart TD
    A[install SIGINT handler with sigaction] --> B[load baseline.db]
    B --> C{stop_flag set?}
    C -- no --> D[run_scan: create T workers, join them]
    D --> E[print scan result]
    E --> F[sleep N seconds - cut short by Ctrl+C]
    F --> C
    C -- yes --> G[print summary: scans, total alerts]
    G --> H[exit 0 or 1]
```

## 3. Data structures

```c
struct snap {               /* one metadata snapshot */
    char   path[512];
    ino_t  inode;
    off_t  size;
    time_t mtime;
    mode_t mode;            /* compared/printed as mode & 07777 */
    uid_t  uid;
    gid_t  gid;
    int    present;
};

struct range { int start; int end; };   /* a worker's slice: [start, end) */
```

Globals:

| Name | Type | Shared by threads? | Protection |
|------|------|--------------------|------------|
| `baseline[1024]`, `baseline_count` | `struct snap[]`, `int` | read only during scan | none needed |
| `log_lock` | `pthread_mutex_t` | yes | it is the lock |
| `changes_found` | `int` | written by all workers | `log_lock` |
| `stop_flag` | `volatile sig_atomic_t` | set by SIGINT handler | atomic by type |
| `watch[1024][512]` | watch-list paths | main thread only | none needed |

**Work division:** with `count` files and `T` threads (`T` is capped at `count`), `chunk = ceil(count / T)`. Worker `i` checks indices `i*chunk` to `min((i+1)*chunk, count) - 1`. The number of workers actually started is `ceil(count / chunk)`, so no empty worker is created. For example, 5 files with `-t 4` gives chunk 2 and 3 workers.

## 4. File formats

**watchlist.txt**: one path per line. Leading/trailing spaces and Windows `\r` are trimmed. Empty lines and lines starting with `#` are skipped. At most 1024 paths, each shorter than 512 characters.

**baseline.db**: one line per file that existed at `init`, 7 tab-separated fields:

```
path<TAB>inode<TAB>size<TAB>mtime<TAB>mode<TAB>uid<TAB>gid
testdata/config.conf	1835123	74	1797778800	0644	1000	1000
```

`mtime` is seconds since the Unix epoch. `mode` holds the permission bits in octal. Files missing at `init` get a warning and are left out. `check` then prints a note that they are not in the baseline.

**fim.log**: appended alert lines:

```
[2026-12-20 20:41:07] ALERT PERMISSIONS CHANGED: testdata/backup.sh (0644 -> 0777)
```

## 5. Comparison rules (per baseline entry)

| Condition (current vs baseline) | Alert |
|---|---|
| `stat()` fails with `ENOENT`/`ENOTDIR` | `DELETED / MISSING` |
| `stat()` fails otherwise (e.g. `EACCES`) | `CANNOT READ METADATA` |
| inode differs | `INODE CHANGED` |
| size or mtime differs | `MODIFIED` |
| `mode & 07777` differs | `PERMISSIONS CHANGED old -> new` |
| uid or gid differs | `OWNER CHANGED` |

One file can produce several alerts. For example, a replaced file usually shows both `INODE CHANGED` and `MODIFIED`. Each alert adds 1 to `changes_found`.

## 6. OS concepts and system calls used

| Concept / call | Where | Why |
|---|---|---|
| `stat()` | `take_snapshot()`, every re-scan | reads inode metadata by **path**, needs no read permission |
| `open()` + `fstat()` + `close()` | `snapshot_with_fstat()`, baseline creation | reads metadata of an **open descriptor**, so there is no check-then-use (TOCTOU) race on the name |
| inodes, permission bits, uid/gid | `struct stat` fields | what is being protected |
| `pthread_create()` / `pthread_join()` | `run_scan()` | parallel re-scan, wait for all workers |
| `pthread_mutex_lock/unlock` | `log_alert()` | critical section around output and counter |
| `sigaction(SIGINT)` + `sig_atomic_t` flag | `do_monitor()` | clean shutdown on Ctrl+C |
| `sleep()` | `do_monitor()` | periodic re-scan interval; interrupted by the signal |
| `time()`, `localtime_r()`, `strftime()` | `log_alert()` | thread-safe timestamps |
| `stderr` vs `stdout` | alerts vs normal output | alerts stay visible and unbuffered |
| exit status | `main()` | 0 / 1 / 2 for scripting and tests |

## 7. Design decisions and limitations

- **Single source file**, fixed-size arrays (1024 files): simple and enough for a lab tool.
- **Threads are created and joined on every scan.** No thread pool, no condition variables. This is simple, and the cost is negligible for a few files.
- **Only one lock.** The only shared writable state is the output and the counter. The baseline is read-only during a scan, and each worker owns a separate index range.
- **Monitor repeats alerts** every cycle until `update` accepts the new state.
- **Limitations:** detection is metadata-only, so an attacker can edit a file and restore its mtime with `touch -d` while keeping the size. A content hash (e.g. SHA-256) would catch that. Polling can miss a change that is made and undone between two scans (`inotify` would avoid that). No directory recursion.
