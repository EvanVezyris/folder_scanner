/*

#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEFAULT_INDEX "index.txt"
#define MAX_QUERY_WORDS 64
*/

typedef struct {
    char  *line;    /* owns the memory; word and paths point inside it */
    char  *word;
    char **paths;   /* sorted, so we can binary-search them */
    size_t npaths;
} Entry;

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static int cmp_entry(const void *a, const void *b)
{
    return strcmp(((const Entry *)a)->word, ((const Entry *)b)->word);
}

// Load the whole index into memory, sorted by word. Return 0 on success //
static int load_index(const char *filename, Entry **out, size_t *count)
{
    FILE *f = fopen(filename, "r");
    if (!f) {
        perror(filename);
        return -1;
    }

    Entry *entries = NULL;
    size_t n = 0, cap = 0;
    char *buf = NULL;
    size_t buflen = 0;
    ssize_t len;

    while ((len = getline(&buf, &buflen, f)) != -1) {
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
            buf[--len] = '\0';
        if (len == 0)
            continue;

        /* number of tabs == number of paths */
        size_t tabs = 0;
        for (char *p = buf; *p; p++)
            if (*p == '\t')
                tabs++;
        if (tabs == 0)
            continue;                     /* skips line if no path */

        if (n == cap) {
            cap = cap ? cap * 2 : 1024;
            Entry *tmp = realloc(entries, cap * sizeof *entries);
            if (!tmp) {
                perror("realloc");
                fclose(f);
                free(buf);
                return -1;
            }
            entries = tmp;
        }

        Entry *e = &entries[n];
        e->line = strdup(buf);
        e->paths = malloc(tabs * sizeof *e->paths);
        if (!e->line || !e->paths) {
            perror("malloc");
            free(e->line);
            free(e->paths);
            fclose(f);
            free(buf);
            *out = entries;
            *count = n;
            return -1;
        }

        /* split the copy in place on tabs */
        e->word = e->line;
        e->npaths = 0;
        for (char *p = e->line; *p; p++) {
            if (*p == '\t') {
                *p = '\0';
                e->paths[e->npaths++] = p + 1;
            }
        }
        qsort(e->paths, e->npaths, sizeof *e->paths, cmp_str);
        n++;
    }

    free(buf);
    fclose(f);
    qsort(entries, n, sizeof *entries, cmp_entry);
    *out = entries;
    *count = n;
    return 0;
}

static void free_index(Entry *entries, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        free(entries[i].line);
        free(entries[i].paths);
    }
    free(entries);
}

/*
 * Split s in place into lowercase alphanumeric words (same rule the indexer
 * uses). Returns the number of words stored in words[].
 */
static size_t tokenize(char *s, char **words, size_t max)
{
    size_t n = 0;
    char *p = s;
    while (*p && n < max) {
        while (*p && !isalnum((unsigned char)*p))
            p++;
        if (!*p)
            break;
        char *start = p;
        while (isalnum((unsigned char)*p)) {
            *p = (char)tolower((unsigned char)*p);
            p++;
        }
        if (*p)
            *p++ = '\0';
        words[n++] = start;
    }
    return n;
}

static const Entry *find_word(const Entry *entries, size_t n, const char *w)
{
    Entry key;
    key.word = (char *)w;
    return bsearch(&key, entries, n, sizeof *entries, cmp_entry);
}

static int path_in_entry(const Entry *e, const char *path)
{
    return bsearch(&path, e->paths, e->npaths, sizeof *e->paths, cmp_str) != NULL;
}

/* Run one query line. 'line' is modified. */
static void run_query(const Entry *entries, size_t n, char *line)
{
    char *words[MAX_QUERY_WORDS];
    size_t nwords = tokenize(line, words, MAX_QUERY_WORDS);

    if (nwords == 0) {
        printf("(no search words)\n");
        return;
    }

    const Entry *found[MAX_QUERY_WORDS];
    size_t smallest = 0;

    for (size_t i = 0; i < nwords; i++) {
        found[i] = find_word(entries, n, words[i]);
        if (!found[i]) {
            printf("0 files match (\"%s\" is not in the index)\n", words[i]);
            return;
        }
        if (found[i]->npaths < found[smallest]->npaths)
            smallest = i;
    }

    /* Intersect: walk the shortest list, keep paths present in every list. */
    size_t matches = 0;
    const Entry *base = found[smallest];
    for (size_t i = 0; i < base->npaths; i++) {
        int ok = 1;
        for (size_t j = 0; j < nwords && ok; j++) {
            if (j == smallest)
                continue;
            ok = path_in_entry(found[j], base->paths[i]);
        }
        if (ok) {
            printf("%s\n", base->paths[i]);
            matches++;
        }
    }
    printf("%zu file%s match\n", matches, matches == 1 ? "" : "s");
}

static void usage(const char *prog)
{
    fprintf(stderr, "Usage: %s [-i index_file] [word ...]\n", prog);
}

int main(int argc, char **argv)
{
    const char *index_file = DEFAULT_INDEX;
    int argi = 1;

    if (argc >= 3 && strcmp(argv[1], "-i") == 0) {
        index_file = argv[2];
        argi = 3;
    } else if (argc >= 2 && (strcmp(argv[1], "-h") == 0 ||
                             strcmp(argv[1], "--help") == 0)) {
        usage(argv[0]);
        return 0;
    } else if (argc == 2 && strcmp(argv[1], "-i") == 0) {
        usage(argv[0]);
        return 1;
    }

    Entry *entries = NULL;
    size_t n = 0;
    if (load_index(index_file, &entries, &n) != 0) {
        free_index(entries, n);
        return 1;
    }

    if (argi < argc) {
        /* one-shot: join remaining args into one line */
        size_t total = 1;
        for (int i = argi; i < argc; i++)
            total += strlen(argv[i]) + 1;
        char *line = malloc(total);
        if (!line) {
            perror("malloc");
            free_index(entries, n);
            return 1;
        }
        line[0] = '\0';
        for (int i = argi; i < argc; i++) {
            strcat(line, argv[i]);
            strcat(line, " ");
        }
        run_query(entries, n, line);
        free(line);
    } else {
        /* interactive */
        int tty = isatty(STDIN_FILENO);
        char *line = NULL;
        size_t cap = 0;
        if (tty)
            printf("Loaded %zu words from %s. Type words to search, \"quit\" to exit.\n",
                   n, index_file);
        for (;;) {
            if (tty) {
                printf("query> ");
                fflush(stdout);
            }
            if (getline(&line, &cap, stdin) == -1)
                break;
            if (strncmp(line, "quit", 4) == 0 || strncmp(line, "exit", 4) == 0)
                break;
            run_query(entries, n, line);
        }
        free(line);
    }

    free_index(entries, n);
    return 0;
}