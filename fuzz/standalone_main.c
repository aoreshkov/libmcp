/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Replay driver for compilers without libFuzzer: runs LLVMFuzzerTestOneInput
 * over every file given on the command line (directories are not expanded;
 * CTest passes the corpus files explicitly).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int main(int argc, char **argv)
{
    int ran = 0;
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        if (f == NULL) {
            fprintf(stderr, "cannot open %s\n", argv[i]);
            return 1;
        }
        uint8_t *buf = NULL;
        size_t len = 0;
        size_t cap = 0;
        for (;;) {
            if (len == cap) {
                cap = cap ? cap * 2 : 4096;
                uint8_t *nb = realloc(buf, cap);
                if (nb == NULL) {
                    free(buf);
                    fclose(f);
                    return 1;
                }
                buf = nb;
            }
            size_t got = fread(buf + len, 1, cap - len, f);
            if (got == 0) {
                break;
            }
            len += got;
        }
        if (ferror(f)) {
            /* A directory, for one, opens but cannot be read: not an empty input. */
            fprintf(stderr, "cannot read %s\n", argv[i]);
            free(buf);
            fclose(f);
            return 1;
        }
        fclose(f);
        /* No spare bytes after the input, so that ASan sees reads past its end. */
        uint8_t *exact = realloc(buf, len != 0 ? len : 1);
        if (exact == NULL) {
            free(buf);
            return 1;
        }
        buf = exact;
        (void)LLVMFuzzerTestOneInput(buf, len);
        free(buf);
        ran++;
    }
    printf("replayed %d input(s)\n", ran);
    return 0;
}
