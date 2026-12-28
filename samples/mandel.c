/* The Mandelbrot set in coloured text. SPDX-License-Identifier: LGPL-2.1-or-later */
#include <stdio.h>
#include <windows.h>

int main(void)
{
    static const char shades[] = " .:-=+*#%@";
    static const WORD colors[] = { 7, 1, 9, 3, 11, 10, 14, 12, 13, 15 };
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    int last = -1;
    for (int y = 0; y < 23; y++) {
        for (int x = 0; x < 78; x++) {
            double cr = -2.2 + x * 3.2 / 78, ci = -1.2 + y * 2.4 / 22, r = 0, i = 0;
            int n = 0;
            while (r * r + i * i < 4 && n < 500) {
                double t = r * r - i * i + cr;
                i = 2 * r * i + ci;
                r = t;
                n++;
            }
            int shade = n == 500 ? 0 : n > 27 ? 9 : 1 + n / 3;
            if (shade != last)
                SetConsoleTextAttribute(out, colors[last = shade]);
            putchar(shades[shade]);
        }
        putchar('\n');
    }
    SetConsoleTextAttribute(out, 7);
    return 0;
}
