// Enables POSIX functions like getline() and strdup() when compiling with strict C flags.
// If removed, gcc throws implicit declaration warnings/errors on Linux.
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// One occurrence of a word inside a specific file.
typedef struct {
    char *word;
    char *path;
} Record;

// Resizable array holding all (word, path) records collected from stdin.
typedef struct {
    Record *data;
    size_t count, capacity;
} Index;

// Appends a (word, path) pair to the dynamic array, doubling capacity when full.
// Growing by *2 keeps insertions fast; growing by +1 every time would still work
// but cause way too many reallocs on big folders.
static int add(Index *idx, const char *word, const char *path)
{
    if (idx->count == idx->capacity) {
        size_t cap = idx->capacity ? idx->capacity * 2 : 1024;
        if (cap < idx->capacity || cap > (size_t)-1 / sizeof(Record))
            return -1;

        Record *tmp = realloc(idx->data, cap * sizeof(Record));
        if (!tmp) return -1;

        idx->data = tmp;
        idx->capacity = cap;
    }
    
    // Must strdup() both strings because the caller's line buffer and path get
    // overwritten or freed as we read the next line/file. Without strdup(), all
    // records would end up pointing to garbage or the last line read.
    char *w = strdup(word);
    char *p = strdup(path);

    if (!w || !p) {
        free(w);
        free(p);
        return -1;
    }

    idx->data[idx->count++] = (Record){w, p};
    return 0;
}

// Comparator for qsort(): sorts primarily by word, then by path as a tie-breaker.
// Sorting by path second is important because it puts duplicate (word, path) entries
// right next to each other so we can skip them easily when writing index.txt.
// Without the path tie-breaker, the same file could be written multiple times for one word.
static int compare(const void *a, const void *b)
{
    const Record *x = a, *y = b;
    int result = strcmp(x->word, y->word);
    return result ? result : strcmp(x->path, y->path);
}

// Splits a line of text into lowercase alphanumeric words and adds each to the index.
static int tokenize(Index *idx, char *text, const char *path)
{
    char *p = text;

    while (*p) {
        // Skip punctuation/spaces. Casting to unsigned char avoids undefined
        // behavior in isalnum()/tolower() if a file has non-ASCII bytes.
        while (*p && !isalnum((unsigned char)*p))
            p++;

        if (!*p) break;

        char *start = p;

        // Walk to the end of the word and lowercase it in place.
        // If tolower() were removed, searching would become case-sensitive
        // (e.g., "Threads" and "threads" would be separate entries).
        while (*p && isalnum((unsigned char)*p)) {
            *p = (char)tolower((unsigned char)*p);
            p++;
        }

        // Temporarily null-terminate the word so add() sees just this token,
        // then restore the original character so the loop keeps moving cleanly.
        char saved = *p;
        *p = '\0';

        int result = add(idx, start, path);
        *p = saved;

        if (result != 0) return -1;
        if (*p) p++;
    }

    return 0;
}

// Frees every heap-allocated word and path string before freeing the array itself.
// Only freeing idx->data would leak all the strdup()'d strings.
static void cleanup(Index *idx)
{
    for (size_t i = 0; i < idx->count; i++) {
        free(idx->data[i].word);
        free(idx->data[i].path);
    }

    free(idx->data);
}

int main(int argc, char **argv)
{
    // Defaults to "index.txt" if no output filename argument is provided.
    const char *output = argc == 2 ? argv[1] : "index.txt";

    if (argc > 2) {
        fprintf(stderr, "Usage: %s [output_file]\n", argv[0]);
        return 1;
    }

    Index idx = {0};
    char *line = NULL, *path = NULL;
    size_t cap = 0, files = 0;
    // 'inside' acts as a simple state flag: 0 = waiting for FILE:, 1 = reading file body.
    int inside = 0, failed = 0;

    fprintf(stderr, "Indexer started. Waiting for scanner input...\n");

    // Read scanner's piped stdout line by line. getline() automatically resizes 'line'
    // for long lines so we don't truncate text like a fixed-size fgets() buffer would.
    while (getline(&line, &cap, stdin) != -1) {
        size_t len = strlen(line);

        // Strip trailing Unix (\n) and Windows (\r\n) line endings.
        while (len && (line[len - 1] == '\n' ||
                       line[len - 1] == '\r'))
            line[--len] = '\0';
        
        // Protocol start marker from scanner: "FILE:<path>"
        if (!inside && strncmp(line, "FILE:", 5) == 0) {
            if (!line[5] || !(path = strdup(line + 5))) {
                failed = 1;
                break;
            }
            inside = 1;
        }
        // Protocol end marker from scanner: "END_FILE"
        // Note: if a scanned file itself had a line literally reading "END_FILE",
        // this would close the file early and ignore the rest until the next "FILE:".
        else if (inside && strcmp(line, "END_FILE") == 0) {
            free(path);
            path = NULL;
            inside = 0;
            files++;
        }
        // Anything between FILE: and END_FILE is tokenized under the current file path.
        // Lines outside a FILE:/END_FILE block are safely ignored.
        else if (inside) {
            if (tokenize(&idx, line, path) != 0) {
                failed = 1;
                break;
            }
        }
    }

    // If stdin errored OR EOF arrived while still inside a file (missing END_FILE,
    // e.g. scanner crashed mid-file), mark failed so we don't write a partial index.
    if (ferror(stdin) || inside)
        failed = 1;

    size_t words = 0, pairs = 0;
    FILE *out = NULL;

    if (!failed) {
        out = fopen(output, "w");
        if (!out) {
            perror(output);
            failed = 1;
        }
    }

    if (!failed) {
        // Sort all (word, path) pairs so identical words (and duplicate paths) are grouped.
        if (idx.count > 1)
            qsort(idx.data, idx.count, sizeof(Record), compare);

        // Write one line per unique word: <word>\t<path1>\t<path2>\n
        // Tabs are used instead of spaces so file paths containing spaces don't break parsing.
        // If this delimiter changed, query.c would also need to be updated to match.
        for (size_t i = 0; i < idx.count;) {
            const char *current_word = idx.data[i].word;

            if (fprintf(out, "%s", current_word) < 0) {
                failed = 1;
                break;
            }

            words++;

            // Tracks the last path written for this word to drop duplicate occurrences
            // (e.g., if a word appeared 10 times in the same file, only write the path once).
            const char *previous = NULL;

            while (i < idx.count &&
                   strcmp(idx.data[i].word, current_word) == 0) {

                const char *current = idx.data[i].path;

                if (!previous || strcmp(previous, current) != 0) {
                    if (fprintf(out, "\t%s", current) < 0) {
                        failed = 1;
                        break;
                    }

                    previous = current;
                    pairs++;
                }

                i++;
            }

            if (failed || fprintf(out, "\n") < 0) {
                failed = 1;
                break;
            }
        }

        if (fclose(out) != 0)
            failed = 1;
    }

    // Summary goes to stderr so status output never pollutes stdout if piped further.
    fprintf(stderr, "\n INDEXER SUMMARY\n");
    fprintf(stderr, "Files received:         %zu\n", files);
    fprintf(stderr, "Word occurrences:       %zu\n", idx.count);
    fprintf(stderr, "Unique words:           %zu\n", words);
    fprintf(stderr, "Unique word/file pairs: %zu\n", pairs);
    fprintf(stderr, "Output:                 %s\n", output);
    fprintf(stderr, "Status:                 %s\n",
        failed ? "FAILED" : "SUCCESS");
    fprintf(stderr, "---------\n");

    free(path);
    free(line);
    cleanup(&idx);

    return failed ? 1 : 0;
}
