/* Guess the number. SPDX-License-Identifier: LGPL-2.1-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

static void color(int c) { SetConsoleTextAttribute(GetStdHandle(STD_OUTPUT_HANDLE), c); }

int main(void)
{
    srand(GetTickCount());
    int number = rand() % 100 + 1, guess = 0, tries = 0;
    char line[64];
    printf("I'm thinking of a number from 1 to 100.\n");
    while (guess != number) {
        printf("Your guess: ");
        if (!fgets(line, sizeof(line), stdin))
            return 1;
        if (sscanf(line, "%d", &guess) != 1)
            continue;
        tries++;
        color(guess == number ? 10 : 14);
        puts(guess < number ? "Higher!" : guess > number ? "Lower!" : "That's it!");
        color(7);
    }
    printf("You needed %d %s.\n", tries, tries == 1 ? "guess" : "guesses");
    return 0;
}
