// clear: clears the terminal's screen and puts the cursor at its top left.

#include <unistd.h>

int main(void)
{
    static const char sequence[] = "\033[H\033[2J";

    return write(1, sequence, sizeof sequence - 1) < 0;
}
