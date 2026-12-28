/* Says hello and shows what it was started with. SPDX-License-Identifier: LGPL-2.1-or-later */
#include <stdio.h>
#include <windows.h>

int main(int argc, char **argv)
{
    char folder[MAX_PATH];
    printf("Hello from a Windows program!\n");
    GetCurrentDirectoryA(sizeof(folder), folder);
    printf("Working in %s\n", folder);
    for (int i = 0; i < argc; i++)
        printf("Argument %d: %s\n", i, argv[i]);
    return 0;
}
