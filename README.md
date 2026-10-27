# Project 4: vsfs, a Concurrent File System

You implement **vsfs**, the "very simple file system" of [OSTEP chapter 40](https://pages.cs.wisc.edu/~remzi/OSTEP/file-implementation.pdf): its inode table, its block map and the access paths of `open`, `read`, `write`, `close` and `unlink`, and you make them correct when many threads call them at once. The disk is the chapter's example: 64 blocks of 4096 bytes, in memory. Everything else is provided. The **Project 4 tutorial** (PDF on Canvas) explains the pieces with figures.

## 1. What You Write

Fourteen functions, in `vsfs/inode.c` and `vsfs/fs.c`. **The comment above each declaration in `vsfs/inode.h` and `vsfs/fs.h` is its specification**; the tests check exactly what it says.

| File | Function | Job |
| --- | --- | --- |
| `vsfs/inode.c` | `inode_read`, `inode_write` | read or write one inode record; 16 records share a table block, guarded by its `blk_mu` |
| | `inode_alloc`, `inode_free` | take a free inode and give it a fresh record; free a file's record, blocks and number |
| | `inode_bmap` | file block (0-11) → disk block through the 12 direct pointers, allocating a block for a hole |
| | `inode_pread`, `inode_pwrite` | bytes of a file: partial blocks, holes, growing the file |
| `vsfs/fs.c` | `vsfs_open`, `vsfs_close` | look a name up in the root directory (creating it if asked) and take a reference, as one atomic step; drop a reference |
| | `vsfs_unlink` | remove a name; free its file now, or at its last close if it is open |
| | `vsfs_read`, `vsfs_write` | file I/O under the file's lock (`rw[ino]`) |
| | `vsfs_stat`, `vsfs_readdir` | report a file's record; list the names of the root directory |

Everything you need is in `vsfs/`: the two headers, your two files, the provided code of the same layers (`inode_provided.c`, `fs_provided.c`: read them first, they are the model for yours) and `vdisk.h` (`vdisk_read` and `vdisk_write`, whole blocks). `harness/` runs and checks your code; you never need to open it.

```
harness/apps/     test programs (many threads): fs_open, fs_read, fs_write, ...
harness/kernel/   descriptor table and offsets            → vsfs_open, vsfs_read, vsfs_unlink, ...
vsfs/fs.c         YOURS (+ fs_provided.c)                  → inode_*
vsfs/inode.c      YOURS (+ inode_provided.c, the allocator) → vdisk_read, vdisk_write
harness/disk/     the disk: no cache, no locks
```

**Change no other file.** The grader replaces every file except `vsfs/inode.c` and `vsfs/fs.c` with its official copy.

## 2. Getting Started

Work on the CSE Linux machines; grading is on the W135 lab machines.

```bash
make                                 # build everything
make test                            # = ./grade.py: run every test and print the score
./grade.py --list                    # every test, its points, and the exact command of each run
./grade.py A_inode                   # only the tests whose name contains A_inode
build/test_inode --run bmap_direct   # one unit test
```

The skeleton returns `-ENOSYS` and scores 0. Work bottom up: `inode.c` until `build/test_inode` passes, then `fs.c` (`build/test_fs`, then section B); the tutorial gives the order.

## 3. The Contract

1. **Atomic file I/O.** A read and a write of one file never interleave: each sees all or none of the other.
2. **Atomic namespace.** Lookup, create and unlink are atomic with respect to each other: threads that open one new name with create all get the same inode, and no name exists twice.
3. **Unlink while open.** The name goes at once; open references keep working; the last close frees the file.
4. **No global lock.** A call on one file never waits for another file's data I/O, only for brief metadata I/O (bitmaps, inode table, directory). Reads of one file run together; a write excludes every other call on its file.
5. **Dumb disk.** Never two requests to one block in flight together when either is a write; the disk counts them.
6. **Write-through.** Every effect is on disk when the call returns.

## 4. Rules

`make check-symbols` checks them, and `./grade.py` runs it first: **if it fails, nothing runs and the score is 0.**

- **Locks:** only `pthread_mutex_t`, `pthread_cond_t` and `pthread_rwlock_t`, with their plain blocking calls (no atomics, spinning, `trylock`, sleeping, timed waits).
- **Nothing else:** the disk only through `vdisk_read`, `vdisk_write`, `vdisk_nblocks`; no host files, threads or signals, and no calls into `harness/`. `printf` and `fprintf(stderr, ...)` are fine.
- **Layers:** `inode.c` calls only `inode.h`, `fs.c` only `fs.h` and the `inode_*` functions. Make helpers `static`.
- The source check is a text search, comments included (`BANNED_SOURCE` in the `Makefile`). Compile warning-free with `-Wall -Wextra`.

## 5. Grading

| Section | Points | What it checks |
| --- | --- | --- |
| A. Layer units | 25 | each layer alone, over a fake of the layer below |
| B. Sequential full stack | 25 | one thread, one case per behaviour |
| C. Concurrent applications | 40 | many threads on separate files and on one file |
| D. Progress and disk contract | 10 | no global lock; no conflicting disk requests |

- A test of B, C or D formats the disk, runs, checks the disk with `vsfs-fsck`, remounts it in a fresh process, and checks again. A test of C earns 60% for its run and 40% for the checks after it.
- Every test of C and D runs three times: plain, under ThreadSanitizer (data races) and under valgrind's memcheck (memory errors, leaks). It counts only if all three pass. `./grade.py --list` and `logs/<test>.log` show each run's command.
- **The grader's score is your grade.** No hidden tests, no manual regrading. Officially the staff run `./grade.py` five times on a W135 machine and average the middle three. The score is out of 100; there is no extra credit.
