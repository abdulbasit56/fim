# Viva Notes: File Integrity Monitor

Short, plain-language answers to questions the examiner is likely to ask.

---

### 1. What is an inode? What does `stat()` return?

An **inode** is the record the file system keeps for each file. It stores everything about the file **except its name and its data**: size, owner (uid/gid), permission bits, timestamps (access, modify, change), link count, and where the data blocks are. Each inode has a number. A **directory** is just a list of `name -> inode number` entries.

`stat(path, &st)` fills a `struct stat` with that inode information. We use `st_ino` (inode number), `st_size`, `st_mtime` (last content modification), `st_mode` (file type + permission bits), `st_uid` and `st_gid`. It returns 0 on success, or -1 with `errno` set (e.g. `ENOENT` = no such file).

### 2. `stat()` vs `fstat()` vs `lstat()`: when would you use each?

| Call | Takes | Use it when |
|---|---|---|
| `stat(path)` | a path | you only need metadata and don't want to open the file (works without read permission). Follows symbolic links. |
| `fstat(fd)` | an open file descriptor | you already have the file open. The info is guaranteed to be about the exact file you opened, so nobody can swap the file between your check and your use (no **TOCTOU** race: time-of-check to time-of-use). |
| `lstat(path)` | a path | you want information about a **symbolic link itself**, not the file it points to. |

In my program, `init` uses `open()` + `fstat()` (`snapshot_with_fstat`), and each re-scan uses `stat()` (`take_snapshot`). If `open()` fails, for example because there is no read permission, `init` falls back to `stat()`.

### 3. What do the permission bits mean (644, 755, 777)? Why is world-writable dangerous?

Three octal digits: **owner, group, others**. Each digit is a sum of **r = 4, w = 2, x = 1**.

- `644` = `rw-r--r--`: owner can read and write, everyone else can only read. Normal for data/config files.
- `755` = `rwxr-xr-x`: owner can do everything, others can read and execute. Normal for programs and scripts.
- `777` = `rwxrwxrwx`: **everyone** can read, write and execute.

World-writable (`777`, or any `w` in the "others" digit) means **any user on the system** can change the file. For a script that root runs, an attacker could insert their own commands and get root. That is why `PERMISSIONS CHANGED 0644 -> 0777` is a serious alert. I mask the mode with `& 07777` so only permission bits are compared. The fourth (leading) digit covers setuid/setgid/sticky, which are also dangerous to change.

### 4. Why does replacing a file change its inode but editing it in place does not (usually)?

Editing **in place** (e.g. `echo x >> file`) writes new data into the **same inode**, so the inode number stays the same and only size/mtime change.

**Replacing** (e.g. `mv new.txt file` or delete + recreate) makes the name point to a **different inode**. `mv` just updates the directory entry to the new file's inode. So `INODE CHANGED` means "this is not the same file anymore", which is a typical sign that a file was swapped.

"Usually" because some editors (vim, sed -i) save by writing a new temp file and renaming it over the old one, so they also change the inode. Also, after `rm`, the file system may reuse the freed inode number for the next new file, which is why my test creates the new file *before* moving it over the old one.

### 5. Why write alerts to `stderr` instead of `stdout`?

- `stdout` is for the program's **normal output** and `stderr` is for **errors and warnings**. Alerts are warnings.
- If someone redirects normal output (`./fim check list > out.txt`), alerts still appear on the screen.
- `stderr` is **unbuffered**, so an alert shows up immediately instead of waiting in a buffer.
- Scripts can capture the two separately (`2> alerts.txt`), which my test script does.

### 6. How does `SIGINT` handling work in your program?

Pressing **Ctrl+C** sends the `SIGINT` signal. By default this kills the process immediately. In `monitor` mode I install a handler with `sigaction()`. The handler does only one thing: `stop_flag = 1`.

- `stop_flag` is `volatile sig_atomic_t`. `sig_atomic_t` can be written safely inside a signal handler, and `volatile` makes the main loop re-read it every time.
- The handler does not print or exit, because most functions (like `printf`) are **not async-signal-safe**.
- The main loop is `while (!stop_flag) { scan; sleep(N); }`. When the signal arrives, `sleep()` returns early, the loop sees the flag, leaves, prints `Stopped by Ctrl+C. Summary: X scan(s), Y alert(s)`, and exits normally.

