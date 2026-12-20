#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    printf("hello: pid %d, parent %d, %d arguments, called %s\n", (int)getpid(), (int)getppid(), argc, argv[0]);
    return 3;
}
