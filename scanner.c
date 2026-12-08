// Exposes POSIX functions like strdup(), lstat(), and clock_gettime() on Linux.
// Without this, compiling with strict C flags throws implicit declaration errors.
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
// Cap file reads at 10MB so a huge binary/log file doesn't eat all RAM.
#define MAX_FILE_SIZE (10 * 1024 * 1024) // Skip files > 10MB

/* ---------------- 64-bit FNV-1a Hashing ---------------- */
// Standard 64-bit FNV-1a offset basis. Used to fingerprint file contents and folders.
static uint64_t fnv1a_init(void) { return 14695981039346656037ULL; }

// Hashes a block of bytes into a 64-bit value (fast, deterministic, non-cryptographic).
// Identical bytes always produce the same hash across runs and across threads.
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

// Shared FIFO work queue holding directory paths waiting to be scanned.
// 'active_workers' tracks how many threads are currently scanning a directory.
// We need both an empty queue AND active_workers == 0 to know no new subdirs can appear.
typedef struct {
    QueueNode *head;
    QueueNode *tail;
    int active_workers;
    bool shutdown;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} DirQueue;

static void queue_init(DirQueue *q) {
    q->head = q->tail = NULL;
    q->active_workers = 0;
    q->shutdown = false;
    pthread_mutex_init(&q->lock, NULL);
    pthread_cond_init(&q->cond, NULL);
}

// Adds a directory path to the back of the queue and wakes one sleeping worker.
// Without the mutex, concurrent pushes/pops would corrupt head/tail pointers.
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
    // Wake one waiting worker since at least one new directory is now ready.
    pthread_cond_signal(&q->cond);
    pthread_mutex_unlock(&q->lock);
}

// Pops the next directory for a worker to scan. Returns NULL when all work is done.
static char *queue_pop(DirQueue *q) {
    pthread_mutex_lock(&q->lock);

    // Must be a while-loop (not an if) because of spurious wakeups and because another
    // thread could grab the only item before this thread reacquires the lock.
    while (q->head == NULL) {
        // If queue is empty AND nobody is busy scanning, no more subdirs can be added.
        // Without checking active_workers, waiting threads would exit early while
        // another thread is still scanning root_dir and hasn't pushed subdirs yet.
        if (q->active_workers == 0) {
            q->shutdown = true;
            // Must broadcast (not signal) so ALL waiting threads wake up and exit.
            // Using signal() here would leave other threads stuck asleep (deadlock).
            pthread_cond_broadcast(&q->cond);
            pthread_mutex_unlock(&q->lock);
            return NULL;
        }
        // Releases lock while sleeping and automatically reacquires it on wakeup.
        pthread_cond_wait(&q->cond, &q->lock);
        if (q->shutdown && q->head == NULL) {
            pthread_mutex_unlock(&q->lock);
            return NULL;
        }
    }

    QueueNode *node = q->head;
    q->head = node->next;
    if (!q->head) q->tail = NULL;
    // Mark this worker active before unlocking so no other thread triggers early shutdown.
    q->active_workers++;
    pthread_mutex_unlock(&q->lock);

    char *path = node->path;
    free(node);
    return path;
}

// Called after a worker finishes scanning a directory (and pushing any subdirs it found).
// If this wasn't called, active_workers would never hit 0 and threads would hang forever.
static void queue_task_done(DirQueue *q) {
    pthread_mutex_lock(&q->lock);
    q->active_workers--;
    if (q->head == NULL && q->active_workers == 0) {
        q->shutdown = true;
        pthread_cond_broadcast(&q->cond);
    }
    pthread_mutex_unlock(&q->lock);
}

static void queue_destroy(DirQueue *q) {
    pthread_mutex_destroy(&q->lock);
    pthread_cond_destroy(&q->cond);
}

/* ---------------- Visited Directory Set (dev + ino) ---------------- */
// Uniquely identifies a directory by filesystem device ID + inode number.
// Safer than comparing path strings because different paths (or mounts/links) can point
// to the exact same underlying directory.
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

