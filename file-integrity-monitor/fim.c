/*
 * fim.c - File Integrity Monitor
 * CSC322 Operating Systems Lab, Project #26
 *
 * Records a metadata "snapshot" (inode, size, mtime, permission bits,
 * owner) of every file in a watch list, saves it to baseline.db, and later
 * re-scans the files to detect unauthorized changes. Every change is
 * reported as an alert on stderr and appended to fim.log with a timestamp.
 *
 * The re-scan ("check") is split across POSIX worker threads. All threads
 * share one logging function protected by a single mutex (log_lock).
 *
 * Build:  gcc -Wall -Wextra -std=gnu99 -pthread -o fim fim.c
 * Usage:  ./fim init|check|monitor|update <watchlist> ...  (see usage())
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdarg.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/stat.h>

#define MAX_FILES       1024            /* max entries in watch list/baseline */
#define PATH_LEN        512             /* max path length we store (incl. '\0') */
#define MAX_THREADS     16              /* upper limit for -t N */
#define DEFAULT_THREADS 4
#define BASELINE_FILE   "baseline.db"
#define LOG_FILE        "fim.log"

/* One metadata snapshot of one file. */
struct snap {
    char   path[PATH_LEN];
    ino_t  inode;     /* inode number: changes if the file is replaced       */
    off_t  size;      /* size in bytes                                       */
    time_t mtime;     /* last content modification time (seconds)            */
    mode_t mode;      /* type + permission bits; we compare mode & 07777     */
    uid_t  uid;       /* owner user id                                       */
    gid_t  gid;       /* owner group id                                      */
    int    present;   /* 1 if the file existed when snapshotted              */
};

/* The part of the baseline array that one worker thread checks: [start, end). */
struct range {
    int start;
    int end;
};

/* ---- Global state ---------------------------------------------------- */

static struct snap baseline[MAX_FILES];      /* read-only while threads run  */
static int baseline_count = 0;
static char watch[MAX_FILES][PATH_LEN];      /* paths from the watch list    */

/* The only data shared AND written by several threads: the alert output
 * (stderr + fim.log) and the change counter. Both are protected by log_lock. */
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static int changes_found = 0;

/* Set by the SIGINT handler. sig_atomic_t is the only type that is safe to
 * write from a signal handler; volatile stops the compiler from caching it. */
static volatile sig_atomic_t stop_flag = 0;

static void log_alert(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- Helpers ---------------------------------------------------------- */

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s init    <watchlist>                  create baseline.db\n"
            "  %s check   <watchlist> [-t N]           compare once with baseline.db\n"
            "  %s monitor <watchlist> <seconds> [-t N] re-check every <seconds> until Ctrl+C\n"
            "  %s update  <watchlist>                  accept current state as new baseline\n"
            "  -t N : number of worker threads, 1..%d (default %d)\n"
            "Exit codes: 0 = no changes, 1 = changes detected, 2 = error\n",
            prog, prog, prog, prog, MAX_THREADS, DEFAULT_THREADS);
}

/* Parse a whole decimal number in [min, max]. Returns -1 if invalid ("abc", "4x", "0"). */
static int parse_int(const char *s, int min, int max)
{
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < min || v > max)
        return -1;
    return (int)v;
}

