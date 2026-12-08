/* ============================================================================
 * ORAL EXAM QUICK CHEAT SHEET — HOW THIS PROGRAM FITS THE PIPELINE
 * ============================================================================
 * 1. PIPELINE: ./scanner <dir> -t 4 | ./indexer index.txt   --->   ./query -i index.txt <words>
 *    - scanner.c: Crawls folders with pthreads, hashes files/folders for duplicates,
 *                 streams raw file text to stdout (pipe) and summaries to stderr (screen).
 *    - indexer.c: Reads scanner's stdout via Linux pipe while scanner runs, lowercases
 *                 words, sorts (word, path) pairs, deduplicates, writes tab-separated index.txt.
 *    - query.c:   Loads index.txt, splits on tabs ('\t') so paths with spaces don't break,
 *                 uses binary search (bsearch) to run an AND intersection search.
 *
 * 2. WHY 8 THREADS IS NOT 8x FASTER (Sub-linear Speedup):
 *    - Mutex contention: threads still take turns waiting on shared locks
 *      (queue, visited, file_table, stats, stdout).
 *    - OS kernel serialization on filesystem calls + thread create/join overhead on small files.
 * ============================================================================ */

// Exposes POSIX functions (strdup, lstat, clock_gettime) on Linux.
// WHAT IF REMOVED: Compiling with strict C flags throws implicit declaration errors.
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define MAX_PATH_LEN 4096
// WHY 10MB CAP: Prevents a single huge binary/log file from blowing up RAM via malloc().
#define MAX_FILE_SIZE (10 * 1024 * 1024) // Skip files > 10MB

/* ---------------- 64-bit FNV-1a Hashing ---------------- */
// Standard 64-bit FNV-1a starting seed. Used to fingerprint file contents and folders.
static uint64_t fnv1a_init(void) { return 14695981039346656037ULL; }

