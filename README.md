# Operating Systems Project: Multithreaded Folder Scanner

A three-stage C search engine and duplicate detector (`scanner`, `indexer`, and `query`) built with POSIX threads (`pthreads`).

## Build & Run

Build all three executables:
```bash
make all
```

Run the full default pipeline (scans `test_dir` with 4 threads, builds `index.txt`, and runs a sample query):
```bash
make run
```

Override the target directory or thread count:
```bash
make run DIR=/path/to/folder THREADS=4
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
- When `-t 1` is passed, `scanner` executes `worker_thread()` directly on the main thread for a true sequential single-threaded run.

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

Tested on `[FILL IN: e.g., 2,050 text files across 41 folders]`:

| Mode | Threads | Elapsed Time (s) | Identical Output? |
| :--- | :---: | :---: | :---: |
| Single-threaded | 1 | [FILL IN] | Yes (baseline) |
| Multithreaded | 2 | [FILL IN] | [FILL IN] |
| Multithreaded | 4 | [FILL IN] | [FILL IN] |
| Multithreaded | 8 | [FILL IN] | [FILL IN] |

[FILL IN 2–4 sentences once you have the numbers from Ubuntu.]