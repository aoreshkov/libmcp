/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Validates JSON documents against a definition in a vendored MCP schema.
 *
 *   kamak_schema_check --schema spec/2026-07-28/schema.json --def JSONRPCMessage FILE...
 *   kamak_schema_check --schema spec/2026-07-28/schema.json --examples spec/2026-07-28/examples
 *
 * With --examples, each file <dir>/<Definition>/<name>.json is validated against
 * <Definition>; this checks the validator against the official examples.
 * Exit status: 0 all valid, 1 a document failed, 2 usage or schema error.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "schema_check.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <dirent.h>
#  include <sys/stat.h>
#endif

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} name_list;

static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d == NULL) {
        (void)fputs("out of memory\n", stderr);
        exit(2);
    }
    memcpy(d, s, n);
    return d;
}

static void list_add(name_list *l, const char *name)
{
    if (l->count == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 32;
        char **items = (char **)realloc((void *)l->items, cap * sizeof *items);
        if (items == NULL) {
            (void)fputs("out of memory\n", stderr);
            exit(2);
        }
        l->items = items;
        l->cap = cap;
    }
    l->items[l->count++] = dup_str(name);
}

static void list_free(name_list *l)
{
    for (size_t i = 0; i < l->count; i++) {
        free(l->items[i]);
    }
    free((void *)l->items);
    memset(l, 0, sizeof *l);
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static bool has_json_suffix(const char *name)
{
    size_t n = strlen(name);
    return n > 5 && strcmp(name + n - 5, ".json") == 0;
}

/* Lists the entries of dir, sorted: subdirectories, or else *.json files. */
static bool list_dir(const char *dir, bool want_dirs, name_list *out)
{
#ifdef _WIN32
    char pattern[1024];
    (void)snprintf(pattern, sizeof pattern, "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    do {
        bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (fd.cFileName[0] != '.' &&
            (want_dirs ? is_dir : !is_dir && has_json_suffix(fd.cFileName))) {
            list_add(out, fd.cFileName);
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (d == NULL) {
        return false;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') {
            continue;
        }
        char path[1024];
        struct stat st;
        (void)snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (stat(path, &st) != 0) {
            continue;
        }
        bool is_dir = S_ISDIR(st.st_mode);
        if (want_dirs ? is_dir : !is_dir && has_json_suffix(e->d_name)) {
            list_add(out, e->d_name);
        }
    }
    closedir(d);
#endif
    if (out->count > 1) {
        qsort((void *)out->items, out->count, sizeof *out->items, cmp_names);
    }
    return true;
}

typedef struct {
    const char *path;
    const char *def;
} report_ctx;

static void print_violation(void *ctx, const char *where, const char *message)
{
    const report_ctx *rc = ctx;
    (void)fprintf(stderr, "FAIL %s [%s] at '%s': %s\n", rc->path, rc->def, where, message);
}

static bool check_file(const schema_check *sc, const char *def, const char *path)
{
    report_ctx rc = {path, def};
    size_t len;
    char *text = schema_check_read_file(path, &len);
    if (text == NULL) {
        (void)fprintf(stderr, "FAIL %s: cannot read the file\n", path);
        return false;
    }
    bool ok = schema_check_text(sc, def, text, len, print_violation, &rc);
    free(text);
    return ok;
}

static bool check_examples(const schema_check *sc, const char *root, size_t *count)
{
    name_list defs = {0};
    if (!list_dir(root, true, &defs)) {
        (void)fprintf(stderr, "FAIL cannot list %s\n", root);
        return false;
    }
    bool ok = true;
    for (size_t i = 0; i < defs.count; i++) {
        const char *def = defs.items[i];
        char dir[1024];
        (void)snprintf(dir, sizeof dir, "%s/%s", root, def);
        if (!schema_check_has_def(sc, def)) {
            (void)fprintf(stderr, "FAIL %s: no definition %s in the schema\n", dir, def);
            ok = false;
            continue;
        }
        name_list files = {0};
        if (!list_dir(dir, false, &files)) {
            (void)fprintf(stderr, "FAIL cannot list %s\n", dir);
            ok = false;
        }
        for (size_t j = 0; j < files.count; j++) {
            char path[2048];
            (void)snprintf(path, sizeof path, "%s/%s", dir, files.items[j]);
            ok = check_file(sc, def, path) && ok;
            ++*count;
        }
        list_free(&files);
    }
    list_free(&defs);
    if (*count == 0) {
        (void)fprintf(stderr, "FAIL no examples found under %s\n", root);
        ok = false;
    }
    return ok;
}

static int usage(void)
{
    (void)fputs("usage: kamak_schema_check --schema FILE --examples DIR\n"
                "       kamak_schema_check --schema FILE --def NAME FILE...\n",
                stderr);
    return 2;
}

int main(int argc, char **argv)
{
    const char *schema_path = NULL;
    const char *def = NULL;
    const char *examples = NULL;
    int first_file = argc;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--schema") == 0 && i + 1 < argc) {
            schema_path = argv[++i];
        } else if (strcmp(argv[i], "--def") == 0 && i + 1 < argc) {
            def = argv[++i];
        } else if (strcmp(argv[i], "--examples") == 0 && i + 1 < argc) {
            examples = argv[++i];
        } else if (argv[i][0] == '-') {
            return usage();
        } else {
            first_file = i;
            break;
        }
    }
    bool have_files = first_file < argc;
    if (schema_path == NULL || (examples == NULL && !have_files) || (have_files && def == NULL)) {
        return usage();
    }

    char err[512];
    schema_check *sc = schema_check_load_file(schema_path, err, sizeof err);
    if (sc == NULL) {
        (void)fprintf(stderr, "ERROR %s: %s\n", schema_path, err);
        return 2;
    }
    if (def != NULL && !schema_check_has_def(sc, def)) {
        (void)fprintf(stderr, "ERROR %s: no definition %s\n", schema_path, def);
        schema_check_free(sc);
        return 2;
    }

    bool ok = true;
    size_t count = 0;
    if (examples != NULL) {
        ok = check_examples(sc, examples, &count);
    }
    for (int i = first_file; i < argc; i++) {
        ok = check_file(sc, def, argv[i]) && ok;
        count++;
    }
    schema_check_free(sc);
    (void)printf("%s: %zu document(s) checked\n", ok ? "OK" : "FAILED", count);
    return ok ? 0 : 1;
}