// Fast, deterministic, non-cryptographic byte hash: identical bytes ALWAYS give the same hash.
// IMPORTANT: Input order matters — hashing (A then B) != hashing (B then A).
static uint64_t fnv1a_update(uint64_t hash, const void *data, size_t len) {
    const unsigned char *bytes = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

/* ---------------- Thread-Safe Directory Queue ---------------- */
typedef struct QueueNode {
    char *path;
    struct QueueNode *next;
} QueueNode;

// Shared FIFO linked-list work queue holding directory paths waiting to be scanned.
// WHY BOTH 'head == NULL' AND 'active_workers == 0' ARE NEEDED TO SHUT DOWN:
//   - At startup, main() pushes ONLY root_dir. Thread 1 pops it -> queue is now empty,
//     but active_workers == 1 because Thread 1 is still scanning and may discover subfolders.
//   - Work is ONLY truly finished when queue is empty AND active_workers == 0.
typedef struct {
    QueueNode *head;
    QueueNode *tail;
    int active_workers;
    bool shutdown;
    pthread_mutex_t lock; // Padlock: only 1 thread modifies head/tail/active_workers/shutdown at a time.
    pthread_cond_t cond;  // Wake-up bell: lets idle threads sleep with 0% CPU (no busy-waiting).
} DirQueue;

static void queue_init(DirQueue *q) {
    q->head = q->tail = NULL;
    q->active_workers = 0;
    q->shutdown = false;
    pthread_mutex_init(&q->lock, NULL);
    pthread_cond_init(&q->cond, NULL);
}

// Adds a newly discovered folder to the back of the queue and wakes 1 sleeping worker.
// WHAT IF NO MUTEX: Two threads pushing/popping simultaneously corrupt head/tail pointers -> crash.
static void queue_push(DirQueue *q, const char *path) {
    QueueNode *node = malloc(sizeof(QueueNode));
    if (!node) return;
    node->path = strdup(path);
    node->next = NULL;

    pthread_mutex_lock(&q->lock);
    if (q->tail) {
        q->tail->next = node;
        q->tail = node;
    } else {
        q->head = q->tail = node;
    }
    // Signal wakes ONE sleeping thread because we just added ONE folder for it to grab.
    pthread_cond_signal(&q->cond);
    pthread_mutex_unlock(&q->lock);
}

// Pops the next folder path for a worker. Returns NULL when all work in the program is done.
static char *queue_pop(DirQueue *q) {
    pthread_mutex_lock(&q->lock);

    // WHY 'while' INSTEAD OF 'if' AROUND pthread_cond_wait():
    //   1. Spurious wakeups: Linux/POSIX can wake a thread even when nobody signaled.
    //   2. Stolen work: Another thread can sneak in, grab the lock, and pop the only item
    //      before this thread reacquires the lock.
    //   WHAT IF CHANGED TO 'if': Thread skips re-checking q->head == NULL, reads NULL -> SEGFAULT.
    while (q->head == NULL) {
        // WHY CHECK active_workers == 0:
        //   If active_workers > 0, another thread is still scanning a folder and might push
        //   more subfolders. Without this check, Threads 2-4 would see an empty queue right
        //   after Thread 1 pops root_dir and exit early before subdirectories are discovered.
        if (q->active_workers == 0) {
            q->shutdown = true;
            // WHY broadcast() INSTEAD OF signal() ON SHUTDOWN:
            //   signal() only wakes ONE sleeping thread. If 3 threads are asleep, 1 wakes up
            //   and exits while the other 2 sleep forever -> DEADLOCK (program hangs at pthread_join).
            //   broadcast() wakes ALL sleeping threads so every thread sees shutdown == true and exits.
            pthread_cond_broadcast(&q->cond);
            pthread_mutex_unlock(&q->lock);
            return NULL;
        }
        // Automatically unlocks q->lock, puts thread to sleep (0% CPU), and re-locks on wakeup.
        pthread_cond_wait(&q->cond, &q->lock);
        if (q->shutdown && q->head == NULL) {
            pthread_mutex_unlock(&q->lock);
            return NULL;
        }
    }

    QueueNode *node = q->head;
    q->head = node->next;
    if (!q->head) q->tail = NULL;
    // Increment active_workers BEFORE unlocking so no other thread thinks work is done.
    q->active_workers++;
    pthread_mutex_unlock(&q->lock);

    char *path = node->path;
    free(node);
    return path;
}

// Called AFTER a worker finishes scanning a folder and pushing all its subdirectories.
// WHAT IF FORGOTTEN: active_workers never hits 0, so waiting threads hang forever (deadlock).
static void queue_task_done(DirQueue *q) {
    pthread_mutex_lock(&q->lock);
    q->active_workers--;
    if (q->head == NULL && q->active_workers == 0) {
        q->shutdown = true;
        // Wake ALL sleeping threads so none stay stuck in pthread_cond_wait (deadlock).
        pthread_cond_broadcast(&q->cond);
    }
    pthread_mutex_unlock(&q->lock);
}

static void queue_destroy(DirQueue *q) {
    pthread_mutex_destroy(&q->lock);
    pthread_cond_destroy(&q->cond);
}

/* ---------------- Visited Directory Set (dev + ino) ---------------- */
// Unique physical fingerprint of a directory: (device/drive ID, inode number).
// WHY NOT JUST STORE PATH STRINGS:
//   Two different path strings (e.g., bind mounts or alternate paths) can point to the exact
//   same physical directory on disk. String comparison would miss that; (dev, ino) catches it.
typedef struct {
    dev_t dev;
    ino_t ino;
} DirId;

typedef struct {
    DirId *items;
    size_t count;
    size_t capacity;
    pthread_mutex_t lock;
} VisitedSet;

static void visited_init(VisitedSet *v) {
    v->items = NULL;
    v->count = v->capacity = 0;
    pthread_mutex_init(&v->lock, NULL);
}

// Atomically checks if (dev, ino) was already seen; if not, records it and returns true.
// WHAT IF SPLIT INTO SEPARATE is_visited() AND mark_visited() LOCKS:
//   Classic CHECK-THEN-ACT RACE CONDITION: Thread 1 checks ("not visited") and unlocks;
//   Thread 2 sneaks in, checks ("not visited"), and unlocks. BOTH threads push the same
//   folder onto the queue -> entire subtree gets scanned twice and duplicated in indexer.
static bool visited_add(VisitedSet *v, dev_t dev, ino_t ino) {
    pthread_mutex_lock(&v->lock);
    for (size_t i = 0; i < v->count; i++) {
        if (v->items[i].dev == dev && v->items[i].ino == ino) {
            pthread_mutex_unlock(&v->lock);
            return false;
        }
    }
    if (v->count == v->capacity) {
        v->capacity = v->capacity ? v->capacity * 2 : 64;
        v->items = realloc(v->items, v->capacity * sizeof(DirId));
    }
    v->items[v->count++] = (DirId){dev, ino};
    pthread_mutex_unlock(&v->lock);
    return true;
}

static void visited_destroy(VisitedSet *v) {
    free(v->items);
    pthread_mutex_destroy(&v->lock);
}

/* ---------------- File & Folder Records (for Duplicates) ---------------- */
typedef struct {
    char *path;
    char *dir_path;
    char *filename;
    uint64_t hash;
    size_t size;
} FileRecord;

typedef struct {
    char *dir_path;
    uint64_t folder_hash;
    size_t file_count;
} FolderRecord;

// Mutex-protected dynamic array storing every processed file's hash/path for duplicate reports.
typedef struct {
    FileRecord *files;
    size_t count;
    size_t capacity;
    pthread_mutex_t lock;
} FileTable;

static void filetable_init(FileTable *ft) {
    ft->files = NULL;
    ft->count = ft->capacity = 0;
    pthread_mutex_init(&ft->lock, NULL);
}

// Appends one file record to the shared FileTable.
// WHY strdup(): scan_directory() reuses its local full_path buffer on every readdir() loop;
// without strdup(), all stored paths would point to overwritten/freed memory.
static void filetable_add(FileTable *ft, const char *path, const char *dir_path,
                          const char *filename, uint64_t hash, size_t size) {
    pthread_mutex_lock(&ft->lock);
    if (ft->count == ft->capacity) {
        ft->capacity = ft->capacity ? ft->capacity * 2 : 128;
        ft->files = realloc(ft->files, ft->capacity * sizeof(FileRecord));
    }
    ft->files[ft->count++] = (FileRecord){
        .path = strdup(path),
        .dir_path = strdup(dir_path),
        .filename = strdup(filename),
        .hash = hash,
        .size = size
    };
    pthread_mutex_unlock(&ft->lock);
}

static void filetable_destroy(FileTable *ft) {
    for (size_t i = 0; i < ft->count; i++) {
        free(ft->files[i].path);
        free(ft->files[i].dir_path);
        free(ft->files[i].filename);
    }
    free(ft->files);
    pthread_mutex_destroy(&ft->lock);
}

/* ---------------- Shared Global State ---------------- */
// Passed by pointer to every worker_thread() instead of using messy global variables.
// WHY FINE-GRAINED LOCKING (5 separate mutexes instead of 1 giant mutex):
//   Reduces lock contention. Example: while Thread 1 holds stdout_lock to write to the pipe,
//   Thread 2 can still pop a folder from DirQueue or update FileTable without waiting.
typedef struct {
    DirQueue queue;
    VisitedSet visited;
    FileTable file_table;
    pthread_mutex_t stdout_lock;
    pthread_mutex_t stats_lock;
    size_t files_examined;
    size_t files_processed;
    size_t files_skipped;
    size_t files_failed;
    bool emit_to_stdout;
} ScannerState;

/* ---------------- Core Processing Logic ---------------- */
// Reads one regular file, computes its FNV-1a hash, records it in FileTable, and emits it to stdout.
// WHY NOT LOCK THE ENTIRE FUNCTION WITH ONE MUTEX:
//   Disk I/O (fread) and hashing (fnv1a_update) are the heavy work and run on each thread's
//   own private buffer (buf). Locking all of process_file() would serialize execution back
//   down to 1 thread at a time and defeat the entire point of multithreading.
static void process_file(ScannerState *st, const char *dir_path,
                         const char *filename, const char *full_path,
                         const struct stat *sb) {
    // WHY LOCK A 1-LINE INCREMENT (files_examined++):
    //   '++' is NOT atomic in C; CPU executes 3 steps: (1) Read, (2) Add 1, (3) Write back.
    //   WHAT IF UNLOCKED: Race condition (lost update) — two threads both read 10, both add 1,
    //   and both write 11 instead of 12, causing inaccurate stats.
    pthread_mutex_lock(&st->stats_lock);
    st->files_examined++;
    pthread_mutex_unlock(&st->stats_lock);

    if ((size_t)sb->st_size > MAX_FILE_SIZE) {
        pthread_mutex_lock(&st->stats_lock);
        st->files_skipped++;
        pthread_mutex_unlock(&st->stats_lock);
        return;
    }

    FILE *fp = fopen(full_path, "rb");
    if (!fp) {
        pthread_mutex_lock(&st->stats_lock);
        st->files_failed++;
        pthread_mutex_unlock(&st->stats_lock);
        return;
    }

    size_t size = (size_t)sb->st_size;
    char *buf = malloc(size + 1);
    if (!buf) {
        fclose(fp);
        pthread_mutex_lock(&st->stats_lock);
        st->files_failed++;
        pthread_mutex_unlock(&st->stats_lock);
        return;
    }

    // UNLOCKED PARALLEL WORK: Each thread reads & hashes into its own private 'buf'.
    size_t nread = fread(buf, 1, size, fp);
    fclose(fp);
    buf[nread] = '\0';

    uint64_t hash = fnv1a_update(fnv1a_init(), buf, nread);
    filetable_add(&st->file_table, full_path, dir_path, filename, hash, nread);

    // Emit FILE:<path> -> raw bytes -> END_FILE to stdout (connected to indexer via Linux pipe).
    // WHAT IF stdout_lock IS REMOVED:
    //   Threads INTERLEAVE their writes (e.g., Thread 1 prints half of fileA, Thread 2 cuts
    //   in and prints fileB), scrambling the FILE:/END_FILE framing and corrupting indexer.
    if (st->emit_to_stdout) {
        pthread_mutex_lock(&st->stdout_lock);
        printf("FILE:%s\n", full_path);
        fwrite(buf, 1, nread, stdout);
        // NEWLINE GUARD: Guarantees END_FILE starts on its own line even if the file didn't end
        // with '\n' (otherwise "helloEND_FILE" gets glued together and indexer misses END_FILE).
        if (nread == 0 || buf[nread - 1] != '\n') putchar('\n');
        printf("END_FILE\n");
        pthread_mutex_unlock(&st->stdout_lock);
    }

    free(buf);

    pthread_mutex_lock(&st->stats_lock);
    st->files_processed++;
    pthread_mutex_unlock(&st->stats_lock);
}

// Opens one folder, enqueues unseen subdirectories, and processes regular files.
static void scan_directory(ScannerState *st, const char *dir_path) {
    DIR *dir = opendir(dir_path);
    if (!dir) {
        // Permission denied or vanished folder: record failure and keep going (don't crash).
        pthread_mutex_lock(&st->stats_lock);
        st->files_failed++;
        pthread_mutex_unlock(&st->stats_lock);
        return;
    }

    struct dirent *entry;
    char full_path[MAX_PATH_LEN];

    while ((entry = readdir(dir)) != NULL) {
        // Skip "." (current dir) and ".." (parent dir) to avoid bouncing in place or walking upward.
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        int written = snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, entry->d_name);
        if (written < 0 || (size_t)written >= sizeof(full_path)) {
            pthread_mutex_lock(&st->stats_lock);
            st->files_skipped++;
            pthread_mutex_unlock(&st->stats_lock);
            continue;
        }

        // WHY lstat() INSTEAD OF stat():
        //   stat() follows symbolic links (shortcuts) and treats a link to a parent folder as
        //   a real directory -> infinite loop. lstat() inspects the symlink itself so S_ISDIR
        //   is false and the link safely falls into the 'else' branch (skipped).
        struct stat sb;
        if (lstat(full_path, &sb) != 0) {
            pthread_mutex_lock(&st->stats_lock);
            st->files_failed++;
            pthread_mutex_unlock(&st->stats_lock);
            continue;
        }

        if (S_ISDIR(sb.st_mode)) {
            // Only push subdirectories whose (dev, ino) hasn't been visited yet.
            if (visited_add(&st->visited, sb.st_dev, sb.st_ino)) {
                queue_push(&st->queue, full_path);
            }
        } else if (S_ISREG(sb.st_mode)) {
            process_file(st, dir_path, entry->d_name, full_path, &sb);
        } else {
            // Symlinks, FIFOs (named pipes), sockets, device files -> skip safely.
            pthread_mutex_lock(&st->stats_lock);
            st->files_skipped++;
            pthread_mutex_unlock(&st->stats_lock);
        }
    }

    // Releases the OS file descriptor. WHAT IF FORGOTTEN: FD leak -> hits Linux open-file limit.
    closedir(dir);
}