// Checks if (dev, ino) was already seen; if not, records it and returns true.
// Lookup and insert happen under the same lock so two threads can't both see "not visited"
// and push the same directory twice (classic check-then-act race condition).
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
// Stores metadata and content hash for one processed file.
typedef struct {
    char *path;
    char *dir_path;
    char *filename;
    uint64_t hash;
    size_t size;
} FileRecord;

// Stores the combined fingerprint for one directory (built from its direct files).
typedef struct {
    char *dir_path;
    uint64_t folder_hash;
    size_t file_count;
} FolderRecord;

// Mutex-protected dynamic array collecting every file record across all worker threads.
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

// Appends a file's hash and paths to the shared table.
// Strings are strdup()'d because scan_directory()'s buffers get reused on the next entry.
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
// Bundled into one struct and passed to worker_thread() instead of using global variables.
// Separate locks (queue, visited, file_table, stdout, stats) reduce lock contention
// compared to putting one big lock around everything.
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
// Reads a regular file, computes its content hash, saves it for duplicate detection,
// and streams its contents to stdout for indexer.c.
static void process_file(ScannerState *st, const char *dir_path,
                         const char *filename, const char *full_path,
                         const struct stat *sb) {
    // Counter increments aren't atomic in C; without stats_lock, threads could overwrite
    // each other's updates and report the wrong file counts.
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

    size_t nread = fread(buf, 1, size, fp);
    fclose(fp);
    buf[nread] = '\0';

    // Hash and record the file (hashing happens outside any lock so threads work in parallel).
    uint64_t hash = fnv1a_update(fnv1a_init(), buf, nread);
    filetable_add(&st->file_table, full_path, dir_path, filename, hash, nread);

    // Emit the FILE:/END_FILE block to stdout for the indexer pipe.
    // stdout_lock keeps the entire block atomic; without it, two threads would mix
    // their file contents together and corrupt the indexer's input stream.
    if (st->emit_to_stdout) {
        pthread_mutex_lock(&st->stdout_lock);
        printf("FILE:%s\n", full_path);
        fwrite(buf, 1, nread, stdout);
        // Make sure END_FILE starts on its own line even if the file has no trailing '\n'
        // (otherwise END_FILE gets stuck to the last word and indexer misses it).
        if (nread == 0 || buf[nread - 1] != '\n') putchar('\n');
        printf("END_FILE\n");
        pthread_mutex_unlock(&st->stdout_lock);
    }

    free(buf);

    pthread_mutex_lock(&st->stats_lock);
    st->files_processed++;
    pthread_mutex_unlock(&st->stats_lock);
}

// Opens one directory, pushes unseen subdirectories onto the queue, and processes files.
static void scan_directory(ScannerState *st, const char *dir_path) {
    DIR *dir = opendir(dir_path);
    if (!dir) {
        pthread_mutex_lock(&st->stats_lock);
        st->files_failed++;
        pthread_mutex_unlock(&st->stats_lock);
        return;
    }

    struct dirent *entry;
    char full_path[MAX_PATH_LEN];

    while ((entry = readdir(dir)) != NULL) {
        // Skip "." and ".." so we don't waste time re-statting current/parent dirs
        // (and without VisitedSet, not skipping these would cause infinite recursion).
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        int written = snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, entry->d_name);
        if (written < 0 || (size_t)written >= sizeof(full_path)) {
            pthread_mutex_lock(&st->stats_lock);
            st->files_skipped++;
            pthread_mutex_unlock(&st->stats_lock);
            continue;
        }

        // Use lstat() instead of stat() so we inspect symlinks themselves instead of
        // following them (which prevents symlink cycles from looping forever).
        struct stat sb;
        if (lstat(full_path, &sb) != 0) {
            pthread_mutex_lock(&st->stats_lock);
            st->files_failed++;
            pthread_mutex_unlock(&st->stats_lock);
            continue;
        }

        if (S_ISDIR(sb.st_mode)) {
            // Only enqueue subdirectories we haven't visited yet.
            if (visited_add(&st->visited, sb.st_dev, sb.st_ino)) {
                queue_push(&st->queue, full_path);
            }
        } else if (S_ISREG(sb.st_mode)) {
            process_file(st, dir_path, entry->d_name, full_path, &sb);
        } else {
            // Skip symlinks, FIFOs, sockets, device files, etc.
            pthread_mutex_lock(&st->stats_lock);
            st->files_skipped++;
            pthread_mutex_unlock(&st->stats_lock);
        }
    }

    closedir(dir);
}