/* Copy a path into a PATH_LEN buffer, always '\0'-terminated. */
static void copy_path(char *dst, const char *src)
{
    size_t len = strlen(src);

    if (len >= PATH_LEN)
        len = PATH_LEN - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/*
 * Write one alert line "[YYYY-MM-DD HH:MM:SS] ALERT <message>" to stderr AND
 * append it to fim.log, then count it in changes_found.
 *
 * Several worker threads call this at the same time. Without log_lock this
 * would be a race condition: two threads could write to stderr/fim.log at
 * once and their text could interleave ("[2026-..] ALERT MOD[2026-..] ALERT
 * DELETED..."), and two "changes_found++" could overlap so one increment is
 * lost (++ is read-modify-write, not one atomic step). The mutex makes the
 * whole "print + log + count" block a critical section: one thread at a time.
 * Callers never lock log_lock themselves; it is locked only in here.
 */
static void log_alert(const char *fmt, ...)
{
    char msg[1024];
    char stamp[32];
    time_t now = time(NULL);
    struct tm tm_now;
    va_list ap;
    FILE *lf;

    /* Build the message and timestamp BEFORE locking, so the lock is held
     * only for the actual output (keeps the critical section short). */
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    localtime_r(&now, &tm_now);       /* _r version is thread-safe */
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm_now);

    pthread_mutex_lock(&log_lock);    /* ---- critical section start ---- */

    /* stderr, not stdout: alerts are diagnostics, they stay visible even if
     * normal output is redirected, and stderr is unbuffered (shown at once). */
    fprintf(stderr, "[%s] ALERT %s\n", stamp, msg);

    lf = fopen(LOG_FILE, "a");        /* "a" = append, never overwrite old log */
    if (lf != NULL) {
        fprintf(lf, "[%s] ALERT %s\n", stamp, msg);
        fclose(lf);
    }
    changes_found++;

    pthread_mutex_unlock(&log_lock);  /* ---- critical section end ------ */
}

/* ---- Watch list ------------------------------------------------------- */

/* Read paths (one per line) into list[]. Skips blank lines and '#' comments,
 * trims spaces and Windows '\r'. Returns number of paths, or -1 on error. */
static int load_watchlist(const char *file, char list[][PATH_LEN], int max)
{
    char line[1024];
    int count = 0;
    FILE *fp = fopen(file, "r");

    if (fp == NULL) {
        fprintf(stderr, "fim: cannot open watch list '%s': %s\n", file, strerror(errno));
        return -1;
    }
    while (fgets(line, sizeof line, fp) != NULL) {
        size_t len = strlen(line);
        char *p = line;

        /* strip trailing newline / CR / spaces */
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
                           line[len - 1] == ' ' || line[len - 1] == '\t'))
            line[--len] = '\0';
        while (*p == ' ' || *p == '\t')   /* skip leading spaces */
            p++;
        if (*p == '\0' || *p == '#')      /* blank line or comment */
            continue;
        if (strlen(p) >= PATH_LEN) {
            fprintf(stderr, "fim: warning: path too long, skipped: %.60s...\n", p);
            continue;
        }
        if (count >= max) {
            fprintf(stderr, "fim: warning: more than %d paths, rest ignored\n", max);
            break;
        }
        copy_path(list[count++], p);
    }
    fclose(fp);
    return count;
}

/* ---- Taking snapshots ------------------------------------------------- */

/* Copy the fields we care about from a struct stat into a snapshot. */
static void fill_snap(struct snap *s, const struct stat *st)
{
    s->inode   = st->st_ino;
    s->size    = st->st_size;
    s->mtime   = st->st_mtime;
    s->mode    = st->st_mode;
    s->uid     = st->st_uid;
    s->gid     = st->st_gid;
    s->present = 1;
}

/*
 * Path-based snapshot using stat().
 * stat() looks the file up by NAME and returns its inode metadata without
 * opening it, so it works even on files we are not allowed to read.
 * Returns 0 on success, -1 if stat() failed (errno is left set, e.g. ENOENT).
 */
static int take_snapshot(const char *path, struct snap *s)
{
    struct stat st;

    memset(s, 0, sizeof *s);
    copy_path(s->path, path);
    if (stat(path, &st) != 0)
        return -1;                    /* s->present stays 0 */
    fill_snap(s, &st);
    return 0;
}

/*
 * Descriptor-based snapshot using open() + fstat().
 * stat(path) vs fstat(fd):
 *   - stat() resolves the path every time. Between "check the file" and
 *     "use the file" an attacker could swap the path to another file
 *     (a TOCTOU race: time-of-check to time-of-use).
 *   - fstat() works on an already-open descriptor, i.e. on the exact file
 *     we opened. Even if the name is replaced afterwards, the metadata we
 *     read belongs to the file behind our fd, so there is no such race.
 * We use this when building the baseline. O_NONBLOCK makes sure open() can
 * never hang on a FIFO/device listed by mistake. If open() fails (e.g. no
 * read permission) we fall back to plain stat(), which needs no read access.
 */