// Worker loop run by every pthread (and called directly by main when -t 1).
static void *worker_thread(void *arg) {
    ScannerState *st = (ScannerState *)arg;
    while (true) {
        char *dir_path = queue_pop(&st->queue);
        if (!dir_path) break; // NULL = queue empty AND active_workers == 0 -> all done.
        scan_directory(st, dir_path);
        free(dir_path);
        // MUST BE CALLED *AFTER* scan_directory() FINISHES PUSHING SUBDIRECTORIES!
        // WHAT IF MOVED BEFORE scan_directory(): active_workers drops to 0 while queue is empty,
        // tricking waiting threads into shutting down before root_dir's subfolders are pushed.
        queue_task_done(&st->queue);
    }
    return NULL;
}

/* ---------------- Duplicate Reporting ---------------- */
// WHY NO MUTEX LOCKS ARE NEEDED IN ANY REPORTING FUNCTION BELOW:
//   These run AFTER pthread_join() finishes. All worker threads are already terminated, so
//   main() is the ONLY thread running -> zero possibility of race conditions.

// Sort files by content hash (path is tie-breaker for clean output).
static int cmp_file_by_hash(const void *a, const void *b) {
    const FileRecord *fa = (const FileRecord *)a;
    const FileRecord *fb = (const FileRecord *)b;
    if (fa->hash < fb->hash) return -1;
    if (fa->hash > fb->hash) return 1;
    return strcmp(fa->path, fb->path);
}

