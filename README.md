# Operating Systems Project: Multithreaded Folder Scanner

A three-stage C search engine and duplicate detector (`scanner`, `indexer`, and `query`) built with POSIX threads (`pthreads`).

## Build & Run

Build all three executables:
```bash
make all
```

Run the full default pipeline (creates `test_dir`, scans with 4 threads, builds `index.txt`, and runs a sample query):
```bash
make run
```

Run single-threaded vs. multithreaded manually:
```bash
./scanner /path/to/folder -t 1 | ./indexer index_1t.txt
./scanner /path/to/folder -t 4 | ./indexer index_4t.txt
```

Run timing-only benchmarks (without piping file contents to stdout):
```bash
./scanner /path/to/folder -t 1 --no-emit
./scanner /path/to/folder -t 4 --no-emit
```

Search the generated index (one-shot or interactive mode):
```bash
./query -i index.txt operating threads
./query -i index.txt
```

Clean compiled binaries and index files:
```bash
make clean
```

## Architecture & Data Structures

### Thread-Safe Directory Queue (`DirQueue`)
- Implemented as a dynamically allocated FIFO linked list of directory paths shared across worker threads.
- Synchronized with a `pthread_mutex_t` and `pthread_cond_t`.
- Tracks `active_workers` and a `shutdown` flag: when a worker pops a directory, `active_workers` increments; when it finishes scanning that directory, `active_workers` decrements. When the queue is empty and `active_workers == 0`, `shutdown` is set and `pthread_cond_broadcast()` wakes all waiting threads so they exit cleanly without deadlocking.
- When `-t 1` is passed, `scanner` runs `worker_thread()` directly on the main thread for a true sequential single-threaded run.

### Visited Directory Set (`VisitedSet`)
- Tracks visited directories by their `(st_dev, st_ino)` device and inode pair obtained via `lstat()`, protected by a dedicated mutex.
- Before any subdirectory is pushed onto the queue, `visited_add()` checks if its `(dev, ino)` has already been seen, preventing infinite loops from cyclic links or duplicate traversal.

### Duplicate File & Folder Detection
- Each processed file's contents are hashed using 64-bit FNV-1a and recorded in a mutex-protected `FileTable`.
- **Duplicate files:** Files sharing the same content hash and byte size are grouped and reported.
- **Duplicate folders:** Two folders qualify as duplicates when they contain the same count of direct regular files with identical filenames and identical file content hashes (computed by sorting each directory's files by filename and hashing the `(filename, file_hash)` sequence). Folder names alone are never treated as proof of duplication.

## Scanner-to-Indexer Message Format
`scanner` writes file records to `stdout` (protected by `stdout_lock` so threads never interleave output) and writes scan summaries, timings, and duplicate reports to `stderr`:

```text
FILE:<full_file_path>
<raw file contents>
END_FILE
```

## Saved Index Format (`index.txt`)
`indexer` splits text into lowercase alphanumeric tokens, sorts all `(word, path)` pairs, deduplicates paths per word, and writes one tab-separated line per unique word:

```text
<word>\t<path_1>\t<path_2>\t...
```

`query` loads `index.txt`, sorts entries, and uses binary search (`bsearch`) to intersect the file lists for all requested search terms.

## Performance Comparison (Single-Threaded vs. Multithreaded)

Tested on 2,050 text files across 41 directories (including one 50-file duplicate directory pair) after a warm-up run to keep OS page-cache conditions consistent. Output equivalence was verified with `diff` on the generated index files and identical file/duplicate counts in the scan summaries.

| Mode | Threads | Elapsed Time (s) | Identical Output? |
| :--- | :---: | :---: | :---: |
| Single-threaded | 1 | 0.016073 | Yes (baseline) |
| Multithreaded | 2 | 0.009332 | Yes |
| Multithreaded | 4 | 0.006464 | Yes |
| Multithreaded | 8 | 0.005538 | Yes |

Multithreading reduced execution time from 0.016073 s (1 thread) to 0.006464 s (4 threads, ~2.5x speedup) and 0.005538 s (8 threads, ~2.9x speedup) while producing byte-for-byte identical index files and duplicate reports. Speedup is sub-linear because worker threads contend on shared mutex locks (the directory queue, visited set, file table, and counters) and serialize on kernel filesystem calls. With files served largely from the OS page cache after warm-up, thread creation and synchronization overhead produce diminishing returns beyond 4 threads.