static int snapshot_with_fstat(const char *path, struct snap *s)
{
    struct stat st;
    int fd, err;

    memset(s, 0, sizeof *s);
    copy_path(s->path, path);

    fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return take_snapshot(path, s);

    if (fstat(fd, &st) != 0) {
        err = errno;                  /* close() could overwrite errno */
        close(fd);
        errno = err;
        return -1;
    }
    close(fd);
    fill_snap(s, &st);
    return 0;
}

/* ---- Baseline file I/O ------------------------------------------------ */

/* Snapshot every path and write baseline.db, one tab-separated line per file:
 *   path  inode  size  mtime  mode(octal)  uid  gid
 * Missing files get a warning and are skipped. Returns lines saved or -1. */
static int save_baseline(char list[][PATH_LEN], int n)
{
    struct snap s;
    int i, saved = 0;
    FILE *fp = fopen(BASELINE_FILE, "w");

    if (fp == NULL) {
        fprintf(stderr, "fim: cannot write %s: %s\n", BASELINE_FILE, strerror(errno));
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (snapshot_with_fstat(list[i], &s) != 0) {
            fprintf(stderr, "fim: warning: cannot snapshot '%s': %s (skipped)\n",
                    list[i], strerror(errno));
            continue;
        }
        fprintf(fp, "%s\t%llu\t%lld\t%lld\t%04o\t%u\t%u\n",
                s.path, (unsigned long long)s.inode, (long long)s.size,
                (long long)s.mtime, (unsigned)(s.mode & 07777),
                (unsigned)s.uid, (unsigned)s.gid);
        saved++;
    }
    fclose(fp);
    return saved;
}

/* Read baseline.db into the global baseline[] array. Returns count or -1. */
static int load_baseline(void)
{
    char line[PATH_LEN + 128];
    FILE *fp = fopen(BASELINE_FILE, "r");

    if (fp == NULL) {
        fprintf(stderr, "fim: error: cannot open %s: %s\n"
                        "     Run './fim init <watchlist>' first to create the baseline.\n",
                BASELINE_FILE, strerror(errno));
        return -1;
    }
    baseline_count = 0;
    while (baseline_count < MAX_FILES && fgets(line, sizeof line, fp) != NULL) {
        struct snap *s = &baseline[baseline_count];
        unsigned long long ino;
        long long size, mtime;
        unsigned mode, uid, gid;

        /* %511[^\t] = up to PATH_LEN-1 chars that are not a tab (the path) */
        if (sscanf(line, "%511[^\t]\t%llu\t%lld\t%lld\t%o\t%u\t%u",
                   s->path, &ino, &size, &mtime, &mode, &uid, &gid) != 7) {
            fprintf(stderr, "fim: warning: malformed line in %s skipped\n", BASELINE_FILE);
            continue;
        }
        s->inode = (ino_t)ino;
        s->size  = (off_t)size;
        s->mtime = (time_t)mtime;
        s->mode  = (mode_t)mode;
        s->uid   = (uid_t)uid;
        s->gid   = (gid_t)gid;
        s->present = 1;
        baseline_count++;
    }
    fclose(fp);
    return baseline_count;
}

/* ---- Comparing -------------------------------------------------------- */

/* Compare one baseline entry with the file's current state; one alert per
 * kind of difference. Uses stat() (via take_snapshot) for the re-scan. */
