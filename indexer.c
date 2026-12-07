#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *word;
    char *path;
} Record;

typedef struct {
    Record *data;
    size_t count, capacity;
} Index;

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

static int compare(const void *a, const void *b)
{
    const Record *x = a, *y = b;
    int result = strcmp(x->word, y->word);
    return result ? result : strcmp(x->path, y->path);
}

static int tokenize(Index *idx, char *text, const char *path)
{
    char *p = text;

    while (*p) {
        while (*p && !isalnum((unsigned char)*p))
            p++;

        if (!*p) break;

        char *start = p;

        while (*p && isalnum((unsigned char)*p)) {
            *p = (char)tolower((unsigned char)*p);
            p++;
        }

        char saved = *p;
        *p = '\0';

        int result = add(idx, start, path);
        *p = saved;

        if (result != 0) return -1;
        if (*p) p++;
    }

    return 0;
}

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
    const char *output = argc == 2 ? argv[1] : "index.txt";

    if (argc > 2) {
        fprintf(stderr, "Usage: %s [output_file]\n", argv[0]);
        return 1;
    }

    Index idx = {0};
    char *line = NULL, *path = NULL;
    size_t cap = 0, files = 0;
    int inside = 0, failed = 0;

    fprintf(stderr, "Indexer started. Waiting for scanner input...\n");

    while (getline(&line, &cap, stdin) != -1) {
        size_t len = strlen(line);

        while (len && (line[len - 1] == '\n' ||
                       line[len - 1] == '\r'))
            line[--len] = '\0';

        if (!inside && strncmp(line, "FILE:", 5) == 0) {
            if (!line[5] || !(path = strdup(line + 5))) {
                failed = 1;
                break;
            }
            inside = 1;
        }
        else if (inside && strcmp(line, "END_FILE") == 0) {
            free(path);
            path = NULL;
            inside = 0;
            files++;
        }
        else if (inside) {
            if (tokenize(&idx, line, path) != 0) {
                failed = 1;
                break;
            }
        }
    }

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
        if (idx.count > 1)
            qsort(idx.data, idx.count, sizeof(Record), compare);

        for (size_t i = 0; i < idx.count;) {
            const char *current_word = idx.data[i].word;

            if (fprintf(out, "%s", current_word) < 0) {
                failed = 1;
                break;
            }

            words++;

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

    fprintf(stderr, "\n========== INDEXER SUMMARY ==========\n");
    fprintf(stderr, "Files received:         %zu\n", files);
    fprintf(stderr, "Word occurrences:       %zu\n", idx.count);
    fprintf(stderr, "Unique words:           %zu\n", words);
    fprintf(stderr, "Unique word/file pairs: %zu\n", pairs);
    fprintf(stderr, "Output:                  %s\n", output);
    fprintf(stderr, "Status:                  %s\n",
            failed ? "FAILED" : "SUCCESS");
    fprintf(stderr, "=====================================\n");

    free(path);
    free(line);
    cleanup(&idx);

    return failed ? 1 : 0;
}