// Entry point for each worker thread (also called directly by main when -t 1).
static void *worker_thread(void *arg) {
    ScannerState *st = (ScannerState *)arg;
    while (true) {
        char *dir_path = queue_pop(&st->queue);
        if (!dir_path) break; // NULL signals all work is finished.
        scan_directory(st, dir_path);
        free(dir_path);
        // Must call queue_task_done AFTER scan_directory() finishes pushing subdirs;
        // calling it before could let active_workers hit 0 too early and cut off the scan.
        queue_task_done(&st->queue);
    }
    return NULL;
}

/* ---------------- Duplicate Reporting ---------------- */
// Note: All reporting functions run AFTER pthread_join(), when only main() is running,
// so no mutex locks are needed to sort or read FileTable here.

// Sort files by hash (then path for clean, consistent output order).
static int cmp_file_by_hash(const void *a, const void *b) {
    const FileRecord *fa = (const FileRecord *)a;
    const FileRecord *fb = (const FileRecord *)b;
    if (fa->hash < fb->hash) return -1;
    if (fa->hash > fb->hash) return 1;
    return strcmp(fa->path, fb->path);
}

// Sort files by directory first, then by filename inside each directory.
// Sorting by filename is essential so two identical folders always hash their files
// in the exact same order regardless of thread scheduling or readdir() order.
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

// Groups files with matching content hash AND byte size and prints them to stderr.
static size_t report_duplicate_files(FileTable *ft) {
    if (ft->count < 2) return 0;
    qsort(ft->files, ft->count, sizeof(FileRecord), cmp_file_by_hash);

    size_t dup_groups = 0;
    size_t i = 0;
    while (i < ft->count) {
        size_t j = i + 1;
        // Checking both hash and size reduces the already-tiny chance of a hash collision.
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

// Detects duplicate folders by hashing each folder's sorted (filename, file_hash) pairs.
// Never uses the folder's own name—only its actual file names and file contents.
static size_t report_duplicate_folders(FileTable *ft) {
    if (ft->count == 0) return 0;

    // Group files by directory and sort filenames alphabetically for a deterministic hash.
    // Without sorting by filename, identical folders scanned in different orders would not match.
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

    // Parse optional -t <threads> and --no-emit (used for clean timing benchmarks).
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            num_threads = atoi(argv[++i]);
            if (num_threads < 1) num_threads = 1;
        } else if (strcmp(argv[i], "--no-emit") == 0) {
            emit_to_stdout = false;
        }
    }

    // Validate that the starting path actually exists and is a directory.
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

    // Seed the visited set and queue with the starting folder before workers start.
    visited_add(&st.visited, root_sb.st_dev, root_sb.st_ino);
    queue_push(&st.queue, root_dir);

    // CLOCK_MONOTONIC measures true elapsed time and won't jump if the system clock changes.
    struct timespec t_start, t_end;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    if (num_threads == 1) {
        // True single-threaded sequential mode (avoids pthread creation overhead).
        worker_thread(&st);
    } else {
        // Multithreaded mode: spawn N worker threads and wait for all of them to finish.
        pthread_t *threads = malloc((size_t)num_threads * sizeof(pthread_t));
        for (int i = 0; i < num_threads; i++) {
            pthread_create(&threads[i], NULL, worker_thread, &st);
        }
        // pthread_join() is mandatory: without it, main() would print partial stats
        // and exit (killing the whole process) while workers are still scanning.
        for (int i = 0; i < num_threads; i++) {
            pthread_join(threads[i], NULL);
        }
        free(threads);
    }

    clock_gettime(CLOCK_MONOTONIC, &t_end);
    double elapsed = (t_end.tv_sec - t_start.tv_sec) +
                     (t_end.tv_nsec - t_start.tv_nsec) / 1e9;

    // All summary/duplicate output goes to stderr so stdout stays pure for the indexer pipe.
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