static void compare_and_report(const struct snap *old)
{
    struct snap cur;

    if (take_snapshot(old->path, &cur) != 0) {
        int err = errno;              /* errno is per-thread, so this is safe */
        if (err == ENOENT || err == ENOTDIR)
            log_alert("DELETED / MISSING: %s", old->path);
        else
            log_alert("CANNOT READ METADATA: %s (%s)", old->path, strerror(err));
        return;                       /* never crash on a missing file */
    }
    if (cur.inode != old->inode)
        log_alert("INODE CHANGED: %s (inode %llu -> %llu, file was replaced)",
                  old->path, (unsigned long long)old->inode,
                  (unsigned long long)cur.inode);
    if (cur.size != old->size || cur.mtime != old->mtime)
        log_alert("MODIFIED: %s (size %lld -> %lld, mtime %lld -> %lld)",
                  old->path, (long long)old->size, (long long)cur.size,
                  (long long)old->mtime, (long long)cur.mtime);
    /* & 07777 keeps only permission bits (incl. setuid/setgid/sticky) and
     * drops the file-type bits, so we print 0644 and not 100644. */
    if ((cur.mode & 07777) != (old->mode & 07777))
        log_alert("PERMISSIONS CHANGED: %s (%04o -> %04o)", old->path,
                  (unsigned)(old->mode & 07777), (unsigned)(cur.mode & 07777));
    if (cur.uid != old->uid || cur.gid != old->gid)
        log_alert("OWNER CHANGED: %s (uid:gid %u:%u -> %u:%u)", old->path,
                  (unsigned)old->uid, (unsigned)old->gid,
                  (unsigned)cur.uid, (unsigned)cur.gid);
}

/* ---- Threads ---------------------------------------------------------- */

/* Thread entry point: check baseline entries [start, end). Each worker only
 * READS the shared baseline[] and only reports its own entries, so the only
 * locking needed is inside log_alert(). */
static void *scan_worker(void *arg)
{
    const struct range *r = arg;
    int i;

    for (i = r->start; i < r->end; i++)
        compare_and_report(&baseline[i]);
    return NULL;
}

/* Split baseline[] into contiguous chunks, start one worker per chunk with
 * pthread_create(), wait for all with pthread_join(), return changes_found. */
static int run_scan(int nthreads)
{
    pthread_t tid[MAX_THREADS];
    struct range rg[MAX_THREADS];
    int created[MAX_THREADS];
    int chunk, used, i;

    changes_found = 0;                /* no workers running yet: no lock needed */
    if (baseline_count == 0) {
        printf("Nothing to check: the baseline is empty.\n");
        return 0;
    }
    if (nthreads > baseline_count)    /* never more threads than files */
        nthreads = baseline_count;
    chunk = (baseline_count + nthreads - 1) / nthreads;   /* ceil(count / T) */
    used  = (baseline_count + chunk - 1) / chunk;         /* skip empty chunks */

    printf("Scanning %d file(s) with %d thread(s)...\n", baseline_count, used);
    fflush(stdout);                   /* print before threads start writing */

    for (i = 0; i < used; i++) {
        rg[i].start = i * chunk;
        rg[i].end   = rg[i].start + chunk;
        if (rg[i].end > baseline_count)
            rg[i].end = baseline_count;
        created[i] = (pthread_create(&tid[i], NULL, scan_worker, &rg[i]) == 0);
        if (!created[i]) {            /* rare: do this chunk in main thread */
            fprintf(stderr, "fim: warning: pthread_create failed, scanning chunk %d inline\n", i);
            scan_worker(&rg[i]);
        }
    }
    /* pthread_join() blocks until a worker finishes. We must join every
     * worker before reading changes_found, otherwise we would read the
     * counter while threads may still be adding to it. Joining also frees
     * each thread's resources. */
    for (i = 0; i < used; i++)
        if (created[i])
            pthread_join(tid[i], NULL);

    return changes_found;
}

/* ---- Commands --------------------------------------------------------- */

/* init / update: snapshot every watched file into baseline.db (single-threaded). */
static int do_init(const char *wl, const char *verb)
{
    int n = load_watchlist(wl, watch, MAX_FILES);
    int saved;

    if (n < 0)
        return 2;
    if (n == 0)
        fprintf(stderr, "fim: warning: watch list '%s' contains no paths; baseline will be empty\n", wl);
    saved = save_baseline(watch, n);
    if (saved < 0)
        return 2;
    printf("Baseline %s: %d of %d file(s) recorded in %s\n", verb, saved, n, BASELINE_FILE);
    return 0;
}

/* Tell the user about watch-list paths that have no baseline entry
 * (e.g. they were missing at init time). Informational only, not an alert. */