// Sort files by directory first, then ALPHABETICALLY by filename inside each directory.
// WHY ALPHABETICAL FILENAME SORTING IS MANDATORY:
//   readdir() and multiple threads visit files in unpredictable orders. Because hashing is
//   order-sensitive (hash(a, b) != hash(b, a)), sorting filenames guarantees two identical
//   folders always hash their files in the exact same order and produce matching folder hashes.
static int cmp_file_by_dir(const void *a, const void *b) {
    const FileRecord *fa = (const FileRecord *)a;
    const FileRecord *fb = (const FileRecord *)b;
    int d = strcmp(fa->dir_path, fb->dir_path);
    if (d != 0) return d;
    return strcmp(fa->filename, fb->filename);
}

static int cmp_folder_by_hash(const void *a, const void *b) {
    const FolderRecord *fa = (const FolderRecord *)a;
    const FolderRecord *fb = (const FolderRecord *)b;
    if (fa->folder_hash < fb->folder_hash) return -1;
    if (fa->folder_hash > fb->folder_hash) return 1;
    return strcmp(fa->dir_path, fb->dir_path);
}

// Finds duplicate files by content (ignores filenames). Prints to stderr so pipe stays clean.
static size_t report_duplicate_files(FileTable *ft) {
    if (ft->count < 2) return 0;
    qsort(ft->files, ft->count, sizeof(FileRecord), cmp_file_by_hash);

    size_t dup_groups = 0;
    size_t i = 0;
    while (i < ft->count) {
        size_t j = i + 1;
        // Require BOTH matching 64-bit hash AND matching byte size (guards against rare collisions).
        while (j < ft->count && ft->files[j].hash == ft->files[i].hash &&
               ft->files[j].size == ft->files[i].size) {
            j++;
        }
        if (j - i > 1) {
            dup_groups++;
            fprintf(stderr, "  [Duplicate File Group %zu] (hash: %016llx, %zu bytes)\n",
                    dup_groups, (unsigned long long)ft->files[i].hash, ft->files[i].size);
            for (size_t k = i; k < j; k++) {
                fprintf(stderr, "    - %s\n", ft->files[k].path);
            }
        }
        i = j;
    }
    return dup_groups;
}

