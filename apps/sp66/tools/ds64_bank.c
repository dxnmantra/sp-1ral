/* Native build tool. The only sound inputs are the two model tables in src/.
 * Round intermediate values consistently across compilers. The synthesis
 * routines use explicit fmaf and are built with implicit contraction off. */
#include <stdio.h>
#include <stdlib.h>

void ds64_write_tones(FILE *out);
void ds64_write_noise(FILE *out);

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s output.c\n", argv[0]);
        return EXIT_FAILURE;
    }
    FILE *out = fopen(argv[1], "w");
    if (!out) {
        perror(argv[1]);
        return EXIT_FAILURE;
    }
    fputs("/* Synthesized by tools/ds64_bank.c. */\n#include \"ds64_bank.h\"\n", out);
    ds64_write_tones(out);
    ds64_write_noise(out);
    int failed = ferror(out);
    if (fclose(out) || failed) {
        fprintf(stderr, "Could not write the Drumstar bank to %s\n", argv[1]);
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