### 7. Why did you use threads here? How is the work divided, and why does each thread get its own range?

To apply the course's threads topic: checking each file is independent of the others, so the checks can run in parallel.

Work division (0-based): with `count` files and `T` threads, `chunk = ceil(count / T)`. Thread `i` checks indices `i*chunk` up to `min((i+1)*chunk, count) - 1`. Example: 10 files, 4 threads gives chunk 3, so the threads get [0..2], [3..5], [6..8], [9]. I never start more threads than files, and I skip empty chunks.

Each thread gets its **own contiguous range** so that no two threads ever work on the same entry. They only **read** the shared baseline array, which is safe without locks because nobody writes to it during the scan. So the only thing that needs a lock is the shared output and counter.

### 8. What is a race condition? Where could one happen in your program, and how does the mutex prevent it?

A **race condition** happens when two threads access shared data at the same time, at least one of them writes, and the result depends on the timing.

In my program, the shared things are **stderr / fim.log** and the **`changes_found` counter**.

- **Garbled log without `log_lock`:** thread A and thread B both find a change at the same moment and both write. Their output can mix:
  ```
  [2026-12-20 20:41:07] ALERT MODIF[2026-12-20 20:41:07] ALERT DELETED / MISSING: f3.txt
  IED: f1.txt (size 21 -> 30, ...)
  ```
- **Lost update:** `changes_found++` is really three steps: read, add 1, write. If A and B both read `5`, both write `6`, then one change is lost and the exit code or summary could be wrong.

`log_alert()` locks `log_lock` (`pthread_mutex_lock`) before writing to stderr, writing to the log and incrementing the counter, and unlocks it afterwards. This is a **critical section**: only one thread at a time can be inside, so every line is complete and every increment counts. Test 10 checks exactly this: 20 simultaneous alerts with 8 threads produce exactly 20 well-formed log lines.

### 9. What do `pthread_create()` and `pthread_join()` do? What if you skipped the join?

- `pthread_create(&tid, NULL, scan_worker, &range)` starts a new thread that runs `scan_worker(&range)` alongside the main thread.
- `pthread_join(tid, NULL)` makes the main thread **wait until that thread finishes** and frees its resources.

Without the join:

1. `main` could read `changes_found` and print "OK" while workers are **still checking**, giving a wrong result and exit code.
2. If `main` returns, the **whole process exits** and kills unfinished workers, so some files would never be checked.
3. Finished but un-joined threads leak resources (like zombie processes), which matters in `monitor`, which creates threads every cycle.

### 10. Does more threads always mean faster?

**No.**

- The work per file is tiny (one `stat()` call), and it is **I/O-bound**: threads mostly wait on the file system rather than use the CPU.
- **Creating and joining threads costs time**, often more than checking a few files.
- Alert writing is **serialized** by the mutex: only one thread can log at a time.
- The CPU has a limited number of cores. Extra threads just take turns.

For 4 or 20 files, `-t 1` and `-t 16` take practically the same time. Threads would help only with thousands of files on slow (e.g. network) storage. That is why I cap at 16 threads and never use more threads than files.

### 11. Limitations and possible improvements

**Limitations**

- **Only metadata is checked.** An attacker can change content and then restore the old mtime with `touch -d "..." file`. If the size stays the same, the change is not detected.
- **Polling:** a change made and undone between two scans is missed.
- `baseline.db` itself is not protected, so an attacker could edit it.
- No directory watching: new files are not noticed.
- `monitor` repeats the same alert every cycle until `update` is run.

**Improvements**

- **SHA-256 hash** of the content in the baseline, which detects any content change.
- **`inotify`** to get kernel notifications instantly instead of polling.
- Recursive **directory watching** to detect added/removed files.
- Keep the baseline on read-only media or sign it.
- Also check `ctime`, which cannot be set by `touch`.

---

### Quick facts to remember

- Exit codes: **0** = no changes, **1** = changes, **2** = error.
- Baseline line: `path  inode  size  mtime  mode  uid  gid` (tab-separated, mode in octal).
- Log line: `[YYYY-MM-DD HH:MM:SS] ALERT <TYPE>: <path> (<details>)`, made with `strftime()`.
- One mutex (`log_lock`), one shared counter (`changes_found`), one signal flag (`stop_flag`).
- `init` is single-threaded. `check` and each `monitor` cycle use `T` worker threads, created and joined every scan.