// Finds duplicate folders by hashing each folder's sorted (filename, file_hash) contents.
// WHY folderA AND folderB STILL MATCH: The folder's own name is NEVER included in the hash —
// only the sorted filenames and content hashes of the files inside it.
static size_t report_duplicate_folders(FileTable *ft) {
    if (ft->count == 0) return 0;

    // Group files by directory and sort filenames alphabetically for a deterministic hash.
    qsort(ft->files, ft->count, sizeof(FileRecord), cmp_file_by_dir);

    FolderRecord *folders = malloc(ft->count * sizeof(FolderRecord));
    size_t folder_count = 0;

    size_t i = 0;
    while (i < ft->count) {
        const char *cur_dir = ft->files[i].dir_path;
        uint64_t fhash = fnv1a_init();
        size_t fcount = 0;

        while (i < ft->count && strcmp(ft->files[i].dir_path, cur_dir) == 0) {
            fhash = fnv1a_update(fhash, ft->files[i].filename, strlen(ft->files[i].filename));
            fhash = fnv1a_update(fhash, &ft->files[i].hash, sizeof(uint64_t));
            fcount++;
            i++;
        }
        folders[folder_count++] = (FolderRecord){
            .dir_path = (char *)cur_dir,
            .folder_hash = fhash,
            .file_count = fcount
        };
    }

    qsort(folders, folder_count, sizeof(FolderRecord), cmp_folder_by_hash);

    size_t dup_folder_groups = 0;
    i = 0;
    while (i < folder_count) {
        size_t j = i + 1;
        while (j < folder_count &&
               folders[j].folder_hash == folders[i].folder_hash &&
               folders[j].file_count == folders[i].file_count) {
            j++;
        }
        if (j - i > 1) {
            dup_folder_groups++;
            fprintf(stderr, "  [Duplicate Folder Group %zu] (%zu matching files)\n",
                    dup_folder_groups, folders[i].file_count);
            for (size_t k = i; k < j; k++) {
                fprintf(stderr, "    - %s\n", folders[k].dir_path);
            }
        }
        i = j;
    }

    free(folders);
    return dup_folder_groups;
}

