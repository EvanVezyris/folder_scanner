// Needed for POSIX functions like getline(), strdup(), and isatty() on Linux.
// Without this, gcc will warn or fail about implicit declarations.
#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEFAULT_INDEX "index.txt"
#define MAX_QUERY_WORDS 64

// Represents one line from index.txt: one word and all file paths containing it.
typedef struct {
    char  *line;    // Owns the single heap buffer; word and paths[] just point inside it.
    char  *word;    // Points to the start of 'line' (up to the first '\0').
    char **paths;   // Array of pointers into 'line', sorted so bsearch() works.
    size_t npaths;
} Entry;

// Comparator for sorting/searching an array of (char *) strings.
// Note: qsort/bsearch pass pointers TO the array elements (char **), not the strings
// themselves. Casting directly to (const char *) would compare pointer addresses instead of text.
static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

// Comparator for sorting/searching Entry structs alphabetically by word.
static int cmp_entry(const void *a, const void *b)
{
    return strcmp(((const Entry *)a)->word, ((const Entry *)b)->word);
}

// Reads the entire index file into memory and prepares it for binary search. Returns 0 on success.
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

    // Read one index line at a time (<word>\t<path1>\t<path2>...).
    // getline() resizes buf automatically so words with hundreds of paths don't get cut off.
    while ((len = getline(&buf, &buflen, f)) != -1) {
        // Strip trailing \n or \r\n.
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
            buf[--len] = '\0';
        if (len == 0)
            continue;

        // Count tabs to know how many paths follow the word on this line.
        // If indexer.c switched from tabs to spaces, tabs would be 0 and every line
        // would get skipped here.
        size_t tabs = 0;
        for (char *p = buf; *p; p++)
            if (*p == '\t')
                tabs++;
        if (tabs == 0)
            continue;

        // Grow the entries array by doubling capacity when full.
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
        // Duplicate the line once so all pointers stay valid after getline() reuses buf.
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

        // Split the copied line in place by turning each '\t' into '\0'.
        // Everything before the first '\0' is e->word; each char right after is a path.
        e->word = e->line;
        e->npaths = 0;
        for (char *p = e->line; *p; p++) {
            if (*p == '\t') {
                *p = '\0';
                e->paths[e->npaths++] = p + 1;
            }
        }

        // Sort this word's paths so path_in_entry() can use bsearch().
        // Without this qsort, bsearch() could miss paths that are actually there.
        qsort(e->paths, e->npaths, sizeof *e->paths, cmp_str);
        n++;
    }

    free(buf);
    fclose(f);

    // Sort all entries by word so find_word() can use bsearch() in O(log N) time.
    // Even though indexer.c outputs sorted words, sorting here makes query.c safe
    // even if index.txt is edited by hand.
    qsort(entries, n, sizeof *entries, cmp_entry);
    *out = entries;
    *count = n;
    return 0;
}

// Frees all memory allocated by load_index().
// Important: do NOT free e->word or individual e->paths[j] pointers because they all
// point inside e->line. Freeing them separately would crash with an invalid/double free.
static void free_index(Entry *entries, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        free(entries[i].line);
        free(entries[i].paths);
    }
    free(entries);
}

// Splits a query string in place into lowercase alphanumeric tokens, matching indexer.c.
// If tolower() were removed here, searching "Threads" would miss "threads" in index.txt.
// Any words beyond MAX_QUERY_WORDS are ignored.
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

// Binary-searches the sorted entries array for a word (O(log N)).
// Returns NULL if the word doesn't exist in the index.
static const Entry *find_word(const Entry *entries, size_t n, const char *w)
{
    Entry key;
    key.word = (char *)w;
    return bsearch(&key, entries, n, sizeof *entries, cmp_entry);
}

// Binary-searches a word's sorted paths list to see if 'path' is in it.
static int path_in_entry(const Entry *e, const char *path)
{
    return bsearch(&path, e->paths, e->npaths, sizeof *e->paths, cmp_str) != NULL;
}

// Runs an AND search: prints only files that contain EVERY requested word.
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

    // Look up each query word. Since this is an AND search, if ANY word is missing
    // from the index, no file can match all of them so we can stop immediately.
    // (For an OR search, we would skip missing words and merge all found path lists.)
    for (size_t i = 0; i < nwords; i++) {
        found[i] = find_word(entries, n, words[i]);
        if (!found[i]) {
            printf("0 files match (\"%s\" is not in the index)\n", words[i]);
            return;
        }
        // Track whichever word has the fewest matching files to minimize work below.
        if (found[i]->npaths < found[smallest]->npaths)
            smallest = i;
    }

    // Intersection: loop over the shortest path list and keep only paths that appear
    // in every other word's list. Picking 'smallest' first is a performance optimization;
    // starting from found[0] would give the exact same output, just with more lookups.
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

    // Optional "-i <file>" flag overrides the default "index.txt".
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

    // Load the entire index once up front so repeated queries in interactive mode are instant.
    Entry *entries = NULL;
    size_t n = 0;
    if (load_index(index_file, &entries, &n) != 0) {
        free_index(entries, n);
        return 1;
    }

    if (argi < argc) {
        // One-shot CLI mode: join remaining argv words into a single query string.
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
        // Interactive mode: keep reading queries from stdin until EOF or "quit"/"exit".
        // isatty() hides the "query> " prompt if input is piped in from a file/script.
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
            // Note: strncmp checks only the first 4 chars, so typing a word starting
            // with "quit" or "exit" in interactive mode will exit the loop.
            if (strncmp(line, "quit", 4) == 0 || strncmp(line, "exit", 4) == 0)
                break;
            run_query(entries, n, line);
        }
        free(line);
    }

    free_index(entries, n);
    return 0;
}