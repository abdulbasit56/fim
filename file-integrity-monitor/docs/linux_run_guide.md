# Step-by-Step Guide: Running the File Integrity Monitor on Linux

This guide covers everything from copying the project to Linux through to the screenshots needed for the report.

---

## 1. Get the project onto the Linux machine

Copy the whole `file-integrity-monitor` folder. Pick whichever way suits you:

- **USB stick:** copy the folder from the stick into your home folder:
  ```bash
  cp -r /media/$USER/<USB-NAME>/file-integrity-monitor ~/
  ```
- **From Windows over the network (scp):** run this in PowerShell on Windows:
  ```powershell
  scp -r "E:\Sem Cinco\OS\final\file-integrity-monitor" username@linux-ip:~/
  ```
- **GitHub:** push it from Windows, then `git clone` it on Linux.

> **Important:** keep the project in your home folder (`~/`). Don't run it from a USB or Windows drive, because `chmod` and inodes don't behave properly there.

## 2. Open a terminal and go into the folder

```bash
cd ~/file-integrity-monitor
ls
```

You should see: `fim.c  Makefile  README.md  docs  testdata  tests  watchlist.txt`

## 3. Install the compiler (only needed once)

Check whether `gcc` and `make` are already installed:

```bash
gcc --version
make --version
```

If either command is "not found", install them.

- Ubuntu / Debian:
  ```bash
  sudo apt update
  sudo apt install build-essential
  ```
- Fedora:
  ```bash
  sudo dnf install gcc make
  ```

## 4. Fix line endings (only if something looks broken)

The files already use Linux line endings. If copying changed them, you'll see errors like `$'\r': command not found` or `missing separator`. This fixes it:

```bash
sed -i 's/\r$//' tests/run_tests.sh Makefile fim.c watchlist.txt
```

## 5. Build

```bash
make clean
make
```

The only line printed should be:

```
gcc -Wall -Wextra -std=gnu99 -pthread -o fim fim.c
```

There should be no `warning:` or `error:` lines.

📸 **Screenshot:** the clean build.

## 6. Run the automated tests

```bash
make test 2>&1 | tee docs/test_results.txt
```

You should see 11 `PASS` lines and `Passed: 11   Failed: 0`. This also saves the output into `docs/test_results.txt`.

📸 **Screenshot:** the test results.

## 7. Manual demo

### a) Create the baseline and check it

```bash
./fim init watchlist.txt
./fim check watchlist.txt
cat baseline.db
```

The check should end with: `Result: OK - all 4 file(s) match the baseline.`

📸 **Screenshot:** baseline created and check showing OK.

### b) Make changes and detect them

```bash
echo "hacked=yes" >> testdata/config.conf     # MODIFIED
chmod 777 testdata/backup.sh                  # PERMISSIONS CHANGED 0644 -> 0777
mv testdata/notes.txt /tmp/notes.bak          # DELETED / MISSING
./fim check watchlist.txt -t 2
echo $?                                       # prints 1 = changes found
cat fim.log                                   # timestamped alert lines
```

📸 **Screenshot:** the alerts and the contents of `fim.log`.

### c) Replace a file (INODE CHANGED)

```bash
cp testdata/users.txt /tmp/u.txt
mv /tmp/u.txt testdata/users.txt
./fim check watchlist.txt
```

The content is identical, but the file now has a new inode, so `INODE CHANGED` is reported.

### d) Error handling

```bash
./fim check watchlist.txt -t abc ; echo $?    # usage message, exit 2
./fim                            ; echo $?    # usage message, exit 2
```

📸 **Screenshot:** the usage message and exit code 2.

### e) Restore the demo files and accept the current state

```bash
mv /tmp/notes.bak testdata/notes.txt
chmod 644 testdata/backup.sh
./fim update watchlist.txt
./fim check watchlist.txt                     # OK again
```

## 8. Monitor mode (needs two terminals)

**Terminal 1:**

```bash
cd ~/file-integrity-monitor
./fim monitor watchlist.txt 2
```

It runs a scan every 2 seconds and prints `Scan #N: OK`.

**Terminal 2:**

```bash
cd ~/file-integrity-monitor
echo "change" >> testdata/config.conf
```

Back in **Terminal 1**, a `MODIFIED` alert appears on the next scan. It repeats every scan until you run `./fim update watchlist.txt`; that is how the program is meant to work.

Press **Ctrl+C** in Terminal 1. You should see:

```
Stopped by Ctrl+C. Summary: X scan(s), Y alert(s) in total.
```

📸 **Screenshots:** both terminals showing the alert, and the Ctrl+C summary.

## 9. Clean up when you're done

```bash
make clean    # removes fim, baseline.db, fim.log
```

---

## Troubleshooting

| Problem | Fix |
|---|---|
| `make: command not found` / `gcc: not found` | install them (step 3) |
| `$'\r': command not found` or `missing separator` in the Makefile | fix line endings (step 4) |
| Test 3 fails (permissions) | you are on a USB/Windows drive; move the folder to `~/` |
| `Permission denied` when running `./fim` | run `chmod +x fim`, or just run `make` again |
| `fim binary not found` when running tests | run `make` before `make test` |

## Command reference

```
./fim init    <watchlist>                    # create baseline.db
./fim check   <watchlist> [-t N]             # compare once (N = 1..16 threads, default 4)
./fim monitor <watchlist> <seconds> [-t N]   # re-check every <seconds> until Ctrl+C
./fim update  <watchlist>                    # accept the current state as the new baseline
```

Exit codes: `0` = no changes, `1` = changes detected, `2` = error.