/* ---------------- Main ---------------- */
int main(int argc, char *argv[]) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <root_dir> [-t <threads>] [--no-emit]\n", argv[0]);
        return 1;
    }

    const char *root_dir = argv[1];
    int num_threads = 4;
    bool emit_to_stdout = true;

    // Optional flags: -t <threads> for thread count, --no-emit for clean timing benchmarks.
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            num_threads = atoi(argv[++i]);
            if (num_threads < 1) num_threads = 1;
        } else if (strcmp(argv[i], "--no-emit") == 0) {
            emit_to_stdout = false;
        }
    }

    // Validate root_dir exists and is a directory before spawning any threads.
    struct stat root_sb;
    if (lstat(root_dir, &root_sb) != 0 || !S_ISDIR(root_sb.st_mode)) {
        fprintf(stderr, "Error: '%s' is not a valid directory.\n", root_dir);
        return 1;
    }

    ScannerState st = {0};
    queue_init(&st.queue);
    visited_init(&st.visited);
    filetable_init(&st.file_table);
    pthread_mutex_init(&st.stdout_lock, NULL);
    pthread_mutex_init(&st.stats_lock, NULL);
    st.emit_to_stdout = emit_to_stdout;

    // Seed VisitedSet and DirQueue with root_dir BEFORE workers start.
    visited_add(&st.visited, root_sb.st_dev, root_sb.st_ino);
    queue_push(&st.queue, root_dir);

    // CLOCK_MONOTONIC measures true elapsed time (immune to system wall-clock jumps).
    struct timespec t_start, t_end;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    if (num_threads == 1) {
        // True single-threaded sequential mode (zero pthread_create/join overhead).
        worker_thread(&st);
    } else {
        // Multithreaded mode: spawn N workers and wait until EVERY worker exits.
        pthread_t *threads = malloc((size_t)num_threads * sizeof(pthread_t));
        for (int i = 0; i < num_threads; i++) {
            pthread_create(&threads[i], NULL, worker_thread, &st);
        }
        // WHAT IF pthread_join() IS REMOVED:
        //   main() immediately prints empty/incomplete stats, frees FileTable/Queue out from
        //   under still-running workers (crash), and returns — killing the entire process mid-scan.
        for (int i = 0; i < num_threads; i++) {
            pthread_join(threads[i], NULL);
        }
        free(threads);
    }

    clock_gettime(CLOCK_MONOTONIC, &t_end);
    double elapsed = (t_end.tv_sec - t_start.tv_sec) +
                     (t_end.tv_nsec - t_start.tv_nsec) / 1e9;

    // WHY stderr INSTEAD OF stdout:
    //   stdout is wired into the Linux pipe feeding indexer.c. Printing summaries to stderr
    //   displays them on your terminal without leaking into the pipe and corrupting index.txt.
    fprintf(stderr, "\n================ SCAN SUMMARY ================\n");
    fprintf(stderr, "Mode:             %s\n", num_threads == 1 ? "Single-threaded" : "Multithreaded");
    fprintf(stderr, "Threads:          %d\n", num_threads);
    fprintf(stderr, "Elapsed Time:     %.6f seconds\n", elapsed);
    fprintf(stderr, "Files Examined:   %zu\n", st.files_examined);
    fprintf(stderr, "Files Processed:  %zu\n", st.files_processed);
    fprintf(stderr, "Files Skipped:    %zu\n", st.files_skipped);
    fprintf(stderr, "Files Failed:     %zu\n", st.files_failed);
    fprintf(stderr, "----------------------------------------------\n");
    fprintf(stderr, "Duplicate Files:\n");
    size_t dup_files = report_duplicate_files(&st.file_table);
    if (dup_files == 0) fprintf(stderr, "  None found.\n");

    fprintf(stderr, "Duplicate Folders:\n");
    size_t dup_folders = report_duplicate_folders(&st.file_table);
    if (dup_folders == 0) fprintf(stderr, "  None found.\n");
    fprintf(stderr, "==============================================\n");

    filetable_destroy(&st.file_table);
    visited_destroy(&st.visited);
    queue_destroy(&st.queue);
    pthread_mutex_destroy(&st.stdout_lock);
    pthread_mutex_destroy(&st.stats_lock);

    return 0;
}