static int note_unbaselined(const char *wl)
{
    int n = load_watchlist(wl, watch, MAX_FILES);
    int i, j, found;

    if (n < 0)
        return -1;
    for (i = 0; i < n; i++) {
        found = 0;
        for (j = 0; j < baseline_count && !found; j++)
            found = (strcmp(watch[i], baseline[j].path) == 0);
        if (!found)
            printf("Note: '%s' is not in the baseline (missing at init?). Run 'update' to add it.\n",
                   watch[i]);
    }
    return 0;
}

/* check: one threaded comparison against baseline.db. */
static int do_check(const char *wl, int nthreads)
{
    int n;

    if (load_baseline() < 0 || note_unbaselined(wl) < 0)
        return 2;
    n = run_scan(nthreads);
    if (n == 0)
        printf("Result: OK - all %d file(s) match the baseline.\n", baseline_count);
    else
        printf("Result: %d change(s) detected (see stderr and %s).\n", n, LOG_FILE);
    return n > 0 ? 1 : 0;
}

/* SIGINT (Ctrl+C) handler: only set a flag. Printing or exiting here is not
 * async-signal-safe; the main loop sees the flag and shuts down cleanly. */
static void on_sigint(int sig)
{
    (void)sig;
    stop_flag = 1;
}

/* monitor: run the threaded scan every <seconds> until Ctrl+C. */
static int do_monitor(const char *wl, int seconds, int nthreads)
{
    struct sigaction sa;
    int cycles = 0, total = 0, n;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;                  /* no SA_RESTART: let Ctrl+C cut sleep() short */
    sigaction(SIGINT, &sa, NULL);

    if (load_baseline() < 0 || note_unbaselined(wl) < 0)
        return 2;
    printf("Monitoring %d file(s) every %d second(s). Press Ctrl+C to stop.\n",
           baseline_count, seconds);

    while (!stop_flag) {
        cycles++;
        printf("\n--- Scan #%d ---\n", cycles);
        n = run_scan(nthreads);
        total += n;
        printf("Scan #%d: %s (%d change(s))\n", cycles, n ? "CHANGES FOUND" : "OK", n);
        fflush(stdout);
        if (!stop_flag)
            sleep((unsigned)seconds); /* returns early if SIGINT arrives */
    }
    printf("\nStopped by Ctrl+C. Summary: %d scan(s), %d alert(s) in total.\n", cycles, total);
    return total > 0 ? 1 : 0;
}

/* ---- main ------------------------------------------------------------- */

int main(int argc, char *argv[])
{
    const char *cmd, *wl;
    int nthreads = DEFAULT_THREADS, seconds = 0, first_opt = 3, i;
    int threaded;

    if (argc < 3) {
        usage(argv[0]);
        return 2;
    }
    cmd = argv[1];
    wl  = argv[2];
    threaded = (strcmp(cmd, "check") == 0 || strcmp(cmd, "monitor") == 0);

    if (strcmp(cmd, "monitor") == 0) {
        if (argc < 4 || (seconds = parse_int(argv[3], 1, 86400)) < 0) {
            fprintf(stderr, "fim: monitor needs an interval in seconds (1..86400)\n");
            usage(argv[0]);
            return 2;
        }
        first_opt = 4;
    }

    /* optional "-t N", only for check and monitor */
    for (i = first_opt; i < argc; i++) {
        if (threaded && strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            nthreads = parse_int(argv[++i], 1, MAX_THREADS);
            if (nthreads < 0) {
                fprintf(stderr, "fim: -t needs a whole number from 1 to %d\n", MAX_THREADS);
                usage(argv[0]);
                return 2;
            }
        } else {
            fprintf(stderr, "fim: unexpected argument '%s'\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    if (strcmp(cmd, "init") == 0)
        return do_init(wl, "created");
    if (strcmp(cmd, "update") == 0)
        return do_init(wl, "updated");
    if (strcmp(cmd, "check") == 0)
        return do_check(wl, nthreads);
    if (strcmp(cmd, "monitor") == 0)
        return do_monitor(wl, seconds, nthreads);

    fprintf(stderr, "fim: unknown command '%s'\n", cmd);
    usage(argv[0]);
    return 2;
}
