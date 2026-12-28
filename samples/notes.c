/* Keeps notes in a file: notes.exe [text to add]. SPDX-License-Identifier: LGPL-2.1-or-later */
#include <stdio.h>
#include <windows.h>

int main(int argc, char **argv)
{
    FILE *f;
    if (argc > 1) {
        f = fopen("C:\\tmp\\notes.txt", "a");
        if (!f) {
            perror("notes.txt");
            return 1;
        }
        for (int i = 1; i < argc; i++)
            fprintf(f, "%s%s", argv[i], i + 1 < argc ? " " : "\n");
        fclose(f);
    }
    f = fopen("C:\\tmp\\notes.txt", "r");
    if (!f) {
        puts("No notes yet. Add one with: notes.exe buy milk");
        return 0;
    }
    char line[256];
    for (int n = 1; fgets(line, sizeof(line), f); n++)
        printf("%2d  %s", n, line);
    fclose(f);
    return 0;
}
